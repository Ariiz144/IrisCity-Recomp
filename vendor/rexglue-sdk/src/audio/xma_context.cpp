/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2021 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*
* @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
*/

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <algorithm>
#include <cstring>
#include <map>
#include <thread>
#include <utility>
#include <vector>

#include <rex/audio/xma/context.h>
#include <rex/audio/xma/decoder.h>
#include <rex/audio/xma/helpers.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>

extern "C" {
#if REX_COMPILER_MSVC
#pragma warning(push)
#pragma warning(disable : 4101 4244 5033)
#endif
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
#if REX_COMPILER_MSVC
#pragma warning(pop)
#endif
}  // extern "C"

// Credits for most of this code goes to:
// https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c

// Loud audio burst hunt (gtav): xma_trace logs each context's decoded frames that are near full
// scale or jump 20 dB over that context's previous frame, plus every "starved on input" reset;
// xma_starved_reset=false turns that reset off for an A/B run.
// Off: flushing (ffmpeg-gtav.patch xmaframes_flush, even with the full fresh-context reset) gave
// 13-16 audio bursts in the scripted boot capture where reopening gave 4 (audio_bursts.py, 10-30);
// reopening costs the audio thread ~20% (table setup) but that thread does not limit the fps.
REXCVAR_DEFINE_BOOL(xma_flush_streams, false, "Audio",
                    "Experiment: a new XMA stream flushes the decoder instead of reopening it (rebuilding its "
                    "tables); more audio bursts in tests");
#if defined(__linux__) && !defined(__ANDROID__)
// Keep enough pre-opened contexts to absorb bursts without hoarding hundreds of MB of FFmpeg tables.
#define REX_XMA_FRESH_DEFAULT 16
#else
#define REX_XMA_FRESH_DEFAULT 3
#endif
REXCVAR_DEFINE_INT32(xma_fresh_contexts, REX_XMA_FRESH_DEFAULT, "Audio",
                     "Decoder contexts per format kept opened ahead on a background thread: a new XMA stream "
                     "takes one instead of reopening its own (same fresh state, without rebuilding the codec "
                     "tables on the audio thread); 0 = reopen in place");
REXCVAR_DEFINE_BOOL(xma_trace, false, "Audio", "Log loud decoded XMA frames and starved-input resets");
REXCVAR_DEFINE_STRING(xma_dump_raw, "", "Audio", "Write every decoded XMA frame (with context and rate) to this file");
REXCVAR_DEFINE_BOOL(xma_persistent_enable, false, "Audio",
                    "XMA contexts stay enabled until the game disables them (as the hardware does) and decode "
                    "whenever they have input and output space; off = one decode pass per kick");
REXCVAR_DEFINE_BOOL(xma_output_keep_free_block, false, "Audio",
                    "Never fill an XMA output ring completely (write == read must mean empty)");
REXCVAR_DEFINE_BOOL(xma_kick_one_decode, false, "Audio",
                    "A kick delivers at most subframe_decode_count output blocks, as the hardware does. GTA V "
                    "primes the next block of a cutscene stream with one kick and waits for those blocks; "
                    "filling the whole ring (write == read, valid cleared) left that channel waiting forever");
REXCVAR_DEFINE_BOOL(xma_flush_tail, true, "Audio",
                    "When a context is kicked with no input left, deliver the last decoded frame's tail held "
                    "back for realignment (it waits for the next frame otherwise). GTA V stream channels "
                    "count every sample of a block before playing the next; without it a cutscene channel "
                    "stopped 384 samples short and the dialogue stopped after the first block");
REXCVAR_DEFINE_BOOL(xma_trace_buffers, false, "Audio",
                    "Log every XMA input buffer swap and every buffer the game (re)validates, per context");
REXCVAR_DEFINE_BOOL(xma_starved_reset, true, "Audio",
                    "Reset output write_offset to read_offset when a context runs out of input");

namespace rex::audio {

using stream::BitStream;

namespace {
thread_local uint32_t g_trace_ctx = 0;  // xma_trace_buffers: the context Work() is on
// Peak |sample| of a converted frame (big-endian int16).
uint32_t FramePeak(const uint8_t* frame, size_t bytes) {
  uint32_t peak = 0;
  for (size_t i = 0; i + 1 < bytes; i += 2) {
    int32_t v = int16_t(uint16_t(frame[i]) << 8 | frame[i + 1]);
    peak = std::max<uint32_t>(peak, uint32_t(v < 0 ? -v : v));
  }
  return peak;
}

// Freshly opened decoder contexts by (sample rate, channels), made on a background thread, and
// contexts to free there. Opening builds the codec's MDCT/sine/VLC tables (~20% of the game's
// audio thread on a phone); a pre-opened context is the same fresh state as a reopen.
class FreshContexts {
 public:
  static FreshContexts& Get() {
    static FreshContexts* instance = new FreshContexts();  // lives for the process
    return *instance;
  }
  // A fresh opened context for the format, or nullptr (the caller opens one). Asks for more.
  AVCodecContext* Take(const AVCodec* codec, int sample_rate, int channels) {
    const int want = REXCVAR_GET(xma_fresh_contexts);
    if (want <= 0) return nullptr;
    std::lock_guard lock(mutex_);
    codec_ = codec;
    auto& pool = pools_[{sample_rate, channels}];
    AVCodecContext* context = nullptr;
    if (!pool.empty()) {
      context = pool.back();
      pool.pop_back();
    }
    Start();
    cv_.notify_one();
    return context;
  }
  void Free(AVCodecContext* context) {
    if (!context) return;
    std::lock_guard lock(mutex_);
    if (!started_) {
      avcodec_free_context(&context);
      return;
    }
    to_free_.push_back(context);
    cv_.notify_one();
  }

