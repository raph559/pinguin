// The window system part of the guest's libvulkan (vk/guest_wsi.c), as vk/guest_vulkan.c uses it.
#pragma once
#include <vulkan/vulkan.h>

#define HIDDEN __attribute__((visibility("hidden")))

// The device's first queue family is where acquiring an image signals the app's semaphore and fence.
HIDDEN void hostcall_wsi_device_created(VkDevice device, VkPhysicalDevice physical, uint32_t family);
HIDDEN void hostcall_wsi_device_destroyed(VkDevice device);
// Presenting copies with a command buffer of the presenting queue's family.
HIDDEN void hostcall_wsi_queue(VkQueue queue, VkDevice device, uint32_t family);
// The window system entry points vulkan_core.h does not declare (Xlib and XCB surfaces); NULL for any other name.
HIDDEN PFN_vkVoidFunction hostcall_wsi_lookup(const char *name);
