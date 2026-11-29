// The guest's libvulkan.so.1. There is no loader and no driver below it: calls go to the host's Vulkan
// (vk/host_vk.c). vk/generated/vk_stubs.S has every entry point except the ones here.
#include "generated/vk_functions.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define HIDDEN __attribute__((visibility("hidden")))
#define HOST(name) extern HIDDEN __typeof__(name) mdh_##name
HOST(vkCreateInstance);
HOST(vkCreateDevice);
HOST(vkEnumerateInstanceExtensionProperties);
HOST(vkEnumerateDeviceExtensionProperties);

extern HIDDEN uint32_t mdh_vk_has(uint32_t position);
extern HIDDEN void (*const mdh_vk_entries[MD_VK_COUNT])(void);

// Not offered: anything needing a window system, which the layer does not have for Vulkan yet, and anything that
// would have the host call functions in the guest.
static int hidden_extension(const char *name) {
    static const char *const parts[] = {"surface", "swapchain", "display", "incremental_present", "debug_utils",
                                        "debug_report", "debug_marker", "device_memory_report"};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if (strstr(name, parts[i])) return 1;
    return 0;
}

// Answers both the counting and the filling call from the host's list without the hidden extensions.
static VkResult list_extensions(VkPhysicalDevice device, const char *layer, uint32_t *count,
                                VkExtensionProperties *out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    uint32_t total = 0;
    VkResult result = device ? mdh_vkEnumerateDeviceExtensionProperties(device, NULL, &total, NULL)
                             : mdh_vkEnumerateInstanceExtensionProperties(NULL, &total, NULL);
    if (result < 0) return result;
    VkExtensionProperties *all = calloc(total ? total : 1, sizeof(*all));
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = device ? mdh_vkEnumerateDeviceExtensionProperties(device, NULL, &total, all)
                    : mdh_vkEnumerateInstanceExtensionProperties(NULL, &total, all);
    uint32_t kept = 0, written = 0;
    for (uint32_t i = 0; result >= 0 && i < total; i++) {
        if (hidden_extension(all[i].extensionName)) continue;
        if (out && written < *count) out[written++] = all[i];
        kept++;
    }
    free(all);
    if (result < 0) return result;
    *count = out ? written : kept;
    return out && written < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult vkEnumerateInstanceExtensionProperties(const char *layer, uint32_t *count, VkExtensionProperties *out) {
    return list_extensions(VK_NULL_HANDLE, layer, count, out);
}

VkResult vkEnumerateDeviceExtensionProperties(VkPhysicalDevice device, const char *layer, uint32_t *count,
                                              VkExtensionProperties *out) {
    return list_extensions(device, layer, count, out);
}

VkResult vkEnumerateInstanceLayerProperties(uint32_t *count, VkLayerProperties *out) {
    *count = 0;
    return VK_SUCCESS;
}

VkResult vkEnumerateDeviceLayerProperties(VkPhysicalDevice device, uint32_t *count, VkLayerProperties *out) {
    *count = 0;
    return VK_SUCCESS;
}

VkResult vkCreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator,
                          VkInstance *instance) {
    if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
        if (hidden_extension(info->ppEnabledExtensionNames[i])) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return mdh_vkCreateInstance(info, NULL, instance);
}

VkResult vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                        const VkAllocationCallbacks *allocator, VkDevice *device) {
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
        if (hidden_extension(info->ppEnabledExtensionNames[i])) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return mdh_vkCreateDevice(physical, info, NULL, device);
}

// This library's own entry point for a function the host has; NULL otherwise.
static PFN_vkVoidFunction lookup(const char *name) {
    int low = 0, high = MD_VK_COUNT - 1;
    while (low <= high) {
        int middle = (low + high) / 2;
        int order = strcmp(name, md_vk_functions[middle].name);
        if (!order) return mdh_vk_has(middle) ? (PFN_vkVoidFunction)mdh_vk_entries[middle] : NULL;
        if (order < 0) high = middle - 1;
        else low = middle + 1;
    }
    return NULL;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *name) {
    return lookup(name);
}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *name) {
    return lookup(name);
}