 private:
  void Start() {  // mutex_ held
    if (started_) return;
    started_ = true;
    std::thread([this] { Run(); }).detach();
  }
  void Run() {
    // Named (it inherited the audio thread's name): the title can then keep it off the fast cores.
    rex::thread::set_current_thread_name("xma-fresh");
    std::unique_lock lock(mutex_);
    for (;;) {
      cv_.wait(lock, [&] { return !to_free_.empty() || Missing() != nullptr; });
      // Free retired contexts whenever the queue grows past a small cap (never let while(Missing())
      // starve frees and pile up gigabytes of AVCodecContext tables), then refill one format slot
      // per iteration so new retirements are always interleaved with refills.
      while (!to_free_.empty() && (to_free_.size() > 16 || Missing() == nullptr)) {
        AVCodecContext* context = to_free_.back();
        to_free_.pop_back();
        lock.unlock();
        avcodec_free_context(&context);
        lock.lock();
      }
      if (auto* key = Missing()) {
        const auto format = *key;
        const AVCodec* codec = codec_;
        lock.unlock();
        AVCodecContext* context = avcodec_alloc_context3(codec);
        if (context) {
          context->sample_rate = format.first;
          context->channels = format.second;
          context->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
          if (avcodec_open2(context, codec, NULL) < 0) avcodec_free_context(&context);
        }
        lock.lock();
        if (!context) {
          failed_ = true;  // (never seen) the callers open their own from now on
          break;
        }
        pools_[format].push_back(context);
      }
    }
  }
  const std::pair<int, int>* Missing() {  // mutex_ held: a format below its count
    const size_t want = size_t(std::max(REXCVAR_GET(xma_fresh_contexts), 0));
    if (failed_) return nullptr;
    for (auto& [format, pool] : pools_)
      if (pool.size() < want) return &format;
    return nullptr;
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::map<std::pair<int, int>, std::vector<AVCodecContext*>> pools_;
  std::vector<AVCodecContext*> to_free_;
  const AVCodec* codec_ = nullptr;
  bool started_ = false;
  bool failed_ = false;
};
}  // namespace

const uint32_t XmaContext::kBitsPerPacketHeader;
const uint32_t XmaContext::kOutputMaxSizeBytes;

XmaContext::XmaContext()
    : work_completion_event_(rex::thread::Event::CreateAutoResetEvent(false)) {}

XmaContext::~XmaContext() {
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  for (auto& spare : spare_contexts_) {
    if (spare) avcodec_free_context(&spare);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XmaContext::Setup(uint32_t id, memory::Memory* memory, uint32_t guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  // Allocate ffmpeg stuff:
  av_packet_ = av_packet_alloc();
  assert_not_null(av_packet_);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  // find the XMA2 audio decoder
  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_ERROR("XmaContext {}: Codec not found", id);
    return 1;
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate context", id);
    return 1;
  }

  // Initialize these to 0. They'll actually be set later.
  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate frame", id);
    return 1;
  }

  // FYI: We're purposely not opening the codec here. That is done later.
  return 0;
}

bool XmaContext::Work() {
  if (!is_allocated() || !is_enabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  // Hardware: a context decodes while enabled, until XMADisableContext. GTA V's streamer refills an
  // enabled context (next block of a cutscene track) without kicking it again; with one pass per
  // kick that block was never decoded and the cutscene's dialogue stopped after ~7 s (issues #3/#4).
  const bool persistent = REXCVAR_GET(xma_persistent_enable);
  if (!persistent) set_is_enabled(false);

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;
  if (persistent) {
    // Only passes that can move something: valid output with space, and input (or a frame to finish).
    if (!data.output_buffer_valid) return false;
    if (!data.IsAnyInputBufferValid() && current_frame_remaining_subframes_ == 0 && !data.IsConsumeOnlyContext())
      return false;
  }
  g_trace_ctx = id_;
  if (REXCVAR_GET(xma_trace_buffers)) {
    // What the game handed us since the last pass: newly valid buffers.
    const uint32_t valid = uint32_t(data.input_buffer_0_valid) | uint32_t(data.input_buffer_1_valid) << 1;
    if (valid != traced_valid_)
      REXLOG_INFO("xma: ctx {} buffers valid {:02b} (was {:02b}) current {} read {} pkts {}/{} out valid {} w/r {}/{}",
                  id_, valid, traced_valid_, uint32_t(data.current_buffer), uint32_t(data.input_buffer_read_offset),
                  uint32_t(data.input_buffer_0_packet_count), uint32_t(data.input_buffer_1_packet_count),
                  uint32_t(data.output_buffer_valid), uint32_t(data.output_buffer_write_offset),
                  uint32_t(data.output_buffer_read_offset));
    traced_valid_ = valid;
    // Big buffers (stream blocks): saved for offline decoding, with the context registers.
    static int dumped = 0;
    if (valid && data.GetCurrentInputBufferPacketCount() >= 20 && dumped < 400 &&
        data.GetCurrentInputBufferAddress() != dumped_ptr_) {
      dumped_ptr_ = data.GetCurrentInputBufferAddress();
      traced_passes_ = 0;
      traced_frames_ = 0;
      const uint32_t packets = data.GetCurrentInputBufferPacketCount();
      const uint8_t* in = memory()->TranslatePhysical(data.GetCurrentInputBufferAddress());
      const std::string path = fmt::format("/tmp/xma_buf_{:02}_ctx{}_p{}_off{}.bin", dumped++, id_, packets,
                                           uint32_t(data.input_buffer_read_offset));
      if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(&data, 1, sizeof(XMA_CONTEXT_DATA), f);  // 64-byte register snapshot first
        std::fwrite(in, 1, size_t(packets) * 2048, f);
        std::fclose(f);
      }
    }
  }

  if (!data.output_buffer_valid) {
    if (REXCVAR_GET(xma_trace_buffers) && dumped_ptr_ && traced_passes_ < 4000 &&
        (data.input_buffer_0_ptr == dumped_ptr_ || data.input_buffer_1_ptr == dumped_ptr_)) {
      ++traced_passes_;
      REXLOG_INFO("xma: ctx {} pass skipped: output not valid (read {} w/r {}/{})", id_,
                  uint32_t(data.input_buffer_read_offset), uint32_t(data.output_buffer_write_offset),
                  uint32_t(data.output_buffer_read_offset));
    }
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);
  const uint32_t ring_start_write = output_rb.write_offset();

  const bool flushed = !data.IsAnyInputBufferValid() && FlushCarry(data);

  // Consume-only context: no input, just drain remaining subframes.
  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return true;
    }
    // Room for this part of the frame (plus the padding after its last part); otherwise wait for
    // the game to read and kick again. Writing past the read offset made write == read, which the
    // game's XMAPlayback reads as "nothing decoded" (output valid set): it lost the whole ring.
    {
      const int32_t sdc = std::max<int32_t>(1, data.subframe_decode_count);
      const int32_t part = std::min<int32_t>(current_frame_remaining_subframes_, sdc);
      const int32_t need = part + data.output_buffer_padding;
      if (data.output_buffer_block_count != 0 && remaining_subframe_blocks_in_output_buffer_ < need) {
        StoreContextMerged(data, initial_data, context_ptr);
        return true;
      }
    }
    Consume(&output_rb, &data);
    data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;
    if (data.output_buffer_block_count != 0 && output_rb.empty() &&
        data.output_buffer_write_offset != initial_data.output_buffer_write_offset) {
      data.output_buffer_valid = 0;
    }
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  // Minimum free blocks needed before attempting a decode.
  // Use subframe_decode_count (clamped to 1) instead of full frame size.
  const uint32_t effective_sdc = std::max(static_cast<uint32_t>(1), data.subframe_decode_count);
  const int32_t minimum_subframe_decode_count =
      static_cast<int32_t>(effective_sdc) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  const uint32_t pass_start_write = output_rb.write_offset();
  const uint32_t ring_bytes = output_rb.capacity();
  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    const uint32_t pre_decode_offset = data.input_buffer_read_offset;
    const uint8_t pre_remaining_subframes = current_frame_remaining_subframes_;

