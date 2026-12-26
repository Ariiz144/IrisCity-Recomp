// gtav/src/native_vk - Phase B Vulkan 1.3 device probe (see vk13_device.h).

#include "vk13_device.h"

#include <rex/logging.h>

#include <vulkan/vulkan.h>

#include <cstring>
#include <mutex>
#include <vector>

namespace gtav::native_vk {
namespace {

std::mutex g_probe_mutex;
Vk13Caps g_caps;

bool HasExt(const std::vector<VkExtensionProperties>& exts, const char* name) {
  for (const auto& e : exts)
    if (std::strcmp(e.extensionName, name) == 0) return true;
  return false;
}

}  // namespace

const Vk13Caps& ProbeVk13Caps() {
  std::lock_guard lock(g_probe_mutex);
  if (g_caps.probed) return g_caps;
  g_caps.probed = true;

  VkApplicationInfo app{};
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app.pApplicationName = "gtav-recomp-vk13";
  app.apiVersion = VK_API_VERSION_1_3;

  VkInstanceCreateInfo ici{};
  ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  ici.pApplicationInfo = &app;

  VkInstance instance = VK_NULL_HANDLE;
  if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
    REXLOG_WARN("[nvn-phaseB] vkCreateInstance(1.3) failed");
    return g_caps;
  }

  uint32_t count = 0;
  vkEnumeratePhysicalDevices(instance, &count, nullptr);
  if (count == 0) {
    vkDestroyInstance(instance, nullptr);
    REXLOG_WARN("[nvn-phaseB] no Vulkan physical devices found");
    return g_caps;
  }

  std::vector<VkPhysicalDevice> devs(count);
  vkEnumeratePhysicalDevices(instance, &count, devs.data());

  VkPhysicalDevice chosen = devs[0];
  VkPhysicalDeviceProperties best_props{};
  vkGetPhysicalDeviceProperties(chosen, &best_props);
  for (auto d : devs) {
    VkPhysicalDeviceProperties p{};
    vkGetPhysicalDeviceProperties(d, &p);
    if (std::strstr(p.deviceName, "Intel")) {
      chosen = d;
      best_props = p;
      break;
    }
  }

  uint32_t ext_count = 0;
  vkEnumerateDeviceExtensionProperties(chosen, nullptr, &ext_count, nullptr);
  std::vector<VkExtensionProperties> exts(ext_count);
  vkEnumerateDeviceExtensionProperties(chosen, nullptr, &ext_count, exts.data());

  g_caps.push_descriptor = HasExt(exts, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
  const bool has_eds3 = HasExt(exts, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);

  VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3{};
  eds3.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT;

  VkPhysicalDeviceVulkan13Features f13{};
  f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
  f13.pNext = has_eds3 ? &eds3 : nullptr;

  VkPhysicalDeviceVulkan12Features f12{};
  f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  f12.pNext = &f13;

  VkPhysicalDeviceFeatures2 f2{};
  f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  f2.pNext = &f12;

  vkGetPhysicalDeviceFeatures2(chosen, &f2);

  g_caps.available = true;
  g_caps.api_version = best_props.apiVersion;
  g_caps.device_name = best_props.deviceName;
  g_caps.dynamic_rendering = f13.dynamicRendering == VK_TRUE;
  g_caps.synchronization2 = f13.synchronization2 == VK_TRUE;
  g_caps.maintenance4 = f13.maintenance4 == VK_TRUE;
  g_caps.buffer_device_address = f12.bufferDeviceAddress == VK_TRUE;
  g_caps.descriptor_indexing = f12.descriptorIndexing == VK_TRUE;
  g_caps.extended_dynamic_state = true;  // core in Vulkan 1.3
  g_caps.extended_dynamic_state2 = true; // core in Vulkan 1.3
  if (has_eds3) {
    g_caps.eds3_blend_enable = eds3.extendedDynamicState3ColorBlendEnable == VK_TRUE;
    g_caps.eds3_blend_equation = eds3.extendedDynamicState3ColorBlendEquation == VK_TRUE;
    g_caps.eds3_color_write_mask = eds3.extendedDynamicState3ColorWriteMask == VK_TRUE;
    g_caps.eds3_alpha_to_coverage = eds3.extendedDynamicState3AlphaToCoverageEnable == VK_TRUE;
    g_caps.eds3_depth_clip_enable = eds3.extendedDynamicState3DepthClipEnable == VK_TRUE;
    g_caps.eds3_depth_clamp_enable = eds3.extendedDynamicState3DepthClampEnable == VK_TRUE;
    g_caps.eds3_polygon_mode = eds3.extendedDynamicState3PolygonMode == VK_TRUE;
  }

  vkDestroyInstance(instance, nullptr);

  REXLOG_INFO("[nvn-phaseB] Vulkan 1.3+ device '{}' api={}.{}.{}: dynRender={} sync2={} maint4={} "
              "bda={} descIdx={} pushDesc={} eds3[blend={} eq={} mask={} a2c={} dclip={} dclamp={} poly={}]",
              g_caps.device_name, VK_API_VERSION_MAJOR(g_caps.api_version),
              VK_API_VERSION_MINOR(g_caps.api_version), VK_API_VERSION_PATCH(g_caps.api_version),
              g_caps.dynamic_rendering, g_caps.synchronization2, g_caps.maintenance4,
              g_caps.buffer_device_address, g_caps.descriptor_indexing, g_caps.push_descriptor,
              g_caps.eds3_blend_enable, g_caps.eds3_blend_equation, g_caps.eds3_color_write_mask,
              g_caps.eds3_alpha_to_coverage, g_caps.eds3_depth_clip_enable, g_caps.eds3_depth_clamp_enable,
              g_caps.eds3_polygon_mode);
  return g_caps;
}

}  // namespace gtav::native_vk
