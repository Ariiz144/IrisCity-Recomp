// gtav/src/native_vk - Phase B: explicit NVN-style dynamic-rendering PassGraph.
//
// Consumes the 100%-verified guest surface handles from SetRenderTarget (0x83807660) and
// SetDepthStencilSurface (0x838079F0), merges compatible subset passes, tracks per-surface
// layout/hazard state for VK_KHR_synchronization2 (VkImageMemoryBarrier2), and emits exact
// dynamic-rendering pass counts & barrier batch counts before flipping presentation to native_vk.

#pragma once

#include <cstdint>

namespace gtav::native_vk {

enum class SurfaceUsage : uint8_t {
  kUndefined = 0,
  kColorWrite = 1,
  kDepthWrite = 2,
  kDepthRead = 3,
  kShaderRead = 4,
  kTransferSrc = 5,
  kTransferDst = 6,
};

struct PassKey {
  uint32_t color[4] = {};
  uint32_t depth = 0;
  uint8_t color_count = 0;
  bool operator==(const PassKey& o) const {
    return depth == o.depth && color_count == o.color_count && color[0] == o.color[0] && color[1] == o.color[1] &&
           color[2] == o.color[2] && color[3] == o.color[3];
  }
};

struct PassGraphFrameStats {
  uint32_t draws = 0;
  uint32_t raw_switches = 0;      // pass switches if every non-identical attachment set splits
  uint32_t merged_passes = 0;     // dynamic-rendering passes after subset/colorless merging
  uint32_t barrier_batches = 0;   // coalesced vkCmdPipelineBarrier2 calls
  uint32_t image_barriers = 0;    // total VkImageMemoryBarrier2 entries inside batches
  uint32_t clears = 0;
  uint32_t resolves = 0;
};

// Called from capture.cpp (shadow analysis mode in Phase B Step 1; drives VkCommandBuffer in Step 2).
void PassGraphBeginFrame(uint64_t frame);
void PassGraphRecordDraw(const uint32_t rt_objs[4], uint32_t ds_obj, uint64_t vs_hash, uint64_t ps_hash,
                         bool depth_test_or_write);
void PassGraphRecordClear(const uint32_t rt_objs[4], uint32_t ds_obj, uint32_t flags);
void PassGraphRecordResolve(uint32_t src_rt, uint32_t dst_tex);
PassGraphFrameStats PassGraphEndFrame(uint64_t frame);

}  // namespace gtav::native_vk
