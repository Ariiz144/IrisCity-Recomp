// gtav - frame-rate limit (--gtav_fps_limit).
//
// The game paces itself in sub_827B5878: while less than N/60 s (N = the int at 0x8391D9D4,
// 2 on the 360) passed since the last frame (timebase), it sleeps. N <= 0 skips the wait.
// --gtav_fps_limit=30 (default) leaves the game's limiter alone; any other value sets N = 0
// and, unless 0 (uncapped), paces frames here to that rate instead. The game itself is not
// the only limit: with the emulated GPU's vblank at 60 Hz (--vsync=true) other waits still
// tie it to the display, so uncapped play also wants --vsync=false.

#include "linux_threads.h"
#include "native/menu.h"

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/input/mnk/mnk_input_driver.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <iterator>
#include <cstring>
#include <cstdint>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#include <immintrin.h>
#else
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#endif

REXCVAR_DEFINE_INT32(gtav_fps_limit, 0, "GTAV",
                     "Frame-rate limit: 30 = the game's own limiter, 0 = uncapped, other = that rate");
REXCVAR_DEFINE_BOOL(gtav_vehicle_30fps, false, "GTAV",
                    "In vehicles, run at the Xbox's 30 fps (the game's own limiter): the driving and flying "
                    "handling is tuned for it and too fast/twitchy above (issue #12). On foot the limit applies");
REXCVAR_DEFINE_BOOL(gtav_timestep_nudge, false, "GTAV",
                    "Keep the frame timestep out of a narrow band around 1/60 s: there the vehicle handling "
                    "runs ~50% faster (#12). Off: the drive test showed the real 60 Hz pacing, not the timestep value, is the trigger");
REXCVAR_DEFINE_INT32(gtav_vehicle_fps, 72, "GTAV",
                     "Frame rate in vehicles when gtav_vehicle_30fps is on: 30 = the game's own limiter (the Xbox). "
                     "Any rate the sleep limiter holds, away from ~60, drives like 30 (drive tests 11-21: 29-55 and "
                     "65-120 fps match; ~60 is ~50% faster, unlimited ~8%). 72: half a 144 Hz display");
REXCVAR_DEFINE_INT32(gtav_vehicle_fps_low, 48, "GTAV",
                     "Vehicles: the steady rate used while the game cannot hold gtav_vehicle_fps (never the "
                     "~60 fps band where the handling runs ~50% fast)");
REXCVAR_DEFINE_INT32(gtav_fps_catchup, 0, "GTAV",
                     "Frame-rate limit: frames the game may run early to get back on schedule after a long one "
                     "(0: RTSS/MangoHud-style flat pacing with no catchup burst)");
REXCVAR_DEFINE_BOOL(gtav_audio_unsync, true, "GTAV",
                    "Above 30 fps: stop the audio update waiting for the next 16 ms audio frame "
                    "(otherwise the game cannot exceed 62.5 fps)");
REXCVAR_DEFINE_BOOL(gtav_clock_carry, true, "GTAV",
                    "Above 30 fps: keep the fraction of a millisecond the game clocks drop every frame "
                    "(they ran slow, and stopped in slow motion: Mission Failed never moved on)");
REXCVAR_DEFINE_BOOL(gtav_no_power_throttling, true, "GTAV",
                    "Windows: opt out of power throttling (EcoQoS / efficiency cores, ignored timer "
                    "resolution) while the window is hidden, minimized or in the background");
REXCVAR_DEFINE_DOUBLE(gtav_lod_scale, 1.0, "GTAV",
                      "World LOD / draw-distance scale (live, 0.5-2.0): writes TU27's OVERRIDE_LODSCALE_THIS_FRAME "
                      "global (CLodScale at 0x83B4F650)");
REXCVAR_DEFINE_DOUBLE(gtav_detail_lod_scale, 1.0, "GTAV",
                      "Object detail LOD switch distance scale (live, 0.5-2.5): writes TU27's CLodScale+52 "
                      "and +56..+80 category multipliers (combined effective scale capped at 2.5x to prevent "
                      "overflowing the guest render-phase visibility bucket sub_82710F08)");

