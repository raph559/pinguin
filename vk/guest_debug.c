// VK_EXT_debug_report and VK_EXT_debug_utils. A Linux Vulkan loader always provides these, and programs count on it:
// Steam's vulkaninfo registers a debug report callback without checking that the function is there. The host must not
// call guest functions, so callbacks are accepted and never called, and names and labels are dropped.
#include <stdint.h>
#include <vulkan/vulkan.h>

// Callbacks are only told apart from VK_NULL_HANDLE.
static uint64_t next_handle = 1;

VkResult vkCreateDebugReportCallbackEXT(VkInstance instance, const VkDebugReportCallbackCreateInfoEXT *info,
                                        const VkAllocationCallbacks *allocator, VkDebugReportCallbackEXT *callback) {
    *callback = (VkDebugReportCallbackEXT)(uintptr_t)__atomic_fetch_add(&next_handle, 1, __ATOMIC_RELAXED);
    return VK_SUCCESS;
}

void vkDestroyDebugReportCallbackEXT(VkInstance instance, VkDebugReportCallbackEXT callback,
                                     const VkAllocationCallbacks *allocator) {}

void vkDebugReportMessageEXT(VkInstance instance, VkDebugReportFlagsEXT flags, VkDebugReportObjectTypeEXT type,
                             uint64_t object, size_t location, int32_t code, const char *prefix, const char *message) {}

VkResult vkCreateDebugUtilsMessengerEXT(VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT *info,
                                        const VkAllocationCallbacks *allocator, VkDebugUtilsMessengerEXT *messenger) {
    *messenger = (VkDebugUtilsMessengerEXT)(uintptr_t)__atomic_fetch_add(&next_handle, 1, __ATOMIC_RELAXED);
    return VK_SUCCESS;
}

void vkDestroyDebugUtilsMessengerEXT(VkInstance instance, VkDebugUtilsMessengerEXT messenger,
                                     const VkAllocationCallbacks *allocator) {}

void vkSubmitDebugUtilsMessageEXT(VkInstance instance, VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                  VkDebugUtilsMessageTypeFlagsEXT types,
                                  const VkDebugUtilsMessengerCallbackDataEXT *data) {}

VkResult vkSetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT *info) { return VK_SUCCESS; }

VkResult vkSetDebugUtilsObjectTagEXT(VkDevice device, const VkDebugUtilsObjectTagInfoEXT *info) { return VK_SUCCESS; }

void vkQueueBeginDebugUtilsLabelEXT(VkQueue queue, const VkDebugUtilsLabelEXT *label) {}

void vkQueueEndDebugUtilsLabelEXT(VkQueue queue) {}

void vkQueueInsertDebugUtilsLabelEXT(VkQueue queue, const VkDebugUtilsLabelEXT *label) {}

void vkCmdBeginDebugUtilsLabelEXT(VkCommandBuffer commands, const VkDebugUtilsLabelEXT *label) {}

void vkCmdEndDebugUtilsLabelEXT(VkCommandBuffer commands) {}

void vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer commands, const VkDebugUtilsLabelEXT *label) {}
