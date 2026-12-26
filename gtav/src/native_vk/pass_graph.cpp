// gtav/src/native_vk - Phase B explicit NVN-style dynamic-rendering PassGraph (see pass_graph.h).

#include "pass_graph.h"
#include "vk13_device.h"

#include <rex/logging.h>

#include <unordered_map>

namespace gtav::native_vk {
namespace {

struct SurfaceState {
  SurfaceUsage usage = SurfaceUsage::kUndefined;
  bool dirty = false;
};

PassKey g_active{};
bool g_has_active = false;
PassKey g_last_raw{};
bool g_has_last_raw = false;
uint64_t g_last_vs = 0, g_last_ps = 0;
uint32_t g_shader_binds = 0;
std::unordered_map<uint32_t, SurfaceState> g_surface_state;
PassGraphFrameStats g_cur{};
PassGraphFrameStats g_sum{};
uint64_t g_sum_shader_binds = 0;
uint32_t g_frames = 0;

bool IsSubsetPass(const PassKey& outer, const PassKey& inner, bool depth_test_or_write) {
  if (inner.color_count > outer.color_count) return false;
  for (uint32_t i = 0; i < inner.color_count; i++) {
    if (inner.color[i] && inner.color[i] != outer.color[i]) return false;
  }
  if (inner.depth) {
    return inner.depth == outer.depth;
  }
  // Color-only draw inside a pass that also has depth attached: compatible when depth is untouched.
  return !depth_test_or_write;
}

uint32_t TransitionTo(uint32_t surf, SurfaceUsage want) {
  if (!surf) return 0;
  SurfaceState& st = g_surface_state[surf];
  const bool need_barrier = (st.usage != want) || (st.dirty && (want == SurfaceUsage::kShaderRead ||
                                                                 want == SurfaceUsage::kTransferSrc ||
                                                                 want == SurfaceUsage::kDepthRead));
  st.usage = want;
  st.dirty = (want == SurfaceUsage::kColorWrite || want == SurfaceUsage::kDepthWrite ||
              want == SurfaceUsage::kTransferDst);
  return need_barrier ? 1u : 0u;
}

void OpenPass(const PassKey& key) {
  uint32_t imgs = 0;
  for (uint32_t i = 0; i < key.color_count; i++) imgs += TransitionTo(key.color[i], SurfaceUsage::kColorWrite);
  if (key.depth) imgs += TransitionTo(key.depth, SurfaceUsage::kDepthWrite);
  if (imgs) {
    // All attachment transitions coalesce into ONE vkCmdPipelineBarrier2 call.
    g_cur.barrier_batches++;
    g_cur.image_barriers += imgs;
  }
  g_active = key;
  g_has_active = true;
  g_cur.merged_passes++;
}

PassKey MakeKey(const uint32_t rt_objs[4], uint32_t ds_obj) {
  PassKey k;
  k.depth = ds_obj;
  for (uint32_t i = 0; i < 4; i++) {
    if (rt_objs[i]) {
      k.color[k.color_count++] = rt_objs[i];
    }
  }
  return k;
}

}  // namespace

void PassGraphBeginFrame(uint64_t frame) {
  if (frame == 0) (void)ProbeVk13Caps();
  g_active = {};
  g_has_active = false;
  g_has_last_raw = false;
  g_last_vs = g_last_ps = 0;
  g_shader_binds = 0;
  g_cur = {};
  g_surface_state.clear();
}

void PassGraphRecordDraw(const uint32_t rt_objs[4], uint32_t ds_obj, uint64_t vs_hash, uint64_t ps_hash,
                         bool depth_test_or_write) {
  g_cur.draws++;
  if (vs_hash != g_last_vs || ps_hash != g_last_ps) {
    g_last_vs = vs_hash;
    g_last_ps = ps_hash;
    g_shader_binds++;
  }
  const PassKey k = MakeKey(rt_objs, ds_obj);
  if (!k.color_count && !k.depth) return;

  if (!g_has_last_raw || !(g_last_raw == k)) {
    g_cur.raw_switches++;
    g_last_raw = k;
    g_has_last_raw = true;
  }

  if (g_has_active && IsSubsetPass(g_active, k, depth_test_or_write)) return;
  OpenPass(k);
}

void PassGraphRecordClear(const uint32_t rt_objs[4], uint32_t ds_obj, uint32_t) {
  g_cur.clears++;
  const PassKey k = MakeKey(rt_objs, ds_obj);
  if (!k.color_count && !k.depth) return;
  if (!g_has_active || !IsSubsetPass(g_active, k, ds_obj != 0)) {
    OpenPass(k);
  }
}

void PassGraphRecordResolve(uint32_t src_rt, uint32_t dst_tex) {
  g_cur.resolves++;
  uint32_t imgs = 0;
  if (src_rt) imgs += TransitionTo(src_rt, SurfaceUsage::kTransferSrc);
  if (dst_tex) imgs += TransitionTo(dst_tex, SurfaceUsage::kTransferDst);
  if (imgs) {
    g_cur.barrier_batches++;
    g_cur.image_barriers += imgs;
  }
  g_has_active = false;
  g_has_last_raw = false;
}

PassGraphFrameStats PassGraphEndFrame(uint64_t frame) {
  g_sum.draws += g_cur.draws;
  g_sum.raw_switches += g_cur.raw_switches;
  g_sum.merged_passes += g_cur.merged_passes;
  g_sum.barrier_batches += g_cur.barrier_batches;
  g_sum.image_barriers += g_cur.image_barriers;
  g_sum.clears += g_cur.clears;
  g_sum.resolves += g_cur.resolves;
  g_sum_shader_binds += g_shader_binds;
  g_frames++;

  if (g_frames == 300) {
    const double n = double(g_frames);
    REXLOG_INFO("[nvn-phaseB] f={} avg/frame: draws={:.0f} raw_passes={:.1f} -> dyn_passes={:.1f} "
                "sync2_batches={:.1f} ({:.1f} img_barriers) eds3_shader_binds={:.0f} clears={:.1f} resolves={:.1f}",
                frame, g_sum.draws / n, g_sum.raw_switches / n, g_sum.merged_passes / n,
                g_sum.barrier_batches / n, g_sum.image_barriers / n, g_sum_shader_binds / n,
                g_sum.clears / n, g_sum.resolves / n);
    g_sum = {};
    g_sum_shader_binds = 0;
    g_frames = 0;
  }
  return g_cur;
}

}  // namespace gtav::native_vk
