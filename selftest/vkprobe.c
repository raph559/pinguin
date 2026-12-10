// Checks the layer's Vulkan driver without a window: lists the GPUs, then has the first one fill a buffer and reads
// it back. vkCmdPipelineBarrier passes two arguments on the stack, but both are zero here; the barriers that present
// a frame (vk/guest_wsi.c) pass a count and a pointer there.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(call)                                              \
    do {                                                         \
        VkResult r_ = (call);                                    \
        if (r_ != VK_SUCCESS) {                                  \
            printf("vkprobe: %s returned %d\n", #call, (int)r_); \
            return 1;                                            \
        }                                                        \
    } while (0)

#define BYTES 65536
#define PATTERN 0x50494e47u

// zink is offered neither robustBufferAccess2, geometry shaders nor host image copies (vk/guest_vulkan.c): another
// instance, made as zink makes its own.
static int check_zink(void) {
    VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pEngineName = "mesa zink",
                                     .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    VkInstance instance;
    CHECK(vkCreateInstance(&info, NULL, &instance));
    VkPhysicalDevice physical;
    uint32_t one = 1;
    if (vkEnumeratePhysicalDevices(instance, &one, &physical) < 0 || !one) return puts("vkprobe: no GPU"), 1;
    VkPhysicalDeviceHostImageCopyFeatures copies = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES, .hostImageCopy = VK_TRUE};
    VkPhysicalDeviceRobustness2FeaturesEXT robustness = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, .pNext = &copies,
        .robustBufferAccess2 = VK_TRUE};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                          .pNext = &robustness};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    static VkExtensionProperties extensions[512];
    uint32_t count = 512, listed = 0;
    CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, extensions));
    for (uint32_t i = 0; i < count; i++) listed |= !strcmp(extensions[i].extensionName, "VK_EXT_host_image_copy");
    vkDestroyInstance(instance, NULL);
    printf("vkprobe: zink is offered robustBufferAccess2: %u, geometry shaders: %u, host image copies: %u/%u\n",
           robustness.robustBufferAccess2, features.features.geometryShader, copies.hostImageCopy, listed);
    const char *driver = getenv("PINGUIN_VK_DRIVER");
    if (driver && !strcmp(driver, "kosmickrisp"))
        return robustness.robustBufferAccess2 != VK_FALSE || copies.hostImageCopy != VK_FALSE || listed;
    return robustness.robustBufferAccess2 != VK_FALSE || features.features.geometryShader != VK_FALSE ||
           copies.hostImageCopy != VK_FALSE || listed;
}

static int run_on(VkPhysicalDevice physical) {
    uint32_t families = 16, family = UINT32_MAX;
    VkQueueFamilyProperties properties[16];
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, properties);
    for (uint32_t i = 0; i < families && family == UINT32_MAX; i++)
        if (properties[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) family = i;
    if (family == UINT32_MAX) return puts("vkprobe: no queue"), 1;

    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                          .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                                      .pQueueCreateInfos = &queue_info};
    VkDevice device;
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    // No extension is enabled, so their functions are not there for this device.
    if (!vkGetDeviceProcAddr(device, "vkQueueSubmit") || vkGetDeviceProcAddr(device, "vkCmdSetLineStippleEXT"))
        return puts("vkprobe: vkGetDeviceProcAddr is wrong"), 1;
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES,
                                      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buffer;
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device, buffer, &needs);
    VkPhysicalDeviceMemoryProperties memories;
    vkGetPhysicalDeviceMemoryProperties(physical, &memories);
    uint32_t type = UINT32_MAX;
    VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memories.memoryTypeCount && type == UINT32_MAX; i++)
        if ((needs.memoryTypeBits & (1u << i)) && (memories.memoryTypes[i].propertyFlags & wanted) == wanted) type = i;
    if (type == UINT32_MAX) return puts("vkprobe: no host visible memory"), 1;
    VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size,
                                     .memoryTypeIndex = type};
    VkDeviceMemory memory;
    CHECK(vkAllocateMemory(device, &allocate, NULL, &memory));
    CHECK(vkBindBufferMemory(device, buffer, memory, 0));
    uint32_t *words;
    CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void **)&words));
    memset(words, 0, BYTES);

    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                .commandBufferCount = 1};
    VkCommandBuffer commands;
    CHECK(vkAllocateCommandBuffers(device, &command_info, &commands));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(commands, &begin));
    vkCmdFillBuffer(commands, buffer, 0, VK_WHOLE_SIZE, PATTERN);
    VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                     .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .buffer = buffer, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &barrier,
                         0, NULL);
    CHECK(vkEndCommandBuffer(commands));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                           .pCommandBuffers = &commands};
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));
    uint32_t right = 0;
    for (uint32_t i = 0; i < BYTES / 4; i++) right += words[i] == PATTERN;
    printf("vkprobe: the GPU filled %u of %u words\n", right, BYTES / 4);

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    vkDestroyDevice(device, NULL);
    return right != BYTES / 4;
}