    Decode(&data);
    Consume(&output_rb, &data);

    if (REXCVAR_GET(xma_kick_one_decode) && ring_bytes) {
      const uint32_t written =
          (output_rb.write_offset() + ring_bytes - pass_start_write) % ring_bytes / kOutputBytesPerBlock;
      if (written >= effective_sdc) break;
    }

    // Don't abandon a partially consumed frame (xenia-canary fix). Consume() hands over at most
    // subframe_decode_count blocks per pass, so the pass that exhausts the input usually leaves
    // the rest of the last frame undelivered; nothing would kick the context again to deliver it
    // and the game's stream never finishes (GTA V cutscene audio hang).
    if ((!data.IsAnyInputBufferValid() || data.error_status == 4) &&
        current_frame_remaining_subframes_ == 0) {
      break;
    }

    // No progress: Decode didn't advance and no frame is pending.
    if (pre_remaining_subframes == 0 && data.input_buffer_read_offset == pre_decode_offset &&
        current_frame_remaining_subframes_ == 0) {
      break;
    }
  }

  if (initial_data.IsAnyInputBufferValid() || flushed || output_rb.write_offset() != ring_start_write) {
    data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;
  } else if (REXCVAR_GET(xma_starved_reset) &&
             data.output_buffer_write_offset != data.output_buffer_read_offset) {
    // Starved on input: games use write_offset == read_offset as a stall detector.
    if (REXCVAR_GET(xma_trace))
      REXLOG_INFO("xma: ctx {} starved on input, write offset {} -> read offset {}", id_,
                  uint32_t(data.output_buffer_write_offset), uint32_t(data.output_buffer_read_offset));
    data.output_buffer_write_offset = data.output_buffer_read_offset;
    data.output_buffer_valid = 0;
  }

  // Output buffer full: this pass filled it (write caught up with read). Not for a buffer the game
  // has not sized yet (0 blocks reads as "no space, empty": the context was marked full before the
  // game finished setting it up and never decoded again; GTA V cutscene streams went silent).
  if (data.output_buffer_block_count != 0 && remaining_subframe_blocks_in_output_buffer_ == 0 &&
      output_rb.empty()) {
    data.output_buffer_valid = 0;
  }

