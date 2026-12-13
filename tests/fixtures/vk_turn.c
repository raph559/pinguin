// A fork parent does GPU work before it answers its child, as a game's launcher does: from the forking thread
// ("main"), from a thread it starts in the reply turn ("thread"), or through a submit thread that predates the fork
// ("worker", as a GL driver's own threads). The device and a first frame come before the fork. The child keeps its own
// copy of the pages the host calls read and write during the parent's turn.
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK(call) do { \
    VkResult status_ = (call); \
    if (status_ != VK_SUCCESS) { fprintf(stderr, "vk-turn: %s returned %d\n", #call, status_); exit(10); } \
} while (0)

#define WORDS 1024

static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static VkCommandPool pool;
static VkBuffer buffer;
static uint32_t *mapped;
// Pages both images hold: the child writes its bytes here, the parent's host calls read and write its own in the turn.
static unsigned char shared[4 * 16384] __attribute__((aligned(16384)));

// One frame: fill the buffer, put the first 64 bytes of the shared pages in front, wait for it and check it.
static int frame(uint32_t value) {
    VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &allocate, &command));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(command, &begin));
    vkCmdFillBuffer(command, buffer, 0, WORDS * 4, value);
    VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0,
                         NULL, 0, NULL);
    vkCmdUpdateBuffer(command, buffer, 0, 64, shared);  // the host reads these bytes now, from the current image
    CHECK(vkEndCommandBuffer(command));
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command};
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 30000000000ull));
    vkDestroyFence(device, fence, NULL);
    vkFreeCommandBuffers(device, pool, 1, &command);
    for (int i = 0; i < 16; i++)
        if (mapped[i] != 0x10101010u) return 1;
    for (int i = 16; i < WORDS; i++)
        if (mapped[i] != value) return 2;
    return 0;
}

// What the parent does before it answers: three frames, then a host call that writes into the shared pages.
static int reply_work(void) {
    for (uint32_t f = 1; f <= 3; f++)
        if (frame(0x5000 + f)) return 1;
    vkGetPhysicalDeviceProperties(physical, (VkPhysicalDeviceProperties *)(void *)(shared + 4096));
    return 0;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int job, result = -1, answer_fd = -1;

static void *submitter(void *argument) {
    (void)argument;
    pthread_mutex_lock(&lock);
    for (;;) {
        while (!job) pthread_cond_wait(&cond, &lock);
        if (job < 0) break;
        job = 0;
        pthread_mutex_unlock(&lock);
        int r = reply_work();
        pthread_mutex_lock(&lock);
        result = r;
        pthread_cond_broadcast(&cond);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

static int on_submitter(void) {
    pthread_mutex_lock(&lock);
    result = -1;
    job = 1;
    pthread_cond_broadcast(&cond);
    while (result < 0) pthread_cond_wait(&cond, &lock);
    int r = result;
    pthread_mutex_unlock(&lock);
    return r;
}

static void *answerer(void *argument) {
    (void)argument;
    intptr_t r = reply_work();
    if (!r && write(answer_fd, "y", 1) != 1) r = 3;
    return (void *)r;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "main";
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t count = 1;
    VkResult listed = vkEnumeratePhysicalDevices(instance, &count, &physical);
    if (!count || (listed != VK_SUCCESS && listed != VK_INCOMPLETE)) return 10;
    VkQueueFamilyProperties families[32];
    uint32_t family_count = 32, family = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
    while (family < family_count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
    if (family == family_count) return 10;
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info};
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    vkGetDeviceQueue(device, family, 0, &queue);
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = WORDS * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    CHECK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device, buffer, &needs);
    VkPhysicalDeviceMemoryProperties memory_props;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_props);
    const VkMemoryPropertyFlags visible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < memory_props.memoryTypeCount && (!(needs.memoryTypeBits & (1u << type)) ||
                                                   (memory_props.memoryTypes[type].propertyFlags & visible) != visible))
        type++;
    if (type == memory_props.memoryTypeCount) return 10;
    VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size,
        .memoryTypeIndex = type};
    VkDeviceMemory memory;
    CHECK(vkAllocateMemory(device, &allocate, NULL, &memory));
    CHECK(vkBindBufferMemory(device, buffer, memory, 0));
    CHECK(vkMapMemory(device, memory, 0, WORDS * 4, 0, (void **)&mapped));
    memset(shared, 0x10, sizeof(shared));
    pthread_t thread;
    if (pthread_create(&thread, NULL, submitter, NULL)) return 10;
    if (frame(0x4000) || on_submitter()) {
        fprintf(stderr, "vk-turn: the frames before the fork were wrong\n");
        return 11;
    }
    memset(shared + 4096, 0x10, sizeof(VkPhysicalDeviceProperties));

    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel)) return 10;
    pid_t child = fork();
    if (child < 0) return 10;
    if (!child) {
        close(channel[0]);
        memset(shared, 0x11, sizeof(shared));
        char byte;
        if (read(channel[1], &byte, 1) != 1 || byte != 'y') _exit(2);
        for (size_t i = 0; i < sizeof(shared); i++)
            if (shared[i] != 0x11) _exit(3);
        _exit(0);
    }
    close(channel[1]);
    int r;
    if (!strcmp(mode, "thread")) {
        answer_fd = channel[0];
        pthread_t started;
        void *value = NULL;
        if (pthread_create(&started, NULL, answerer, NULL) || pthread_join(started, &value)) return 10;
        r = (int)(intptr_t)value;
    } else {
        r = !strcmp(mode, "worker") ? on_submitter() : reply_work();
        if (!r && write(channel[0], "y", 1) != 1) r = 3;
    }
    if (r) {
        fprintf(stderr, "vk-turn %s: the work before the answer failed (%d)\n", mode, r);
        return 12;
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "vk-turn %s: the child ended with status 0x%x\n", mode, status);
        return 13;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    // The host's write in the turn is the parent's (fields: the struct has padding before its limits).
    const VkPhysicalDeviceProperties *kept = (const VkPhysicalDeviceProperties *)(const void *)(shared + 4096);
    if (memcmp(&props, kept, offsetof(VkPhysicalDeviceProperties, pipelineCacheUUID) + VK_UUID_SIZE) ||
        props.limits.maxImageDimension2D != kept->limits.maxImageDimension2D ||
        props.limits.maxMemoryAllocationCount != kept->limits.maxMemoryAllocationCount)
        return 14;
    for (int i = 0; i < 4096; i++)
        if (shared[i] != 0x10) return 15;
    if (frame(0x6000)) return 16;
    pthread_mutex_lock(&lock);
    job = -1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    printf("vk-turn %s: ok\n", mode);
    return 0;
}
