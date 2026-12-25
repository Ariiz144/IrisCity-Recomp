// gtav - Phase A explicit guest D3D9 resource handle table (see resource_table.h).

#include "resource_table.h"

#include <rex/logging.h>

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace gtav::native {
namespace {

std::mutex g_mutex;
std::unordered_map<uint32_t, ResourceHandle> g_handles;
std::atomic<uint32_t> g_next_gen{1};

// Explicit bound surfaces updated directly by SetRenderTarget / SetDepthStencilSurface hooks.
std::array<uint32_t, 4> g_bound_rt = {};
uint32_t g_bound_ds = 0;

struct Stats {
  uint64_t created[5] = {};
  uint64_t released[5] = {};
  uint64_t release_unknown = 0;
  uint64_t rt_binds = 0;
  uint64_t ds_binds = 0;
  uint64_t draw_vb_hit = 0, draw_vb_miss = 0;
  uint64_t draw_ib_hit = 0, draw_ib_miss = 0;
  uint64_t draw_rt_hit = 0, draw_rt_miss = 0;
  uint64_t draw_ds_hit = 0, draw_ds_miss = 0;
  uint64_t rt_match_explicit = 0, rt_mismatch_explicit = 0;
  uint64_t ds_match_explicit = 0, ds_mismatch_explicit = 0;
} g_stats;

uint64_t g_last_log_frame = 0;

}  // namespace

void OnCreateResource(ResourceKind kind, uint32_t guest_obj, uint32_t backing_phys, uint32_t size) {
  if (!guest_obj) return;
  const uint32_t gen = g_next_gen.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard lock(g_mutex);
  ResourceHandle h;
  h.guest_obj = guest_obj;
  h.backing_phys = backing_phys;
  h.size = size;
  h.generation = gen;
  h.kind = kind;
  h.alive = true;
  g_handles[guest_obj] = h;
  const uint32_t k = uint32_t(kind);
  if (k < 5) g_stats.created[k]++;
}

void OnReleaseResource(uint32_t guest_obj, uint32_t new_refcount) {
  if (!guest_obj || new_refcount != 0) return;
  std::lock_guard lock(g_mutex);
  auto it = g_handles.find(guest_obj);
  if (it == g_handles.end()) {
    g_stats.release_unknown++;
    return;
  }
  const uint32_t k = uint32_t(it->second.kind);
  if (k < 5) g_stats.released[k]++;
  g_handles.erase(it);
}

void OnSetRenderTarget(uint32_t index, uint32_t surface) {
  if (index >= 4) return;
  std::lock_guard lock(g_mutex);
  g_bound_rt[index] = surface;
  g_stats.rt_binds++;
}

void OnSetDepthStencilSurface(uint32_t surface) {
  std::lock_guard lock(g_mutex);
  g_bound_ds = surface;
  g_stats.ds_binds++;
}

bool LookupResource(uint32_t guest_obj, ResourceHandle* out) {
  if (!guest_obj) return false;
  std::lock_guard lock(g_mutex);
  auto it = g_handles.find(guest_obj);
  if (it == g_handles.end() || !it->second.alive) return false;
  if (out) *out = it->second;
  return true;
}

void NoteDrawResourceCoverage(uint32_t vb_obj, uint32_t ib_obj, const uint32_t rt_objs[4], uint32_t ds_obj) {
  std::lock_guard lock(g_mutex);
  if (vb_obj) (g_handles.count(vb_obj) ? g_stats.draw_vb_hit : g_stats.draw_vb_miss)++;
  if (ib_obj) (g_handles.count(ib_obj) ? g_stats.draw_ib_hit : g_stats.draw_ib_miss)++;
  for (uint32_t i = 0; i < 4; i++) {
    if (!rt_objs[i]) continue;
    (g_handles.count(rt_objs[i]) ? g_stats.draw_rt_hit : g_stats.draw_rt_miss)++;
    (rt_objs[i] == g_bound_rt[i] ? g_stats.rt_match_explicit : g_stats.rt_mismatch_explicit)++;
  }
  if (ds_obj) {
    (g_handles.count(ds_obj) ? g_stats.draw_ds_hit : g_stats.draw_ds_miss)++;
    (ds_obj == g_bound_ds ? g_stats.ds_match_explicit : g_stats.ds_mismatch_explicit)++;
  }
}

void OnResourceTableSwap(uint64_t frame) {
  if (frame < g_last_log_frame + 300) return;
  g_last_log_frame = frame;
  std::lock_guard lock(g_mutex);
  uint32_t live[5] = {};
  for (const auto& [_, h] : g_handles)
    if (uint32_t(h.kind) < 5) live[uint32_t(h.kind)]++;
  auto pct = [](uint64_t h, uint64_t m) -> double { return (h + m) ? 100.0 * double(h) / double(h + m) : 0.0; };
  REXLOG_INFO("[nvn-phaseA] f={} live[vb={} ib={} tex={} surf={}] "
              "new[vb={} ib={} tex={} surf={}] rel[vb={} ib={} tex={} surf={} unk={}] "
              "binds[rt={} ds={}] "
              "cov[vb={:.1f}% ib={:.1f}% rt={:.1f}% ds={:.1f}%] "
              "rt_match={:.1f}% ds_match={:.1f}%",
              frame, live[1], live[2], live[3], live[4],
              g_stats.created[1], g_stats.created[2], g_stats.created[3], g_stats.created[4],
              g_stats.released[1], g_stats.released[2], g_stats.released[3], g_stats.released[4],
              g_stats.release_unknown,
              g_stats.rt_binds, g_stats.ds_binds,
              pct(g_stats.draw_vb_hit, g_stats.draw_vb_miss),
              pct(g_stats.draw_ib_hit, g_stats.draw_ib_miss),
              pct(g_stats.draw_rt_hit, g_stats.draw_rt_miss),
              pct(g_stats.draw_ds_hit, g_stats.draw_ds_miss),
              pct(g_stats.rt_match_explicit, g_stats.rt_mismatch_explicit),
              pct(g_stats.ds_match_explicit, g_stats.ds_mismatch_explicit));
  g_stats = {};
}

}  // namespace gtav::native