  if (REXCVAR_GET(xma_trace_buffers) && dumped_ptr_ && traced_passes_ < 4000 &&
      (initial_data.input_buffer_0_ptr == dumped_ptr_ || initial_data.input_buffer_1_ptr == dumped_ptr_)) {
    ++traced_passes_;
    REXLOG_INFO("xma: ctx {} pass: read {} -> {} cur {} -> {} valid {}{} -> {}{} out w/r {}/{} -> {} valid {} -> {} "
                "frame left {} pad {} err {}",
                id_, uint32_t(initial_data.input_buffer_read_offset), uint32_t(data.input_buffer_read_offset),
                uint32_t(initial_data.current_buffer), uint32_t(data.current_buffer),
                uint32_t(initial_data.input_buffer_0_valid), uint32_t(initial_data.input_buffer_1_valid),
                uint32_t(data.input_buffer_0_valid), uint32_t(data.input_buffer_1_valid),
                uint32_t(initial_data.output_buffer_write_offset), uint32_t(initial_data.output_buffer_read_offset),
                uint32_t(data.output_buffer_write_offset), uint32_t(initial_data.output_buffer_valid),
                uint32_t(data.output_buffer_valid), current_frame_remaining_subframes_,
                uint32_t(data.output_buffer_padding), uint32_t(data.error_status));
  }
  if (REXCVAR_GET(xma_trace_buffers) && initial_data.IsAnyInputBufferValid()) {
    // A pass with input that moved nothing: what the decoder is waiting on.
    const bool moved = data.input_buffer_read_offset != initial_data.input_buffer_read_offset ||
                       data.current_buffer != initial_data.current_buffer ||
                       data.output_buffer_write_offset != initial_data.output_buffer_write_offset;
    if (!moved) {
      if (++stalled_passes_ == 50)
        REXLOG_INFO("xma: ctx {} no progress for 50 passes: valid {}{} current {} read {} bits of {} packets, "
                    "out valid {} w/r {}/{} space {} subframes left {} error {}",
                    id_, uint32_t(data.input_buffer_0_valid), uint32_t(data.input_buffer_1_valid),
                    uint32_t(data.current_buffer), uint32_t(data.input_buffer_read_offset),
                    data.GetCurrentInputBufferPacketCount(), uint32_t(data.output_buffer_valid),
                    uint32_t(data.output_buffer_write_offset), uint32_t(data.output_buffer_read_offset),
                    remaining_subframe_blocks_in_output_buffer_, current_frame_remaining_subframes_,
                    uint32_t(data.error_status));
    } else {
      stalled_passes_ = 0;
    }
  }

  StoreContextMerged(data, initial_data, context_ptr);
  if (persistent) {
    return data.input_buffer_read_offset != initial_data.input_buffer_read_offset ||
           data.current_buffer != initial_data.current_buffer ||
           data.output_buffer_write_offset != initial_data.output_buffer_write_offset ||
           data.input_buffer_0_valid != initial_data.input_buffer_0_valid ||
           data.input_buffer_1_valid != initial_data.input_buffer_1_valid ||
           data.output_buffer_valid != initial_data.output_buffer_valid;
  }
  return true;
}

void XmaContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(true);
}

bool XmaContext::Block(bool poll) {
  if (!lock_.try_lock()) {
    if (poll) {
      return false;
    }
    lock_.lock();
  }
  lock_.unlock();
  return true;
}

void XmaContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_NOISY_DEBUG("XmaContext: reset context {}", id());

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XmaContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XmaContext::ResetDecoderState() {
  // A freed or re-initialized context is a new logical stream, so the previous
  // wave's MDCT overlap-add tail must not survive into frame 0 of the next one.
  // ff_xmaframes_decoder's flush callback (ffmpeg-gtav.patch) clears it and the
  // rest of the stream state, like a reopen without rebuilding the codec's tables
  // (reopening for every sound was ~20% of the audio thread on a phone).
  if (av_context_ && av_context_->sample_rate) {
    if (REXCVAR_GET(xma_flush_streams)) {
      avcodec_flush_buffers(av_context_);
    } else {  // makes PrepareDecoder reopen the codec on the next decode
      av_context_->sample_rate = 0;
      av_context_->channels = 0;
    }
  }
  raw_frame_.fill(0);
  decoded_frame_.fill(0);
  carry_frame_.fill(0);
  carry_valid_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
}

void XmaContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(false);
}

void XmaContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  assert_true(is_allocated());

  set_is_allocated(false);
  ResetDecoderState();
  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XmaContext::LogState() {
  if (!is_allocated()) return;
  std::lock_guard<std::mutex> lock(lock_);
  XMA_CONTEXT_DATA d(memory()->TranslateVirtual(guest_ptr()));
  if (!d.input_buffer_0_valid && !d.input_buffer_1_valid && !d.output_buffer_valid) return;
  REXLOG_INFO("xma state: ctx {} enabled {} valid {}{} cur {} read {} pkts {}/{} out valid {} w/r {}/{} blocks {} "
              "err {} subframes left {} loop {} stereo {} rate {}",
              id_, is_enabled(), uint32_t(d.input_buffer_0_valid), uint32_t(d.input_buffer_1_valid),
              uint32_t(d.current_buffer), uint32_t(d.input_buffer_read_offset),
              uint32_t(d.input_buffer_0_packet_count), uint32_t(d.input_buffer_1_packet_count),
              uint32_t(d.output_buffer_valid), uint32_t(d.output_buffer_write_offset),
              uint32_t(d.output_buffer_read_offset), uint32_t(d.output_buffer_block_count),
              uint32_t(d.error_status), current_frame_remaining_subframes_, uint32_t(d.loop_count),
              uint32_t(d.is_stereo), uint32_t(d.sample_rate));
}

