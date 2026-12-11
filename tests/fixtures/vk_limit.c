// Simulate temporary memory pressure on the first three large requests, even on hosts with
// virtual memory overcommit. A subsequent submission must use real lavapipe resources.
#include <stdatomic.h>
#include <vulkan/vulkan.h>

VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                                const VkAllocationCallbacks *allocator, VkDeviceMemory *out) {
    static atomic_uint attempts;
    if (info->allocationSize >= (16u << 20) && atomic_fetch_add(&attempts, 1) < 3)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    PFN_vkAllocateMemory allocate = (PFN_vkAllocateMemory)vkGetDeviceProcAddr(device, "vkAllocateMemory");
    return allocate(device, info, allocator, out);
}
