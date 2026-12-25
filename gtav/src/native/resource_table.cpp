// gtav - Phase A2 explicit RAGE + XDK guest resource handle table (see resource_table.h).

#include "resource_table.h"

#include <rex/logging.h>

#include <array>
#include <atomic>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

namespace gtav::native {
namespace {

std::mutex g_mutex;
std::unordered_map<uint32_t, ResourceHandle> g_by_obj;
std::unordered_map<uint32_t, uint32_t> g_phys_count[5];  // backing_phys -> refcount of live handles
std::atomic<uint32_t> g_next_gen{1};

std::array<uint32_t, 4> g_bound_rt = {};
uint32_t g_bound_ds = 0;

struct Stats {
  uint64_t created_dyn[5] = {};
  uint64_t created_rsc[5] = {};
  uint64_t removed[5] = {};
  uint64_t rt_binds = 0, ds_binds = 0;
  uint64_t vb_hit = 0, vb_miss = 0;
  uint64_t ib_hit = 0, ib_miss = 0;
  uint64_t rt_hit = 0, rt_miss = 0;
  uint64_t ds_hit = 0, ds_miss = 0;
  uint64_t rt_match = 0, rt_mismatch = 0;
  uint64_t ds_match = 0, ds_mismatch = 0;
} g_stats;

uint64_t g_last_log_frame = 0;

void EraseHandleLocked(uint32_t guest_obj) {
  auto it = g_by_obj.find(guest_obj);
  if (it == g_by_obj.end()) return;
  const uint32_t k = uint32_t(it->second.kind);
  const uint32_t phys = it->second.backing_phys;
  if (k < 5) {
    g_stats.removed[k]++;
    if (phys) {
      auto pit = g_phys_count[k].find(phys);
      if (pit != g_phys_count[k].end()) {
        if (--pit->second == 0) g_phys_count[k].erase(pit);
      }
    }
  }
  g_by_obj.erase(it);
}

}  // namespace

void OnRegisterResource(ResourceKind kind, uint32_t guest_obj, uint32_t backing_phys, bool streamed) {
  if (!guest_obj) return;
  const uint32_t gen = g_next_gen.fetch_add(1, std::memory_order_relaxed);
  const uint32_t k = uint32_t(kind);
  std::lock_guard lock(g_mutex);
  if (g_by_obj.count(guest_obj)) EraseHandleLocked(guest_obj);
  g_by_obj[guest_obj] = {guest_obj, backing_phys, gen, kind, streamed};
  if (k < 5) {
    if (backing_phys) g_phys_count[k][backing_phys]++;
    (streamed ? g_stats.created_rsc[k] : g_stats.created_dyn[k])++;
  }
}

void OnUnregisterResource(uint32_t guest_obj) {
  if (!guest_obj) return;
  std::lock_guard lock(g_mutex);
  EraseHandleLocked(guest_obj);
}

void OnReleaseResource(uint32_t guest_obj, uint32_t new_refcount) {
  if (!guest_obj || new_refcount != 0) return;
  std::lock_guard lock(g_mutex);
  EraseHandleLocked(guest_obj);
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

void NoteDrawCoverageA2(uint32_t vb_phys, uint32_t ib_phys, const uint32_t rt_objs[4], uint32_t ds_obj) {
  std::lock_guard lock(g_mutex);
  if (vb_phys) (g_phys_count[1].count(vb_phys) ? g_stats.vb_hit : g_stats.vb_miss)++;
  if (ib_phys) (g_phys_count[2].count(ib_phys) ? g_stats.ib_hit : g_stats.ib_miss)++;
  for (uint32_t i = 0; i < 4; i++) {
    if (!rt_objs[i]) continue;
    (g_by_obj.count(rt_objs[i]) ? g_stats.rt_hit : g_stats.rt_miss)++;
    (rt_objs[i] == g_bound_rt[i] ? g_stats.rt_match : g_stats.rt_mismatch)++;
  }
  if (ds_obj) {
    (g_by_obj.count(ds_obj) ? g_stats.ds_hit : g_stats.ds_miss)++;
    (ds_obj == g_bound_ds ? g_stats.ds_match : g_stats.ds_mismatch)++;
  }
}

void OnResourceTableSwap(uint64_t frame) {
  if (frame < g_last_log_frame + 300) return;
  g_last_log_frame = frame;
  std::lock_guard lock(g_mutex);
  uint32_t live[5] = {};
  for (const auto& [_, h] : g_by_obj)
    if (uint32_t(h.kind) < 5) live[uint32_t(h.kind)]++;
  auto pct = [](uint64_t h, uint64_t m) -> double { return (h + m) ? 100.0 * double(h) / double(h + m) : 0.0; };
  REXLOG_INFO("[nvn-phaseA2] f={} live[vb={} ib={} tex={} surf={}] "
              "dyn[vb={} ib={} tex={} surf={}] rsc[vb={} ib={} tex={}] del[vb={} ib={} tex={} surf={}] "
              "cov[vb={:.1f}% ib={:.1f}% rt={:.1f}% ds={:.1f}%] "
              "rt_match={:.1f}% ds_match={:.1f}%",
              frame, live[1], live[2], live[3], live[4],
              g_stats.created_dyn[1], g_stats.created_dyn[2], g_stats.created_dyn[3], g_stats.created_dyn[4],
              g_stats.created_rsc[1], g_stats.created_rsc[2], g_stats.created_rsc[3],
              g_stats.removed[1], g_stats.removed[2], g_stats.removed[3], g_stats.removed[4],
              pct(g_stats.vb_hit, g_stats.vb_miss),
              pct(g_stats.ib_hit, g_stats.ib_miss),
              pct(g_stats.rt_hit, g_stats.rt_miss),
              pct(g_stats.ds_hit, g_stats.ds_miss),
              pct(g_stats.rt_match, g_stats.rt_mismatch),
              pct(g_stats.ds_match, g_stats.ds_mismatch));
  {
    std::ifstream st("/proc/self/status");
    std::string line, rss = "?", anon = "?", file = "?", shmem = "?";
    auto val = [](const std::string& l) {
      size_t p = l.find_first_of("0123456789");
      return p == std::string::npos ? std::string("?") : l.substr(p);
    };
    while (std::getline(st, line)) {
      if (line.rfind("VmRSS:", 0) == 0) rss = val(line);
      else if (line.rfind("RssAnon:", 0) == 0) anon = val(line);
      else if (line.rfind("RssFile:", 0) == 0) file = val(line);
      else if (line.rfind("RssShmem:", 0) == 0) shmem = val(line);
    }
    REXLOG_INFO("[mem] f={} VmRSS=[{}] Anon=[{}] File=[{}] Shmem=[{}] (tables: by_obj={} phys_vb={} phys_ib={} phys_tex={})",
                frame, rss, anon, file, shmem, g_by_obj.size(), g_phys_count[1].size(), g_phys_count[2].size(),
                g_phys_count[3].size());
  }
  g_stats = {};
}

}  // namespace gtav::native