// The decoder's output lags the bitstream by kDecoderStartPadding samples: each frame's last part
// is carried until the next frame is decoded. With no input left, emit it now (the rest of that
// frame, the codec's overlap tail, as silence) so the block's sample count is complete. A later
// refill starts a fresh carry, so the stream stays sample-aligned either way.
bool XmaContext::FlushCarry(const XMA_CONTEXT_DATA& data) {
  if (!REXCVAR_GET(xma_flush_tail) || !carry_valid_ || current_frame_remaining_subframes_ != 0) return false;
  const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data.is_stereo;
  const size_t carry_bytes = (kBytesPerFrameChannel << data.is_stereo) - pad_bytes;
  std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
  std::memset(raw_frame_.data() + carry_bytes, 0, pad_bytes);
  current_frame_remaining_subframes_ = 4 << data.is_stereo;
  loop_frame_output_limit_ = pending_output_limit_;
  current_frame_remaining_subframes_ -= std::min(pending_start_skip_, current_frame_remaining_subframes_);
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  carry_valid_ = false;
  if (REXCVAR_GET(xma_trace_buffers)) REXLOG_INFO("xma: ctx {} input done: flushed the last frame's tail", id_);
  return true;
}

void XmaContext::WatchRegisters() {
  if (!is_allocated() || !dumped_ptr_ || watch_logs_ >= 20000) return;
  const auto* p = reinterpret_cast<const uint32_t*>(memory()->TranslateVirtual(guest_ptr()));
  uint32_t now[16];
  for (int i = 0; i < 16; i++) now[i] = rex::byte_swap(p[i]);
  std::string diff;
  for (int i = 0; i < 16; i++)
    if (now[i] != watched_[i]) diff += fmt::format(" d{}:{:08X}->{:08X}", i, watched_[i], now[i]);
  if (diff.empty()) return;
  std::memcpy(watched_, now, sizeof(now));
  ++watch_logs_;
  REXLOG_INFO("xma watch: ctx {} en {}{}", id_, is_enabled(), diff);
}

void XmaContext::LogKick(const char* what) {
  if (dumped_ptr_ && watch_logs_ < 20000) {
    ++watch_logs_;
    REXLOG_INFO("xma watch: ctx {} {}", id_, what);
  }
}

void XmaContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (REXCVAR_GET(xma_trace_buffers))
    REXLOG_INFO("xma: ctx {} swap: buffer {} done (read offset {} bits, {} packets), other valid {}", g_trace_ctx,
                uint32_t(data->current_buffer), uint32_t(data->input_buffer_read_offset),
                data->GetCurrentInputBufferPacketCount(),
                uint32_t(data->current_buffer ? data->input_buffer_0_valid : data->input_buffer_1_valid));
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XmaContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (data->loop_count == 0) {
    return;
  }

  const uint32_t loop_start = std::max(kBitsPerPacketHeader, data->loop_start);
  const uint32_t loop_end = std::max(kBitsPerPacketHeader, data->loop_end);

  if (data->input_buffer_read_offset != loop_end) {
    return;
  }

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XmaContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

int16_t XmaContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    assert_always();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    assert_always();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<int16_t>(packet_number);
}

uint32_t XmaContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

uint8_t* XmaContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) {
  return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

uint32_t XmaContext::GetAmountOfBitsToRead(uint32_t remaining_stream_bits, uint32_t frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

const uint8_t* XmaContext::GetNextPacket(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                         uint32_t current_input_packet_count) {
  if (next_packet_index < current_input_packet_count) {
    return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress()) +
           next_packet_index * kBytesPerPacket;
  }

  const uint8_t next_buffer_index = data->current_buffer ^ 1;
  if (!data->IsInputBufferValid(next_buffer_index)) {
    return nullptr;
  }

  const uint32_t next_buffer_address = data->GetInputBufferAddress(next_buffer_index);
  if (!next_buffer_address) {
    REXAPU_ERROR("XmaContext {}: Buffer marked valid but has null pointer!", id());
    return nullptr;
  }

  return memory()->TranslatePhysical(next_buffer_address);
}

uint32_t XmaContext::GetNextPacketReadOffset(uint8_t* buffer, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    uint8_t* next_packet = buffer + (next_packet_index * kBytesPerPacket);
    const uint32_t packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeinBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }
    next_packet_index++;
  }

  return kBitsPerPacketHeader;
}

memory::RingBuffer XmaContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const uint32_t output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const uint32_t output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const uint32_t output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XmaContext {}: Output buffer exceeds expected size! "
        "(Actual: {} Max: {})",
        id(), output_capacity, kOutputMaxSizeBytes);
  }

  uint8_t* output_buffer = memory()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.set_read_offset(output_read_offset);
  output_rb.set_write_offset(output_write_offset);
  // One block always stays free: write == read must keep meaning "empty". A pass that filled the
  // ring exactly (3 frames = 12 blocks, the usual first pass) left write == read, which the game reads
  // as no audio: a cutscene track's pre-loaded next block then looked empty at the switch and the
  // dialogue stopped after its first block (~7 s; issues #3, #4).
  int32_t space = static_cast<int32_t>(output_rb.write_count()) / kOutputBytesPerBlock;
  if (REXCVAR_GET(xma_output_keep_free_block)) space = std::max(0, space - 1);
  remaining_subframe_blocks_in_output_buffer_ = space;

  return output_rb;
}

