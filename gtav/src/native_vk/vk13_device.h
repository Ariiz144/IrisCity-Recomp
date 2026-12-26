// gtav/src/native_vk - Phase B: direct Vulkan 1.3 device capability probe & scaffold.
//
// Decoupled from Plume (which initializes Vulkan 1.2 + legacy VkRenderPass/VkFramebuffer).
// Probes exact Iris Xe / ANV Vulkan 1.3+ features (dynamicRendering, synchronization2,
// extendedDynamicState 1/2/3, pushDescriptor, bufferDeviceAddress, descriptorIndexing).

#pragma once

#include <cstdint>
#include <string>

namespace gtav::native_vk {

struct Vk13Caps {
  bool probed = false;
  bool available = false;
  uint32_t api_version = 0;
  std::string device_name;

  bool dynamic_rendering = false;
  bool synchronization2 = false;
  bool maintenance4 = false;
  bool buffer_device_address = false;
  bool descriptor_indexing = false;
  bool push_descriptor = false;
  bool extended_dynamic_state = false;
  bool extended_dynamic_state2 = false;
  bool eds3_blend_enable = false;
  bool eds3_blend_equation = false;
  bool eds3_color_write_mask = false;
  bool eds3_alpha_to_coverage = false;
  bool eds3_depth_clip_enable = false;
  bool eds3_depth_clamp_enable = false;
  bool eds3_polygon_mode = false;
};

// Probes the preferred Vulkan 1.3+ physical device once and logs its capabilities.
const Vk13Caps& ProbeVk13Caps();

}  // namespace gtav::native_vk