// --device: the first GPU on one line, for an app's diagnostics: "vkprobe device" then key=value fields, tab-separated,
// leaving out a value the driver gives empty.
static void field(const char *key, const char *value) {
    if (value && *value) printf("\t%s=%s", key, value);
}

static int device_info(void) {
    VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    VkInstance instance;
    CHECK(vkCreateInstance(&info, NULL, &instance));
    VkPhysicalDevice device;
    uint32_t one = 1;
    VkResult r = vkEnumeratePhysicalDevices(instance, &one, &device);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !one) {
        printf("vkprobe: no GPU (%d)\n", (int)r);
        return 1;
    }
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    vkGetPhysicalDeviceProperties2(device, &properties);
    const VkPhysicalDeviceProperties *p = &properties.properties;
    char driver_version[32], api_version[32];
    // Mesa's drivers, KosmicKrisp among them, give their version as Vulkan versions are made.
    snprintf(driver_version, sizeof(driver_version), "%u.%u.%u", VK_API_VERSION_MAJOR(p->driverVersion),
             VK_API_VERSION_MINOR(p->driverVersion), VK_API_VERSION_PATCH(p->driverVersion));
    snprintf(api_version, sizeof(api_version), "%u.%u.%u", VK_API_VERSION_MAJOR(p->apiVersion),
             VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion));
    printf("vkprobe device");
    field("deviceName", p->deviceName);
    field("driverName", driver.driverName);
    field("driverInfo", driver.driverInfo);
    field("driverVersion", driver_version);
    field("apiVersion", api_version);
    printf("\n");
    vkDestroyInstance(instance, NULL);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "--device")) return device_info();
    uint32_t count = 0;
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &count, NULL));
    VkExtensionProperties *extensions = calloc(count + 1, sizeof(*extensions));
    CHECK(vkEnumerateInstanceExtensionProperties(NULL, &count, extensions));
    printf("vkprobe: %u instance extensions\n", count);

    VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                          .pApplicationInfo = &application};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    // By name, as most programs get their functions. A debug report callback registers without asking for the
    // extension, as Steam's vulkaninfo does: a Linux loader always provides the function.
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)vkGetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices");
    PFN_vkCreateDebugReportCallbackEXT report =
        (PFN_vkCreateDebugReportCallbackEXT)vkGetInstanceProcAddr(instance, "vkCreateDebugReportCallbackEXT");
    if (!enumerate || !report || vkGetInstanceProcAddr(instance, "vkNoSuchFunction"))
        return puts("vkprobe: vkGetInstanceProcAddr is wrong"), 1;
    VkDebugReportCallbackCreateInfoEXT callback_info = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT, .flags = VK_DEBUG_REPORT_ERROR_BIT_EXT};
    VkDebugReportCallbackEXT callback = VK_NULL_HANDLE;
    CHECK(report(instance, &callback_info, NULL, &callback));

    VkPhysicalDevice devices[8];
    uint32_t found = 8;
    CHECK(enumerate(instance, &found, devices));
    printf("vkprobe: %u GPU(s)\n", found);
    for (uint32_t i = 0; i < found; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        uint32_t device_extensions = 0;
        CHECK(vkEnumerateDeviceExtensionProperties(devices[i], NULL, &device_extensions, NULL));
        printf("vkprobe: GPU %u: %s, Vulkan %u.%u.%u, %u device extensions, largest 2D image %u\n", i, p.deviceName,
               VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
               VK_API_VERSION_PATCH(p.apiVersion), device_extensions, p.limits.maxImageDimension2D);
        // What OpenGL games are told through zink: compressed textures (without BC, Mesa keeps each S3TC texture's
        // data in memory as well and gives the GPU the unpacked texels) and the memory a device-local heap offers.
        VkPhysicalDeviceFeatures f;
        vkGetPhysicalDeviceFeatures(devices[i], &f);
        VkPhysicalDeviceMemoryProperties m;
        vkGetPhysicalDeviceMemoryProperties(devices[i], &m);
        unsigned long long local = 0;
        for (uint32_t h = 0; h < m.memoryHeapCount; h++)
            if ((m.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && m.memoryHeaps[h].size > local)
                local = m.memoryHeaps[h].size;
        printf("vkprobe: GPU %u: BC textures %u, ETC2 %u, ASTC %u; device-local heap %llu MiB\n", i,
               f.textureCompressionBC, f.textureCompressionETC2, f.textureCompressionASTC_LDR, local >> 20);
    }
    int failed = !found || run_on(devices[0]);
    vkDestroyInstance(instance, NULL);
    failed |= check_zink();
    puts(failed ? "vkprobe: failed" : "vkprobe: passed");
    return failed;
}