kPacketInfo XmaContext::GetPacketInfo(uint8_t* packet, uint32_t frame_offset) {
  kPacketInfo packet_info = {};

  const uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame_ = 0;
    packet_info.current_frame_size_ = first_frame_offset - frame_offset;
  }

  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      break;
    }

    const uint64_t frame_size = stream.Peek(kBitsPerFrameHeader);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      break;
    }

    if (stream.offset_bits() == frame_offset) {
      packet_info.current_frame_ = packet_info.frame_count_;
      packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
    }

    packet_info.frame_count_++;

    if (frame_size > stream.BitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      break;
    }
  }

  if (xma::IsPacketXma2Type(packet)) {
    const uint8_t xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count_) {
      if (packet_info.current_frame_size_ == 0) {
        packet_info.current_frame_ = packet_info.frame_count_;
      }
      packet_info.frame_count_ = xma2_frame_count;
    }
  }
  return packet_info;
}

void XmaContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, uint8_t* context_ptr) {
  XMA_CONTEXT_DATA fresh(context_ptr);

  fresh.loop_count = data.loop_count;
  fresh.output_buffer_write_offset = data.output_buffer_write_offset;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    fresh.input_buffer_0_valid = 0;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    fresh.input_buffer_1_valid = 0;
  }

  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    fresh.output_buffer_valid = 0;
  }

  // The game may seek (write the input read offset / current buffer) while a decode pass runs on
  // the worker thread: its value wins, and the decoder drops the frame state of the old position.
  // Writing the pass's offset back over it undid the seek: one channel of a cutscene track stayed
  // at the block start while its siblings were seeked, and the track stalled (issues #3, #4).
  const bool game_seeked = fresh.input_buffer_read_offset != initial_data.input_buffer_read_offset ||
                           fresh.current_buffer != initial_data.current_buffer;
  if (!game_seeked) {
    fresh.input_buffer_read_offset = data.input_buffer_read_offset;
    fresh.current_buffer = data.current_buffer;
  } else {
    if (REXCVAR_GET(xma_trace_buffers))
      REXLOG_INFO("xma: ctx {} game seeked during a pass: read {} -> {} (pass reached {})", id_,
                  uint32_t(initial_data.input_buffer_read_offset), uint32_t(fresh.input_buffer_read_offset),
                  uint32_t(data.input_buffer_read_offset));
    current_frame_remaining_subframes_ = 0;
    carry_valid_ = false;
  }
  fresh.error_status = data.error_status;
  // The output read offset is the game's: it advances it as it plays the decoded audio, also while
  // a decode pass runs. Writing back the pass's snapshot undid that progress (a stream context sat
  // at write 4 / read 0, the game waiting for audio it had already taken; GTA V cutscene dialogue
  // stopped after the first block). Only a starved reset (which moves the write offset) touches it.
  if (data.output_buffer_read_offset != initial_data.output_buffer_read_offset) {
    fresh.output_buffer_read_offset = data.output_buffer_read_offset;
  }

  fresh.Store(context_ptr);
}

void XmaContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return;
  }

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return;
    }
  }

  const uint8_t effective_sdc = std::max(static_cast<uint32_t>(1), data->subframe_decode_count);
  int8_t subframes_to_write = std::min(static_cast<int8_t>(current_frame_remaining_subframes_),
                                       static_cast<int8_t>(effective_sdc));

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    const int8_t remaining_until_limit = static_cast<int8_t>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const int8_t raw_frame_read_offset =
      ((kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo) -
      current_frame_remaining_subframes_;

  output_rb->Write(raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset),
                   subframes_to_write * kOutputBytesPerBlock);

  const int8_t headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                              ? data->output_buffer_padding
                              : 0;

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
}

int XmaContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  uint32_t channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_NOISY_DEBUG("XmaContext {}: Codec reinit: rate {} -> {}, channels {} -> {}", id(),
                       av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    for (auto& spare : spare_contexts_) {
      if (REXCVAR_GET(xma_flush_streams) && spare && spare->sample_rate == sample_rate &&
          spare->channels == static_cast<int>(channels)) {
        std::swap(av_context_, spare);  // the current one is kept for its format
        if (!spare->sample_rate) avcodec_free_context(&spare);  // never opened
        avcodec_flush_buffers(av_context_);  // a new stream
        return 1;
      }
    }
    if (av_context_->sample_rate && REXCVAR_GET(xma_flush_streams)) {  // keep it, replacing the oldest spare
      auto& slot = spare_contexts_[next_spare_++ % spare_contexts_.size()];
      if (slot) avcodec_free_context(&slot);
      slot = av_context_;
    } else if (!REXCVAR_GET(xma_flush_streams)) {
      if (AVCodecContext* fresh = FreshContexts::Get().Take(av_codec_, sample_rate, int(channels))) {
        FreshContexts::Get().Free(av_context_);
        av_context_ = fresh;
        return 1;
      }
      FreshContexts::Get().Free(av_context_);
      av_context_ = nullptr;
    } else {
      avcodec_free_context(&av_context_);
    }
    av_context_ = avcodec_alloc_context3(av_codec_);

    av_context_->sample_rate = sample_rate;
    av_context_->channels = channels;
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, NULL) < 0) {
      REXAPU_ERROR("XmaContext: Failed to reopen FFmpeg context");
      return -1;
    }
    return 1;
  }
  return 0;
}

