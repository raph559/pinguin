#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK(call) do { \
    VkResult status = (call); \
    if (status != VK_SUCCESS) { fprintf(stderr, "%s returned %d\n", #call, status); return 1; } \
} while (0)

// glslangValidator -V -g0 on a compute shader with local_size_x = 1 and an empty main.
static const uint32_t compute_shader[] = {
    0x07230203, 0x00010000, 0x0008000b, 0x0000000a, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x00060010, 0x00000004, 0x00000011,
    0x00000001, 0x00000001, 0x00000001, 0x00040047, 0x00000009, 0x0000000b, 0x00000019, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000,
    0x00040017, 0x00000007, 0x00000006, 0x00000003, 0x0004002b, 0x00000006, 0x00000008, 0x00000001,
    0x0006002c, 0x00000007, 0x00000009, 0x00000008, 0x00000008, 0x00000008, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x000100fd, 0x00010038,
};

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "orphan";
    int timeline_wait = !strcmp(mode, "waiting");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t physical_count = 1;
    VkPhysicalDevice physical;
    VkResult result = vkEnumeratePhysicalDevices(instance, &physical_count, &physical);
    if (!physical_count || (result != VK_SUCCESS && result != VK_INCOMPLETE)) return 1;
    VkQueueFamilyProperties queues[32];
    uint32_t queue_count = sizeof(queues) / sizeof(*queues), family = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, queues);
    while (family < queue_count && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
    if (family == queue_count) return 1;

    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE};
    const char *extensions[] = {VK_KHR_DESCRIPTOR_UPDATE_TEMPLATE_EXTENSION_NAME};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = timeline_wait ? &timeline : NULL, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions};
    VkDevice device;
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    if (!strcmp(mode, "oom")) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VkBuffer staging;
        CHECK(vkCreateBuffer(device, &bi, NULL, &staging));
        VkBufferMemoryRequirementsInfo2 query = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
            .buffer = staging};
        VkMemoryRequirements2 buffer_req = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetBufferMemoryRequirements2(device, &query, &buffer_req);
        if (!buffer_req.memoryRequirements.memoryTypeBits) return 1;
        VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .memoryTypeIndex = __builtin_ctz(buffer_req.memoryRequirements.memoryTypeBits), .allocationSize = 1u << 20};
        VkDeviceMemory backing;
        CHECK(vkAllocateMemory(device, &allocation, NULL, &backing));
        CHECK(vkBindBufferMemory(device, staging, backing, 0));
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {64, 64, 1}, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
        for (int i = 0; i < 3; i++) {
            VkImage image;
            CHECK(vkCreateImage(device, &ci, NULL, &image));
            VkMemoryRequirements req;
            vkGetImageMemoryRequirements(device, image, &req);
            if (!req.memoryTypeBits) return 1;
            uint32_t type = __builtin_ctz(req.memoryTypeBits);
            VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .memoryTypeIndex = type,
                .allocationSize = (i == 2 ? 64u : 16u) << 20};
            VkDeviceMemory mem;
            VkResult status = vkAllocateMemory(device, &ai, NULL, &mem);
            if (status != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
                fprintf(stderr, "vk-orphan: expected device OOM, got %d\n", status);
                return 1;
            }
            puts("vk-orphan: VK_ERROR_OUT_OF_DEVICE_MEMORY");
            fflush(stdout);
            // SDL_GPU's bind failure path destroys the image, then generic texture cleanup repeats it.
            vkDestroyImage(device, image, NULL);
            vkDestroyImage(device, image, NULL);
            vkDestroyImage(device, VK_NULL_HANDLE, NULL);
            if (!i) {
                vkDestroyBuffer(device, staging, NULL);
                vkFreeMemory(device, backing, NULL);
            }
        }
        // Continue through normal allocation, submit and readback on this same device.
    }

    VkDescriptorSetLayoutBinding binding = {.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding};
    VkDescriptorSetLayout layout;
    CHECK(vkCreateDescriptorSetLayout(device, &layout_info, NULL, &layout));
    VkDescriptorUpdateTemplateEntry update = {.descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .stride = sizeof(VkDescriptorBufferInfo)};
    VkDescriptorUpdateTemplateCreateInfo update_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
        .descriptorUpdateEntryCount = 1, .pDescriptorUpdateEntries = &update, .descriptorSetLayout = layout};
    VkDescriptorUpdateTemplate update_template;
    CHECK(vkCreateDescriptorUpdateTemplate(device, &update_info, NULL, &update_template));
    // Both names refer to the same lifetime; the reaper must not destroy this handle again.
    vkDestroyDescriptorUpdateTemplateKHR(device, update_template, NULL);
    vkDestroyDescriptorSetLayout(device, layout, NULL);

    VkShaderModuleCreateInfo shader_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(compute_shader), .pCode = compute_shader};
    VkShaderModule shader;
    CHECK(vkCreateShaderModule(device, &shader_info, NULL, &shader));
    VkPipelineLayoutCreateInfo pipeline_layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pipeline_layout;
    CHECK(vkCreatePipelineLayout(device, &pipeline_layout_info, NULL, &pipeline_layout));
    VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .layout = pipeline_layout, .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"}};
    VkComputePipelineCreateInfo pipelines_info[] = {pipeline, pipeline};
    VkPipeline pipelines[2];
    CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 2, pipelines_info, NULL, pipelines));
    vkDestroyShaderModule(device, shader, NULL);
    // The device still owns the second pipeline on exit. The first is no longer live.
    vkDestroyPipeline(device, pipelines[0], NULL);

    const VkDeviceSize bytes = 24 * 1024 * 1024;
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT};
    VkBuffer buffer;
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device, buffer, &needs);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < props.memoryTypeCount && (!(needs.memoryTypeBits & (1u << type)) ||
                                            (props.memoryTypes[type].propertyFlags & visible) != visible)) type++;
    if (type == props.memoryTypeCount) return 1;
    VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = needs.size, .memoryTypeIndex = type};
    VkDeviceMemory memory;
    CHECK(vkAllocateMemory(device, &allocate, NULL, &memory));
    CHECK(vkBindBufferMemory(device, buffer, memory, 0));
    uint32_t *pixels;
    CHECK(vkMapMemory(device, memory, 0, bytes, 0, (void **)&pixels));
    memset(pixels, 0xaa, bytes);

    VkBufferViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buffer,
        .format = VK_FORMAT_R32_UINT, .range = sizeof(*pixels)};
    VkBufferView view;
    CHECK(vkCreateBufferView(device, &view_info, NULL, &view));
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo command_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &command_info, &command));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(command, &begin));
    vkCmdFillBuffer(command, buffer, 0, bytes, 0x12345678);
    CHECK(vkEndCommandBuffer(command));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
    if (timeline_wait) {
        VkSemaphoreTypeCreateInfo semaphore_type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &semaphore_type};
        VkSemaphore semaphore;
        CHECK(vkCreateSemaphore(device, &semaphore_info, NULL, &semaphore));
        uint64_t value = 1;
        VkTimelineSemaphoreSubmitInfo timeline_submit = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value};
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        submit.pNext = &timeline_submit;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &semaphore;
        submit.pWaitDstStageMask = &stage;
        CHECK(vkQueueSubmit(queue, 1, &submit, fence));
        puts("vk-orphan: queued work with an unsignalled timeline semaphore");
    } else {
        int active = !strcmp(mode, "active");
        if (active) {
            if (argc != 4) return 1;
            FILE *ready = fopen(argv[2], "w");
            if (!ready || fclose(ready)) return 1;
            puts("vk-orphan: active before peer exit");
            fflush(stdout);
            struct stat state;
            for (int tries = 0; stat(argv[3], &state); tries++) {
                if (tries == 3000) return 1;
                usleep(50 * 1000);
            }
        }
        CHECK(vkQueueSubmit(queue, 1, &submit, fence));
        if (strcmp(mode, "pending")) {
            CHECK(vkQueueWaitIdle(queue));
            if (pixels[0] != 0x12345678 || pixels[bytes / sizeof(*pixels) - 1] != 0x12345678) return 1;
        }
        if (active || !strcmp(mode, "clean")) {
            vkDestroyCommandPool(device, pool, NULL);
            vkDestroyPipeline(device, pipelines[1], NULL);
            vkDestroyPipelineLayout(device, pipeline_layout, NULL);
            vkDestroyFence(device, fence, NULL);
            vkDestroyBufferView(device, view, NULL);
            vkDestroyBuffer(device, buffer, NULL);
            vkUnmapMemory(device, memory);
            vkFreeMemory(device, memory, NULL);
            vkDestroyDevice(device, NULL);
            vkDestroyInstance(instance, NULL);
        }
        printf("vk-orphan: %s finished\n", mode);
    }
    fflush(stdout);
    _exit(0);
}