namespace {

constexpr uint32_t kFrameIntervalVblanks = 0x8391D9D4;  // N: frame time in 1/60 s units
// The audio update (sub_831D8A68, run by the thread in sub_82488170 that the main loop waits on
// every frame) polls up to 1 s for the audio engine's next frame (768 samples at 48 kHz = 16 ms);
// the main loop therefore never exceeds 62.5 fps. When that poll times out the game sets this
// byte and stops waiting from then on: its own no-audio-sync fallback, set here instead.
constexpr uint32_t kAudioSyncTimedOut = 0x83D0D4CD;

void Store32(uint8_t* base, uint32_t addr, int32_t value) {
  uint8_t* p = base + addr;
  p[0] = uint8_t(uint32_t(value) >> 24), p[1] = uint8_t(value >> 16), p[2] = uint8_t(value >> 8);
  p[3] = uint8_t(value);
}

// TU27 CLodScale singleton (verified from GET_LODSCALE sub_82CF1510, OVERRIDE_LODSCALE_THIS_FRAME
// sub_827DB5C0, and CLodScale::Update sub_827FDC80).
constexpr uint32_t kLodScaleBase = 0x83B4F650;
constexpr uint32_t kLodScaleGlobal = kLodScaleBase + 0x00;     // 0x83B4F650: base global scale
constexpr uint32_t kLodScaleCutscene = kLodScaleBase + 0x04;   // 0x83B4F654: cutscene/interior scale
constexpr uint32_t kLodScaleOverride = kLodScaleBase + 0x0C;   // 0x83B4F65C: BE float override
constexpr uint32_t kLodScaleBaseCats = kLodScaleBase + 0x10;   // 0x83B4F660..0x83B4F67C: 7 base cats + +44
constexpr uint32_t kLodScaleCurrent = kLodScaleBase + 0x30;    // 0x83B4F680: BE float root world LOD scale
constexpr uint32_t kLodScaleDetail = kLodScaleBase + 0x34;     // 0x83B4F684: BE float render-thread LOD scale
constexpr uint32_t kLodScaleScaledCats = kLodScaleBase + 0x38; // 0x83B4F688..0x83B4F6A0: 7 scaled category floats
constexpr uint32_t kLodScaleFlags = kLodScaleBase + 0x54;      // 0x83B4F6A4: bit 0x80 enables override
constexpr uint32_t kLodScaleRenderGlobal = 0x83916D48;         // written by sub_827E9E90 from root scale

// TU27 pause menu active/restarting flags (verified from IS_PAUSE_MENU_ACTIVE sub_82265E60 and sub_8223A798).
constexpr uint32_t kPauseMenuActive = 0x839F64F1;
constexpr uint32_t kPauseMenuExiting = 0x839F64DB;

void StoreFloatBE(uint8_t* base, uint32_t addr, float value) {
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  Store32(base, addr, int32_t(bits));
}

float LoadFloatBE(const uint8_t* base, uint32_t addr) {
  const uint8_t* p = base + addr;
  uint32_t bits = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
  float v = 0.0f;
  std::memcpy(&v, &bits, sizeof(v));
  return v;
}

void ApplyLodAndPauseState(uint8_t* base) {
  static bool logged_active = false;
  static float last_requested = 1.0f;
  const float scale = float(std::clamp(REXCVAR_GET(gtav_lod_scale), 0.5, 2.0));
  if (std::fabs(scale - 1.0f) > 0.001f) {
    StoreFloatBE(base, kLodScaleOverride, scale);
    base[kLodScaleFlags] |= 0x80;
    if (!logged_active || std::fabs(scale - last_requested) > 0.01f) {
      REXLOG_INFO("[gtav] lod scale override {:.2f}x (CLodScale current {:.2f})", scale,
                  LoadFloatBE(base, kLodScaleCurrent));
      logged_active = true;
      last_requested = scale;
    }
  } else if (logged_active) {
    REXLOG_INFO("[gtav] lod scale override cleared (game default)");
    logged_active = false;
    last_requested = 1.0f;
  }
  static bool logged_detail = false;
  static float last_detail = 1.0f;
  const float detail = float(std::clamp(REXCVAR_GET(gtav_detail_lod_scale), 0.5, 2.5));
  if (std::fabs(detail - 1.0f) > 0.001f) {
    if (!logged_detail || std::fabs(detail - last_detail) > 0.01f) {
      REXLOG_INFO("[gtav] detail lod scale override {:.2f}x (CLodScale+52/+56..+80, capped <= 2.50x)", detail);
      logged_detail = true;
      last_detail = detail;
    }
  } else if (logged_detail) {
    REXLOG_INFO("[gtav] detail lod scale override cleared (game default)");
    logged_detail = false;
    last_detail = 1.0f;
  }
  const bool paused = base[kPauseMenuActive] != 0 && base[kPauseMenuExiting] == 0;
  gtav::native::menu::SetGamePaused(paused);
}

#ifdef _WIN32
// Windows rounds every host sleep (this limiter's and the guest's) up to the 15.6 ms system tick
// unless the process asks for 1 ms; at 60 fps that alone costs whole frames.
const bool g_timer_resolution = [] { return timeBeginPeriod(1) == TIMERR_NOERROR; }();

// Windows 11 power throttling: a process whose windows are hidden or minimized (or just not in
// front) may get EcoQoS (efficiency cores on hybrid CPUs, lower clocks) and has its timer
// resolution request ignored, so every guest sleep rounds up to 15.6 ms again. Opt out of both
// (--gtav_no_power_throttling; checked every frame so an A/B can flip it in one run).
void ApplyPowerThrottling() {
  static int applied = -1;
  int off = REXCVAR_GET(gtav_no_power_throttling) ? 1 : 0;
  if (off == applied) return;
  applied = off;
  PROCESS_POWER_THROTTLING_STATE state = {};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask =
      off ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION : 0;
  state.StateMask = 0;  // with ControlMask 0: the system decides again
  SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}
#else
void ApplyPowerThrottling() {}
#endif

// fwTimer::Update (sub_8352BEC8) turns the timebase delta since the last frame (u64 at 0x83DDDF90,
// times the float at 0x820C9A00) into the frame timestep. Measured with the drivetest command: every
// sleep-limited rate from 29 to 120 fps accelerates like 30 fps except within ~0.4 ms of 16.67 ms
// (60 fps: +50%; 59 / 61 fps, frames partly in the band: +5-8%; uncapped: +8%). Before the update
// runs, a delta in the band is moved just outside it by shifting the stored last timebase; the
// difference is paid back on later frames, so the game clock loses nothing.
constexpr uint32_t kTimerLastTicks = 0x83DDDF90, kTimerTickScale = 0x820C9A00;
uint64_t Load64(const uint8_t* base, uint32_t a) { uint64_t v; std::memcpy(&v, base + a, 8); return __builtin_bswap64(v); }
void Store64(uint8_t* base, uint32_t a, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(base + a, &v, 8); }
float LoadF32(const uint8_t* base, uint32_t a) { uint32_t v; std::memcpy(&v, base + a, 4); return std::bit_cast<float>(__builtin_bswap32(v)); }
double g_timestep_debt = 0;  // seconds the game clock is behind real time (+) from nudges
uint64_t g_timestep_nudged = 0;

void NudgeTimestep(uint8_t* base) {
  constexpr double kSixty = 1.0 / 60.0, kLo = kSixty - 0.00045, kHi = kSixty + 0.00045;
  const uint64_t last = Load64(base, kTimerLastTicks);
  const double scale = LoadF32(base, kTimerTickScale);
  if (!last || scale <= 0) return;
  const uint64_t now = rex::chrono::Clock::QueryGuestTickCount();
  if (now <= last) return;
  const double dt = double(now - last) * scale;
  if (dt > 0.1) return;  // loading / pause: leave it
  double target = dt;
  if (dt > kLo && dt < kHi) {
    target = g_timestep_debt > 0 ? kHi + 0.00005 : kLo - 0.00005;
    ++g_timestep_nudged;
  } else if (g_timestep_debt != 0) {  // pay back, up to 1 ms a frame, without entering the band
    double t = dt + std::clamp(g_timestep_debt, -0.001, 0.001);
    if (!(t > kLo && t < kHi) && t > 0.001) target = t;
  }
  if (target == dt) return;
  g_timestep_debt += dt - target;
  // The update reads mftb itself a moment later: shifting "last" moves its delta by the same amount.
  const int64_t shift = int64_t((dt - target) / scale);
  Store64(base, kTimerLastTicks, last + uint64_t(shift));
}

std::chrono::steady_clock::time_point g_work_start{};
double g_work_ms[64] = {};
uint32_t g_work_n = 0;
bool g_vehicle_low = false;
std::chrono::steady_clock::time_point g_low_since{};
int32_t VehicleRate() {
  const int32_t high = REXCVAR_GET(gtav_vehicle_fps), low = REXCVAR_GET(gtav_vehicle_fps_low);
  if (high <= 0 || low <= 0 || low >= high) return high;
  const uint32_t n = std::min<uint32_t>(g_work_n, 64);
  if (n < 32) return g_vehicle_low ? low : high;
  uint32_t over = 0, roomy = 0;
  const double high_ms = 1000.0 / high;
  for (uint32_t i = 0; i < n; i++) over += g_work_ms[i] > high_ms * 0.97, roomy += g_work_ms[i] < high_ms * 0.8;
  const auto now = std::chrono::steady_clock::now();
  if (!g_vehicle_low && over > n / 4) g_vehicle_low = true, g_low_since = now;
  else if (g_vehicle_low && roomy > n * 9 / 10 && now - g_low_since > std::chrono::seconds(3)) g_vehicle_low = false;
  return g_vehicle_low ? low : high;
}

// fwTimer::Update keeps eight clocks (GET_GAME_TIMER's among them), each {+0 time ms, +4 frame
// count, +8 previous time, +12 step s, +16 step ms, +20 1/step}, and advances a clock's time by
// -fctiwz(step * -1000.0f): the fraction of a millisecond is dropped every frame. At the 360's 30 fps
// that is small; uncapped every clock runs slow (144 fps: 6.94 ms frames count 6, ~13%) and in slow
// motion, where a scaled step is under 1 ms, the clocks stop. Mission Failed slows time and waits on
// the game timer, so above 30 fps it never moved on (WASTED was the script timers' version, #21,
// script_timer_fix.cpp). Each clock the update advanced (frame count +1, time + the truncated step)
// gets its dropped fraction carried and added back once it reaches a whole millisecond.
constexpr uint32_t kClockBase = 0x83DE0000;
constexpr uint32_t kClocks[] = {kClockBase - 9408, kClockBase - 9296, kClockBase - 9268, kClockBase - 9240,
                                kClockBase - 9212, kClockBase - 9184, kClockBase - 9124, kClockBase - 9092};
constexpr uint32_t kClockMinusMs = 0x8201CD20;  // float -1000.0, the factor the update truncates
constexpr size_t kNumClocks = std::size(kClocks);
uint32_t Load32(const uint8_t* base, uint32_t a) { uint32_t v; std::memcpy(&v, base + a, 4); return __builtin_bswap32(v); }
float g_clock_carry[kNumClocks] = {};
uint32_t g_carried_ms = 0;    // added to the game timer since the last LogClockRate line
uint32_t g_clamped_dt = 0;    // frames hitting fwTimer's ~66.7 ms cap (real time dropped)
uint32_t g_paused_frames = 0; // frames where the game timer did not advance (pause/reset)
uint32_t g_slowmo_frames = 0; // frames advancing < 15 ms (slow-mo/wheel/ability)
float g_max_step_ms = 0.0f;

struct ClockSnapshot {
  uint32_t time[kNumClocks], frames[kNumClocks];
};
ClockSnapshot SnapshotClocks(const uint8_t* base) {
  ClockSnapshot s;
  for (size_t i = 0; i < kNumClocks; i++) s.time[i] = Load32(base, kClocks[i]), s.frames[i] = Load32(base, kClocks[i] + 4);
  return s;
}
// Every 3000 updates: how far the game clock (GET_GAME_TIMER's) moved against real time, and how
// much of that the carry added. At time scale 1 the two should match; without the carry the clock
// lagged by the dropped fractions.
void LogClockRate(const uint8_t* base) {
  using clock = std::chrono::steady_clock;
  static uint32_t updates = 0, game_start = 0;
  static clock::time_point real_start;
  const uint32_t game = Load32(base, kClockBase - 9240);
  if (updates++ == 0) {
    game_start = game, real_start = clock::now(), g_carried_ms = 0, g_clamped_dt = 0, g_paused_frames = 0,
    g_slowmo_frames = 0, g_max_step_ms = 0.0f;
    return;
  }
  if (updates < 3000) return;
  const double real_ms = std::chrono::duration<double, std::milli>(clock::now() - real_start).count();
  REXLOG_INFO("[clock] game timer +{} ms in {:.0f} ms real over {} frames ({} ms carried, {} clamped >=66ms, {} paused, {} slowmo, max step {:.1f} ms)",
              game - game_start, real_ms, updates - 1, g_carried_ms, g_clamped_dt, g_paused_frames, g_slowmo_frames,
              g_max_step_ms);
  updates = 0;
  g_carried_ms = 0;
  g_clamped_dt = 0;
  g_paused_frames = 0;
  g_slowmo_frames = 0;
  g_max_step_ms = 0.0f;
}
void CarryClocks(uint8_t* base, const ClockSnapshot& before) {
  static const bool factor_ok = [&] {  // the build this was read from
    const bool ok = LoadF32(base, kClockMinusMs) == -1000.0f;
    if (!ok) REXLOG_WARN("[clock] carry off: the factor at {:08X} is not -1000", kClockMinusMs);
    return ok;
  }();
  if (!factor_ok) return;
  LogClockRate(base);
  for (size_t i = 0; i < kNumClocks; i++) {
    const uint32_t a = kClocks[i];
    const uint32_t time = Load32(base, a);
    // The game's product in single precision, so the carry is exactly what fctiwz dropped.
    const float ms = -(LoadF32(base, a + 12) * -1000.0f);
    if (a == kClockBase - 9240) {
      if (ms > g_max_step_ms) g_max_step_ms = ms;
      if (ms >= 66.0f) g_clamped_dt++;
      if (time == before.time[i]) g_paused_frames++;
      else if (ms > 0.0f && ms < 15.0f) g_slowmo_frames++;
    }
    if (Load32(base, a + 4) != before.frames[i] + 1 || !(ms > 0.0f && ms < 1000.0f) ||
        time - before.time[i] != uint32_t(std::trunc(ms))) {
      g_clock_carry[i] = 0.0f;  // not advanced normally this frame (paused, reset): start over
      continue;
    }
    float& carry = g_clock_carry[i];
    carry += ms - std::trunc(ms);
    if (carry >= 1.0f) {
      const uint32_t extra = uint32_t(carry);
      carry -= float(extra);
      Store32(base, a, int32_t(time + extra));
      if (a == kClockBase - 9240) g_carried_ms += extra;
    }
  }
}

// RTSS / MangoHud-style hybrid frame pacer: coarse high-res sleep leaving ~1.8 ms headroom,
// then a tight CPU spin-wait to hit the target deadline within ~0.02 ms without OS wake jitter.
void WaitUntilPrecise(std::chrono::steady_clock::time_point target) {
  using clock = std::chrono::steady_clock;
  constexpr auto kSpinLead = std::chrono::microseconds(1800);
#ifdef _WIN32
  thread_local HANDLE hi_res_timer = CreateWaitableTimerExW(
      nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#endif
  for (;;) {
    const auto now = clock::now();
    if (now >= target) break;
    const auto rem = target - now;
    if (rem > kSpinLead) {
      const auto sleep_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(rem - kSpinLead).count();
#ifdef _WIN32
      if (hi_res_timer) {
        LARGE_INTEGER due{};
        // Negative = relative interval in 100 ns units.
        due.QuadPart = -(sleep_ns / 100);
        if (due.QuadPart < 0 && SetWaitableTimer(hi_res_timer, &due, 0, nullptr, nullptr, FALSE)) {
          WaitForSingleObject(hi_res_timer, INFINITE);
          continue;
        }
      }
#endif
      std::this_thread::sleep_for(std::chrono::nanoseconds(sleep_ns));
    } else {
#if defined(__x86_64__) || defined(_M_X64)
      _mm_pause();
#elif defined(_WIN32)
      YieldProcessor();
#else
      std::this_thread::yield();
#endif
    }
  }
}

}  // namespace

namespace gtav { void RadarZoomFrame(uint8_t* base); }  // radar_zoom_fix.cpp

REX_EXTERN(__imp__sub_827B5878);
REX_HOOK_RAW(sub_827B5878) {
  gtav::linux_threads::Note(gtav::linux_threads::kMain);
  {  // (the frame's work: since the end of the last frame's wait)
    const auto now = std::chrono::steady_clock::now();
    if (g_work_start.time_since_epoch().count())
      g_work_ms[g_work_n++ % 64] = std::chrono::duration<double, std::milli>(now - g_work_start).count();
  }
  struct WorkMark {
    ~WorkMark() { g_work_start = std::chrono::steady_clock::now(); }
  } work_mark;
  ApplyPowerThrottling();
  ApplyLodAndPauseState(base);
  gtav::RadarZoomFrame(base);
  int32_t limit = REXCVAR_GET(gtav_fps_limit);
  if (REXCVAR_GET(gtav_vehicle_30fps)) {
    // The player's context comes from the game (pc_controls.cpp, also without keyboard/mouse).
    using C = rex::input::mnk::InputContext;
    switch (rex::input::mnk::GetGameplayContext()) {
      case C::kCar: case C::kBike: case C::kBicycle: case C::kBoat: case C::kAircraft: case C::kSub:
        // (never 56-64: at ~60 fps the handling runs ~50% fast; see gtav_vehicle_fps)
        limit = VehicleRate();
        if (limit <= 0 || (limit > 55 && limit < 65)) limit = 30;
        if (REXCVAR_GET(gtav_fps_limit) > 0 && REXCVAR_GET(gtav_fps_limit) < limit) limit = REXCVAR_GET(gtav_fps_limit);
        break;
      default: break;
    }
  }
  // Always bypass the game's own imprecise vblank waiter when using our precision limiter (even
  // at 30 fps) so frame pacing matches RTSS / MangoHud without needing an external hook overlay.
  Store32(base, kFrameIntervalVblanks, 0);
  if (limit != 30 && REXCVAR_GET(gtav_audio_unsync)) base[kAudioSyncTimedOut] = 1;
  __imp__sub_827B5878(ctx, base);
  if (limit <= 0) return;
  using clock = std::chrono::steady_clock;
  static clock::time_point next{};
  static int32_t last_limit = 0;
  const auto period = std::chrono::duration_cast<clock::duration>(
      std::chrono::duration<double>(1.0 / double(limit)));
  const auto now = clock::now();
  if (limit != last_limit || next.time_since_epoch().count() == 0) {
    last_limit = limit;
    next = now + period;
    return;
  }
  if (next > now) WaitUntilPrecise(next);
  const auto done = clock::now();
  const auto behind = std::max(0, REXCVAR_GET(gtav_fps_catchup)) * period;
  // Reset cleanly on overrun when catchup == 0 (no alternating short/long burst frames).
  next = (behind.count() > 0) ? std::max(next + period, done - behind) : (done >= next + period ? done + period : next + period);
}

REX_EXTERN(__imp__sub_8352BEC8);
REX_HOOK_RAW(sub_8352BEC8) {
  if (REXCVAR_GET(gtav_timestep_nudge)) NudgeTimestep(base);
  if (!REXCVAR_GET(gtav_clock_carry)) {
    __imp__sub_8352BEC8(ctx, base);
    return;
  }
  const ClockSnapshot before = SnapshotClocks(base);
  __imp__sub_8352BEC8(ctx, base);
  CarryClocks(base, before);
}

// TU27 CLodScale::Update (called once/frame from sub_82833648).
// Computes root scale (+48), all 7 scaled category LOD multipliers (+56..+80 = [+16..+40] * root),
// and copies root scale to g_LodScale (0x83916D48). Applying gtav_detail_lod_scale to +56..+80
// (and +52 in sub_82ED20B0) scales object/entity/prop/building LOD thresholds independently of
// the root world draw-distance override.
REX_EXTERN(__imp__sub_827FDC80);
REX_HOOK_RAW(sub_827FDC80) {
  __imp__sub_827FDC80(ctx, base);
  static bool dumped = false;
  if (!dumped) {
    dumped = true;
    REXLOG_INFO(
        "[gtav] CLodScale defaults: +0={:.2f} +4={:.2f} baseCats=[{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f}] "
        "+44={:.2f} | root+48={:.2f} detail+52={:.2f} render={:.2f} "
        "scaledCats=[{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f}]",
        LoadFloatBE(base, kLodScaleGlobal), LoadFloatBE(base, kLodScaleCutscene),
        LoadFloatBE(base, kLodScaleBaseCats + 0), LoadFloatBE(base, kLodScaleBaseCats + 4),
        LoadFloatBE(base, kLodScaleBaseCats + 8), LoadFloatBE(base, kLodScaleBaseCats + 12),
        LoadFloatBE(base, kLodScaleBaseCats + 16), LoadFloatBE(base, kLodScaleBaseCats + 20),
        LoadFloatBE(base, kLodScaleBaseCats + 24), LoadFloatBE(base, kLodScaleBaseCats + 28),
        LoadFloatBE(base, kLodScaleCurrent), LoadFloatBE(base, kLodScaleDetail),
        LoadFloatBE(base, kLodScaleRenderGlobal), LoadFloatBE(base, kLodScaleScaledCats + 0),
        LoadFloatBE(base, kLodScaleScaledCats + 4), LoadFloatBE(base, kLodScaleScaledCats + 8),
        LoadFloatBE(base, kLodScaleScaledCats + 12), LoadFloatBE(base, kLodScaleScaledCats + 16),
        LoadFloatBE(base, kLodScaleScaledCats + 20), LoadFloatBE(base, kLodScaleScaledCats + 24));
  }
  const float detail = float(std::clamp(REXCVAR_GET(gtav_detail_lod_scale), 0.5, 2.5));
  if (std::fabs(detail - 1.0f) > 0.001f) {
    constexpr float kMaxEffectiveLod = 2.50f;  // prevents sub_82710F08 bucket overflow (~8k draws)
    for (uint32_t i = 0; i < 7; i++) {
      const uint32_t addr = kLodScaleScaledCats + i * 4;
      StoreFloatBE(base, addr, std::min(LoadFloatBE(base, addr) * detail, kMaxEffectiveLod));
    }
  }
}

// TU27 render-thread draw-list scene setter: overwrites CLodScale+52 (0x83B4F684) from
// drawListData+1652 (which sub_82ED62B0 copied from CLodScale+48). Re-apply gtav_detail_lod_scale
// right after it so sub_827E9940, sub_827E9A40, and sub_826D6A30 pick it up independently.
REX_EXTERN(__imp__sub_82ED20B0);
REX_HOOK_RAW(sub_82ED20B0) {
  __imp__sub_82ED20B0(ctx, base);
  const float detail = float(std::clamp(REXCVAR_GET(gtav_detail_lod_scale), 0.5, 2.5));
  if (std::fabs(detail - 1.0f) > 0.001f) StoreFloatBE(base, kLodScaleDetail, detail);
}