void XmaContext::PreparePacket(uint32_t frame_size, uint32_t frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  assert_true(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XmaContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error sending packet for decoding: {} ({})", id(), errbuf, ret);
    return false;
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error during decoding: {} ({})", id(), errbuf, ret);
    return false;
  }
  return true;
}

void XmaContext::Decode(XMA_CONTEXT_DATA* data) {
  SCOPE_profile_cpu_f("apu");

  if (!data->IsAnyInputBufferValid()) {
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  uint8_t* current_input_buffer = GetCurrentInputBuffer(data);

  input_buffer_.fill(0);

  // Loop-end frame: decode it here (output limited to loop_subframe_end),
  // jump to loop_start afterwards in the next-offset step.
  bool is_loop_end_frame = false;
  if (data->loop_count > 0) {
    const uint32_t loop_end = std::max(kBitsPerPacketHeader, data->loop_end);
    is_loop_end_frame = (data->input_buffer_read_offset == loop_end);
  }

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XmaContext {}: Error - Received 0 for output_buffer_block_count!", id());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const uint32_t current_input_size = GetCurrentInputBufferSize(data);
  const uint32_t current_input_packet_count = current_input_size / kBytesPerPacket;

  const int16_t packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XmaContext {}: Invalid packet index. Input read offset: {}", id(),
                 static_cast<uint32_t>(data->input_buffer_read_offset));
    return;
  }

  uint8_t* packet = current_input_buffer + (packet_index * kBytesPerPacket);
  const uint32_t packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  uint32_t relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const uint8_t skip_count = xma::GetPacketSkipCount(packet);

  // Full packet skip (0xFF) -- no new frames begin in this packet.
  if (skip_count == 0xFF) {
    uint32_t next_input_offset =
        GetNextPacketReadOffset(current_input_buffer, packet_index + 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  kPacketInfo packet_info = GetPacketInfo(packet, relative_offset);
  const uint32_t packet_to_skip = skip_count + 1;
  const uint32_t next_packet_index = packet_index + packet_to_skip;

  // Frame header split across packet boundary.
  if (packet_info.current_frame_size_ == 0) {
    const uint8_t* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    BitStream combined(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    uint64_t frame_size = combined.Peek(kBitsPerFrameHeader);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
  }

  BitStream stream(current_input_buffer, (packet_index + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const uint64_t bits_to_copy = GetAmountOfBitsToRead(static_cast<uint32_t>(stream.BitsRemaining()),
                                                      packet_info.current_frame_size_);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XmaContext {}: There are no bits to copy!", id());
    SwapInputBuffer(data);
    return;
  }

  if (packet_info.isLastFrameInPacket()) {
    if (stream.BitsRemaining() < packet_info.current_frame_size_) {
      const uint8_t* next_packet =
          GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);

  stream = BitStream(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
  stream.SetOffset(relative_offset - kBitsPerPacketHeader);

  xma_frame_.fill(0);

  const uint32_t padding_start =
      static_cast<uint8_t>(stream.Copy(xma_frame_.data() + 1, packet_info.current_frame_size_));

  decoded_frame_.fill(0);

  if (PrepareDecoder(data->sample_rate, bool(data->is_stereo)) == 1) {
    // Reopening the codec restarts its output; the carried tail belongs to the
    // old stream.
    carry_valid_ = false;
  }
  PreparePacket(packet_info.current_frame_size_, padding_start);
  const bool decoded = DecodePacket(av_context_, av_packet_, av_frame_);
  if (REXCVAR_GET(xma_trace_buffers) && dumped_ptr_ && traced_frames_ < 2000 &&
      data->GetCurrentInputBufferAddress() == dumped_ptr_) {
    ++traced_frames_;
    REXLOG_INFO("xma: ctx {} frame at bit {} (packet {}, rel {}) size {} bits, padding {}, decoded {}, carry {}, "
                "codec rate {} ch {}, last frame in packet {}",
                id_, uint32_t(data->input_buffer_read_offset), packet_index, relative_offset,
                packet_info.current_frame_size_, padding_start, decoded, carry_valid_,
                av_context_ ? av_context_->sample_rate : -1, av_context_ ? av_context_->channels : -1,
                packet_info.isLastFrameInPacket());
  }
  if (decoded) {
    ConvertFrame(reinterpret_cast<const uint8_t**>(&av_frame_->data), bool(data->is_stereo),
                 decoded_frame_.data());
    // --xma_dump_raw=PATH: every decoded frame as {u32 context, u32 sample rate, u32 channels,
    // u32 samples per channel, u32 steady-clock ms} + the big-endian int16 PCM the guest reads, to
    // tell decoder artifacts from the game mixer's. The clock lines up with --audio_dump_raw's
    // "audio dump starts at steady ms" log line.
    if (const std::string& path = REXCVAR_GET(xma_dump_raw); !path.empty()) {
      static std::mutex dump_mutex;
      static FILE* dump = nullptr;
      std::lock_guard lock(dump_mutex);
      if (!dump) dump = std::fopen(path.c_str(), "wb");
      if (dump) {
        const uint32_t ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
        uint32_t header[5] = {id_, uint32_t(av_context_->sample_rate), 1u + uint32_t(data->is_stereo),
                              uint32_t(kSamplesPerFrame), ms};
        std::fwrite(header, sizeof(header), 1, dump);
        std::fwrite(decoded_frame_.data(), 1, kBytesPerFrameChannel << data->is_stereo, dump);
      }
    }
    if (REXCVAR_GET(xma_trace)) {
      static uint32_t last_peak[512];
      uint32_t& last = last_peak[id_ & 511];
      const uint32_t peak = FramePeak(decoded_frame_.data(), kBytesPerFrameChannel << data->is_stereo);
      if (peak >= 29000 || (peak >= 3000 && peak > last * 10))
        REXLOG_INFO("xma: ctx {} loud frame peak {} (previous {}), stereo {}, input offset {}, out w/r {}/{}",
                    id_, peak, last, uint32_t(data->is_stereo), uint32_t(data->input_buffer_read_offset),
                    uint32_t(data->output_buffer_write_offset), uint32_t(data->output_buffer_read_offset));
      last = peak;
    }

    // Realign the decoder's output onto the bitstream's sample numbering: the
    // samples of the frame just decoded run from kDecoderStartPadding into this
    // block and finish in the head of the next one.
    const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
    const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;

    // Loop end: limit output to subframes 0..loop_subframe_end.
    const uint8_t decoded_output_limit =
        is_loop_end_frame ? static_cast<uint8_t>((data->loop_subframe_end + 1) << data->is_stereo)
                          : 0;
    // Loop start: skip leading subframes per loop_subframe_skip. skip == 4
    // means the whole frame is a warm-up frame (frame-aligned loop start):
    // decode seeds the codec state, output is fully discarded.
    const uint8_t decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<uint8_t>(data->loop_subframe_skip << data->is_stereo)
                                 : 0;
    loop_start_skip_pending_ = false;

    if (carry_valid_) {
      std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
      std::memcpy(raw_frame_.data() + carry_bytes, decoded_frame_.data(), pad_bytes);

      current_frame_remaining_subframes_ = 4 << data->is_stereo;
      loop_frame_output_limit_ = pending_output_limit_;
      current_frame_remaining_subframes_ -=
          std::min(pending_start_skip_, current_frame_remaining_subframes_);
    }

    std::memcpy(carry_frame_.data(), decoded_frame_.data() + pad_bytes, carry_bytes);
    carry_valid_ = true;
    pending_output_limit_ = decoded_output_limit;
    pending_start_skip_ = decoded_start_skip;
  } else {
    // A dropped frame breaks the carry's adjacency; re-prime rather than splice
    // two blocks that are not neighbors.
    carry_valid_ = false;
  }

  // Compute where to go next.
  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.isLastFrameInPacket()) {
    const uint32_t next_frame_offset =
        (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  uint32_t next_input_offset =
      GetNextPacketReadOffset(current_input_buffer, next_packet_index, current_input_packet_count);

  if (next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
    if (data->IsAnyInputBufferValid()) {
      next_input_offset = xma::GetPacketFrameOffset(
          memory()->TranslatePhysical(data->GetCurrentInputBufferAddress()));

      if (next_input_offset > kMaxFrameSizeinBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

void XmaContext::ConvertFrame(const uint8_t** samples, bool is_two_channel,
                              uint8_t* output_buffer) {
  // Loop through every sample, convert and drop it into the output array.
  // If more than one channel, we need to interleave the samples from each
  // channel next to each other. Always saturate because FFmpeg output is
  // not limited to [-1, 1] (for example 1.095 as seen in 5454082B).
  constexpr float scale = (1 << 15) - 1;
  auto out = reinterpret_cast<int16_t*>(output_buffer);

  // For testing of vectorized versions, stereo audio is common in 4D5307E6,
  // since the first menu frame; the intro cutscene also has more than 2
  // channels.
#if REX_ARCH_AMD64
  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const float*>(samples[0]);
  const __m128 scale_mm = _mm_set1_ps(scale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const float*>(samples[1]);
    const __m128i shufmask = _mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      // Load 8 samples, 4 for each channel.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_1[i]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Interleave channels and byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 4] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i * 2]), out_mm);
    }
  } else {
    const __m128i shufmask = _mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 8) {
      // Load 8 samples, as [in_channel_0 + i * 4] and
      // [in_channel_0 + i * 4 + 16] movups.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_0[i + 4]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 2] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i]), out_mm);
    }
  }
#else
  uint32_t o = 0;
  for (uint32_t i = 0; i < kSamplesPerFrame; i++) {
    for (uint32_t j = 0; j <= uint32_t(is_two_channel); j++) {
      // Select the appropriate array based on the current channel.
      auto in = reinterpret_cast<const float*>(samples[j]);

      // Raw samples sometimes aren't within [-1, 1]
      float scaled_sample = rex::clamp_float(in[i], -1.0f, 1.0f) * scale;

      // Convert the sample and output it in big endian.
      auto sample = static_cast<int16_t>(scaled_sample);
      out[o++] = rex::byte_swap(sample);
    }
  }
#endif
}

}  // namespace rex::audio
