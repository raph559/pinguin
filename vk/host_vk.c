// Host side of the Vulkan forwarding: the hostcall table for vk/generated/vk_functions.h. Guest pointers are host
// pointers, so structures, handles and mapped memory pass through unchanged.
#include "host_vk.h"
#include "generated/vk_functions.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

#define TABLE_SIZE (PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + PINGUIN_VK_COUNT)

static pinguin_native_hostcall table[TABLE_SIZE];
// Calls that record commands or update descriptors: short, never blocking, never calling back into the guest. Guest
// code makes them without leaving translated code (pinguin_native_set_fast_hostcalls): zink records thousands a frame.
static uint8_t fast[TABLE_SIZE];

const uint8_t *pinguin_vk_fast_hostcalls(void) { return fast; }
static void *(*instance_proc)(void *instance, const char *name);
static int (*create_instance)(const void *info, const void *allocator, void **instance);
static int (*create_device)(void *physical, const void *info, const void *allocator, void **device);
static int (*enum_device_exts)(void *physical, const char *layer, uint32_t *count, void *props);
static void (*export_metal_objects)(void *device, void *info);
static int (*get_memory_metal_handle)(void *device, const void *info, void **handle);
static void *export_device;
static pinguin_vk_heap_texture_fn metal_heap_texture;
static pinguin_vk_release_texture_fn metal_release_texture;

void pinguin_vk_set_metal_heap_bridge(pinguin_vk_heap_texture_fn make_texture, pinguin_vk_release_texture_fn release_texture) {
    metal_heap_texture = make_texture;
    metal_release_texture = release_texture;
}

static uint32_t host_has(uint32_t position) {
    return position < PINGUIN_VK_COUNT && table[PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + position].fn != NULL;
}

static void *(*device_proc)(void *device, const char *name);

typedef void (*destroy_child)(void *device, void *child, const void *allocator);
typedef void (*destroy_root)(void *object, const void *allocator);
typedef int (*wait_device)(void *device);

enum object_phase { POOLS, USERS, LAYOUTS, VIEWS, CONVERSIONS, STORAGE, LAST, PHASES };

// Device handles with an explicit destructor. Pooled command buffers and descriptor sets are owned by their pools.
static const struct object_lifetime {
    const char *destroy, *alias;
    enum object_phase phase;
    struct creation_call {
        const char *name;
        // Arguments carrying the output array and its length. Negative count means a single handle on success.
        int8_t output, count;
    } create[5];
} lifetimes[] = {
#define CREATE(name) {"vkCreate" #name, 3, -1}
#define OBJECT(name, phase) {"vkDestroy" #name, NULL, phase, {CREATE(name)}}
#define PROMOTED(name, suffix, phase) \
    {"vkDestroy" #name, "vkDestroy" #name #suffix, phase, {CREATE(name), CREATE(name ## suffix)}}
    OBJECT(CommandPool, POOLS), OBJECT(DescriptorPool, POOLS),
    OBJECT(DataGraphPipelineSessionARM, POOLS), OBJECT(Framebuffer, USERS), PROMOTED(DescriptorUpdateTemplate, KHR, USERS),
    {"vkDestroyPipeline", NULL, USERS, {
        {"vkCreateGraphicsPipelines", 5, 2}, {"vkCreateComputePipelines", 5, 2}, {"vkCreateRayTracingPipelinesNV", 5, 2},
        {"vkCreateRayTracingPipelinesKHR", 6, 3}, {"vkCreateDataGraphPipelinesARM", 6, 3},
    }},
    {"vkDestroyShaderEXT", NULL, USERS, {{"vkCreateShadersEXT", 4, 1}}},
    OBJECT(PipelineLayout, LAYOUTS), OBJECT(DescriptorSetLayout, LAYOUTS),
    OBJECT(ImageView, VIEWS), OBJECT(BufferView, VIEWS), OBJECT(Sampler, VIEWS), OBJECT(TensorViewARM, VIEWS),
    OBJECT(AccelerationStructureKHR, VIEWS), OBJECT(AccelerationStructureNV, VIEWS), OBJECT(MicromapEXT, VIEWS),
    OBJECT(CuFunctionNVX, VIEWS), OBJECT(VideoSessionParametersKHR, VIEWS),
    PROMOTED(SamplerYcbcrConversion, KHR, CONVERSIONS),
    OBJECT(Buffer, STORAGE), OBJECT(Image, STORAGE), OBJECT(TensorARM, STORAGE),
    OBJECT(CuModuleNVX, STORAGE), OBJECT(VideoSessionKHR, STORAGE),
    {"vkFreeMemory", NULL, LAST, {{"vkAllocateMemory", 3, -1}}},
    OBJECT(Fence, STORAGE), OBJECT(Semaphore, STORAGE), OBJECT(Event, STORAGE), OBJECT(QueryPool, STORAGE),
    OBJECT(PipelineCache, STORAGE), OBJECT(ShaderModule, STORAGE),
    {"vkDestroyRenderPass", NULL, STORAGE, {CREATE(RenderPass), CREATE(RenderPass2), CREATE(RenderPass2KHR)}},
    PROMOTED(PrivateDataSlot, EXT, STORAGE),
    OBJECT(ValidationCacheEXT, STORAGE), OBJECT(IndirectCommandsLayoutNV, STORAGE),
    OBJECT(IndirectCommandsLayoutEXT, STORAGE), OBJECT(IndirectExecutionSetEXT, STORAGE), OBJECT(OpticalFlowSessionNV, STORAGE),
    {"vkDestroyDeferredOperationKHR", NULL, STORAGE, {{"vkCreateDeferredOperationKHR", 2, -1}}},
#undef PROMOTED
#undef OBJECT
#undef CREATE
};

enum life_action {
    IGNORE, CREATE_INSTANCE, DESTROY_INSTANCE, CREATE_DEVICE, DESTROY_DEVICE, CREATE_CHILD, DESTROY_CHILD,
    GET_QUEUE, GET_QUEUE2, SUBMIT, QUEUE_IDLE, DEVICE_IDLE, UNTRACKED_DEVICE, UNTRACKED_OWNER,
    REQUIREMENTS, REQUIREMENTS2,
};

static struct life_call {
    enum life_action action;
    unsigned type;
    const struct creation_call *create;
} life_calls[TABLE_SIZE];
static uint8_t life_tracked[TABLE_SIZE];
static bool life_valid = true;
enum { LIFE_TYPES = sizeof(lifetimes) / sizeof(*lifetimes) };

struct owned_child {
    struct owned_child *next;
    void *handle;
    destroy_child destroy;
    unsigned type;
    union { uint32_t format, buffer_usage; };
    uint64_t bytes;
};

struct owned_queue {
    struct owned_queue *next;
    void *handle;
    bool pending;
};

enum { CHILD_BUCKETS = 4096 };
struct owned_device {
    struct owned_device *next;
    void *handle;
    destroy_root destroy;
    wait_device idle;
    bool incomplete, unknown_queue_pending;
    unsigned stale_logged, oom_logged;
#ifdef __linux__
    uint64_t test_live_bytes;
#endif
    struct owned_queue *queues;
    destroy_child destroyers[LIFE_TYPES];
    struct owned_child *objects[CHILD_BUCKETS];
};

struct owned_instance {
    struct owned_instance *next;
    void *handle;
    destroy_root destroy;
};

struct vk_owner {
    struct vk_owner *next;
    const void *key;
    int pid;
    bool incomplete;
    uint64_t ended_ns;
    uint64_t submission_epoch;
    unsigned submitting;
    unsigned live_objects, live_devices, live_instances;
    struct owned_device *devices;
    struct owned_instance *instances;
};

static pthread_mutex_t lifetime = PTHREAD_MUTEX_INITIALIZER;
static struct vk_owner *owners;
static _Thread_local struct { uint64_t epoch; bool valid; } idle_start;

static struct vk_owner **owner_link(const void *key) {
    struct vk_owner **link = &owners;
    while (*link && (*link)->key != key) link = &(*link)->next;
    return link;
}

static struct owned_device **device_link(struct vk_owner *owner, void *handle) {
    struct owned_device **link = &owner->devices;
    while (*link && (*link)->handle != handle) link = &(*link)->next;
    return link;
}

static struct owned_instance **instance_link(struct vk_owner *owner, void *handle) {
    struct owned_instance **link = &owner->instances;
    while (*link && (*link)->handle != handle) link = &(*link)->next;
    return link;
}

static struct owned_child **child_link(struct owned_device *device, unsigned type, void *handle) {
    uintptr_t id = (uintptr_t)handle;
    struct owned_child **link = &device->objects[((id >> 4) ^ (id >> 16) ^ (type * 2654435761u)) % CHILD_BUCKETS];
    while (*link && ((*link)->handle != handle || (*link)->type != type)) link = &(*link)->next;
    return link;
}

static void forget_gl_device(void *device);

static void discard_device(struct owned_device *device) {
    forget_gl_device(device->handle);  // destroyed, or its process gone: a later device may take its address
    for (unsigned i = 0; i < CHILD_BUCKETS; i++) {
        for (struct owned_child *object = device->objects[i], *next; object; object = next) {
            next = object->next;
            free(object);
        }
    }
    for (struct owned_queue *queue = device->queues, *next; queue; queue = next) {
        next = queue->next;
        free(queue);
    }
    free(device);
}

static bool pending_work(const struct owned_device *device) {
    if (device->unknown_queue_pending) return true;
    for (const struct owned_queue *queue = device->queues; queue; queue = queue->next)
        if (queue->pending) return true;
    return false;
}

static struct owned_queue *find_queue(struct vk_owner *owner, void *handle) {
    for (struct owned_device *device = owner->devices; device; device = device->next)
        for (struct owned_queue *queue = device->queues; queue; queue = queue->next)
            if (queue->handle == handle) return queue;
    return NULL;
}

static void note_queue(struct owned_device *device, void *handle) {
    if (!device || !handle) return;
    for (struct owned_queue *queue = device->queues; queue; queue = queue->next)
        if (queue->handle == handle) return;
    struct owned_queue *queue = malloc(sizeof(*queue));
    if (!queue) return;  // Submits on an unrecorded queue will conservatively mark every device pending.
    *queue = (struct owned_queue){.next = device->queues, .handle = handle};
    device->queues = queue;
}

static void *read_handle(uint64_t pointer, uint32_t index) {
    void *handle = NULL;
    if (pointer) memcpy(&handle, (const char *)(uintptr_t)pointer + sizeof(handle) * index, sizeof(handle));
    return handle;
}

static void observe_before(const void *key, size_t index, uint64_t args[8]) {
    struct life_call call = life_calls[index];
    if (call.action != DESTROY_INSTANCE && call.action != DESTROY_DEVICE && call.action != DESTROY_CHILD &&
        call.action != SUBMIT && call.action != QUEUE_IDLE && call.action != DEVICE_IDLE) return;
    void *parent = (void *)(uintptr_t)args[0];
    pthread_mutex_lock(&lifetime);
    struct vk_owner **entry = owner_link(key);
    struct vk_owner *owner = *entry;
    if (call.action == QUEUE_IDLE || call.action == DEVICE_IDLE) {
        // An internally synchronized queue can accept a submit while a host thread waits for it.
        idle_start.valid = owner && !owner->submitting;
        if (idle_start.valid) idle_start.epoch = owner->submission_epoch;
        goto done;
    }
    if (!owner) goto done;
    if (call.action == DESTROY_INSTANCE) {
        struct owned_instance **link = instance_link(owner, parent);
        struct owned_instance *instance = *link;
        if (instance) { *link = instance->next; free(instance); }
    } else if (call.action == SUBMIT) {
        owner->submission_epoch++;
        owner->submitting++;
        struct owned_queue *queue = find_queue(owner, parent);
        if (queue) queue->pending = true;
        else for (struct owned_device *device = owner->devices; device; device = device->next)
            device->unknown_queue_pending = true;
    } else {
        struct owned_device **link = device_link(owner, parent);
        struct owned_device *device = *link;
        if (!device) goto done;
        if (call.action == DESTROY_DEVICE) {
            *link = device->next;
            discard_device(device);
        } else {
            struct owned_child **child = child_link(device, call.type, (void *)(uintptr_t)args[1]);
            struct owned_child *object = *child;
            if (object) {
#ifdef __linux__
                if (!strcmp(lifetimes[object->type].destroy, "vkFreeMemory"))
                    device->test_live_bytes -= object->bytes;
#endif
                *child = object->next;
                free(object);
            } else if (args[1] && !device->incomplete && device->destroyers[call.type]) {
                // A failed bind can send the same resource through both local and outer cleanup.
                // For these individually owned objects the live set is authoritative. Translate a
                // stale handle to Vulkan's no-op, leaving the guest's allocation result untouched.
                const char *name = lifetimes[call.type].destroy;
                if (!strcmp(name, "vkDestroyImage") || !strcmp(name, "vkDestroyBuffer") || !strcmp(name, "vkFreeMemory")) {
                    if (device->stale_logged < 8) {
                        device->stale_logged++;
                        fprintf(stderr, "vulkan: ignored stale %s(%p) on device %p\n", name, (void *)(uintptr_t)args[1], parent);
                    }
                    args[1] = 0;
                }
            }
        }
    }
    if (!owner->instances && !owner->devices && !owner->incomplete && !owner->submitting) {
        *entry = owner->next;
        free(owner);
    }
done:
    pthread_mutex_unlock(&lifetime);
}

static void note_instance(struct vk_owner *owner, void *handle) {
    struct owned_instance *instance = malloc(sizeof(*instance));
    if (!instance) { owner->incomplete = true; return; }
    *instance = (struct owned_instance){.next = owner->instances, .handle = handle,
        .destroy = (destroy_root)instance_proc(handle, "vkDestroyInstance")};
    owner->instances = instance;
}

static void note_device(struct vk_owner *owner, void *handle) {
    struct owned_device *device = calloc(1, sizeof(*device));
    if (!device) { owner->incomplete = true; return; }
    device->handle = handle;
    if (device_proc) {
        device->destroy = (destroy_root)device_proc(handle, "vkDestroyDevice");
        device->idle = (wait_device)device_proc(handle, "vkDeviceWaitIdle");
    }
    device->next = owner->devices;
    owner->devices = device;
}

struct vk_header { uint32_t type; const struct vk_header *next; };

static bool uses_guest_pointer(uint64_t info) {
    // VkImportMemoryHostPointerInfoEXT may point to a mapping that disappears when the guest exits.
    const struct vk_header *entry = (const struct vk_header *)(uintptr_t)info;
    for (; entry; entry = entry->next) if (entry->type == 1000178000) return true;
    return false;
}

static uint32_t buffer_usage(const struct vk_header *info) {
    // VkBufferUsageFlags2CreateInfo replaces VkBufferCreateInfo::usage.
    for (const struct vk_header *p = info->next; p; p = p->next) {
        if (p->type == 1000470006) {
            uint64_t flags;
            memcpy(&flags, p + 1, sizeof(flags));
            return flags > UINT32_MAX ? UINT32_MAX : (uint32_t)flags;
        }
    }
    uint32_t flags;
    memcpy(&flags, (const char *)info + 32, sizeof(flags));
    return flags;
}

// Walk the lifetime table on allocation failure or an explicit Linux test snapshot. Requirements include unbound
// images, and bindings may alias. Their sum is not a footprint or a measure of fragmentation.
struct memory_sums {
    uint64_t allocated, images, buffers, rgba, bc, astc;
    unsigned heaps, small, large, nimages, nbuffers, unknown;
};

static void sum_device_memory(const struct owned_device *device, struct memory_sums *s) {
    for (unsigned i = 0; i < CHILD_BUCKETS; i++) {
        for (const struct owned_child *o = device->objects[i]; o; o = o->next) {
            const char *name = lifetimes[o->type].destroy;
            if (!strcmp(name, "vkFreeMemory")) {
                s->allocated += o->bytes;
                s->heaps++;
                if (o->bytes == (16u << 20)) s->small++;
                if (o->bytes == (64u << 20)) s->large++;
            } else if (!strcmp(name, "vkDestroyImage")) {
                s->nimages++;
                s->images += o->bytes;
                if (!o->bytes) s->unknown++;
                if (o->format >= 37 && o->format <= 50) s->rgba += o->bytes;   // RGBA8 and BGRA8
                if (o->format >= 131 && o->format <= 146) s->bc += o->bytes;   // BC1 through BC7
                if (o->format >= 157 && o->format <= 184) s->astc += o->bytes; // ASTC 4x4 through 12x12
            } else if (!strcmp(name, "vkDestroyBuffer")) {
                s->nbuffers++;
                s->buffers += o->bytes;
                if (!o->bytes) s->unknown++;
            }
        }
    }
}

// "vulkan memory: ..." for every device of every process, every report.
void pinguin_vk_memory_report(char *out, size_t cap) {
    struct memory_sums s = {0};
    unsigned devices = 0;
    pthread_mutex_lock(&lifetime);
    for (const struct vk_owner *owner = owners; owner; owner = owner->next)
        for (const struct owned_device *device = owner->devices; device; device = device->next, devices++)
            sum_device_memory(device, &s);
    pthread_mutex_unlock(&lifetime);
    out[0] = 0;
    if (!devices) return;
    snprintf(out, cap, "vulkan memory: %llu MiB allocated in %u blocks; images %llu MiB (RGBA/BGRA8 %llu, ASTC %llu, "
             "BC %llu, other %llu; %u images), buffers %llu MiB (%u); %u of unknown size",
             (unsigned long long)(s.allocated >> 20), s.heaps, (unsigned long long)(s.images >> 20),
             (unsigned long long)(s.rgba >> 20), (unsigned long long)(s.astc >> 20), (unsigned long long)(s.bc >> 20),
             (unsigned long long)((s.images - s.rgba - s.astc - s.bc) >> 20), s.nimages,
             (unsigned long long)(s.buffers >> 20), s.nbuffers, s.unknown);
}

// Never query the driver for a handle another thread may be about to destroy.
static void report_device_memory(struct owned_device *device, uint64_t requested) {
    if (requested && device->oom_logged >= 3) return;
    if (requested) device->oom_logged++;
    struct memory_sums s = {0};
    sum_device_memory(device, &s);
    uint64_t bytes[4] = {0};
    unsigned counts[4] = {0}, transfer16 = 0;
    for (unsigned i = 0; i < CHILD_BUCKETS; i++)
        for (const struct owned_child *o = device->objects[i]; o; o = o->next) {
            if (strcmp(lifetimes[o->type].destroy, "vkDestroyBuffer")) continue;
            // SDL requests both transfer bits even for one-way staging buffers.
            unsigned group = o->buffer_usage <= 3 ? o->buffer_usage : 0;
            counts[group]++;
            bytes[group] += o->bytes;
            if (group && o->bytes == (16u << 20)) transfer16++;
        }
    fprintf(stderr, "vulkan: %s %llu KiB, tracked %llu KiB across %u blocks (16 MiB %u, 64 MiB %u), "
            "image requirements %llu KiB (%u total, RGBA/BGRA8 %llu, BC %llu, ASTC %llu), buffers %llu KiB (%u total), "
            "%u unknown%s\n",
            requested ? "device OOM requesting" : "test idle request",
            (unsigned long long)(requested >> 10), (unsigned long long)(s.allocated >> 10), s.heaps, s.small, s.large,
            (unsigned long long)(s.images >> 10), s.nimages, (unsigned long long)(s.rgba >> 10),
            (unsigned long long)(s.bc >> 10), (unsigned long long)(s.astc >> 10), (unsigned long long)(s.buffers >> 10),
            s.nbuffers, s.unknown, device->incomplete ? ", incomplete tracking" : "");
    fprintf(stderr, "vulkan: buffer requirements (count/KiB) transfer-only src %u/%llu dst %u/%llu both %u/%llu "
            "(16 MiB %u), other %u/%llu\n", counts[1], (unsigned long long)(bytes[1] >> 10),
            counts[2], (unsigned long long)(bytes[2] >> 10), counts[3], (unsigned long long)(bytes[3] >> 10),
            transfer16, counts[0], (unsigned long long)(bytes[0] >> 10));
}

// Both VkMemoryAllocateInfo::allocationSize and the payload of the *Requirements2
// input/output structures follow a 16-byte sType/pNext header on the hostcall ABI.
static uint64_t after_header(uint64_t info) {
    uint64_t value = 0;
    if (info) memcpy(&value, (const char *)(uintptr_t)info + 16, sizeof(value));
    return value;
}

static void note_children(struct owned_device *device, struct life_call call, const uint64_t args[8], int32_t result) {
    unsigned type = call.type;
    const struct object_lifetime *life = &lifetimes[type];
    const struct creation_call *create = call.create;
    if (create->count < 0 && result != 0) {
        if (result == -2 && !strcmp(life->destroy, "vkFreeMemory")) report_device_memory(device, after_header(args[1]));
        return;
    }
    // A deferred command may fill results later. Its device cannot be reaped by the normal queue drain.
    if (result == 1000268002 || (!strcmp(life->destroy, "vkFreeMemory") && uses_guest_pointer(args[1]))) {
        device->incomplete = true;
        return;
    }
    // Batched pipeline and shader calls may leave valid handles even when the overall result is an error.
    uint32_t count = create->count < 0 ? 1 : (uint32_t)args[create->count];
    destroy_child destroy = device->destroyers[type];
    if (!destroy && device_proc) {
        destroy = (destroy_child)device_proc(device->handle, life->destroy);
        if (!destroy && life->alias) destroy = (destroy_child)device_proc(device->handle, life->alias);
        device->destroyers[type] = destroy;
    }
    for (uint32_t i = 0; i < count; i++) {
        void *handle = read_handle(args[create->output], i);
        if (!handle) continue;
        struct owned_child **link = child_link(device, type, handle);
        if (*link) continue;
        struct owned_child *object = destroy ? malloc(sizeof(*object)) : NULL;
        if (!object) { device->incomplete = true; continue; }
        *object = (struct owned_child){.handle = handle, .destroy = destroy, .type = type};
        if (!strcmp(life->destroy, "vkFreeMemory")) {
            object->bytes = after_header(args[1]);
#ifdef __linux__
            // Count successful allocations, including staging storage still held by submitted batches.
            device->test_live_bytes += object->bytes;
            if (getenv("PINGUIN_TEST_VK_MEMORY"))
                fprintf(stderr, "vulkan: live device memory %llu KiB\n",
                        (unsigned long long)(device->test_live_bytes >> 10));
#endif
        }
        if (!strcmp(life->destroy, "vkDestroyImage") && args[1])
            memcpy(&object->format, (const char *)(uintptr_t)args[1] + 24, sizeof(object->format));
        if (!strcmp(life->destroy, "vkDestroyBuffer") && args[1])
            object->buffer_usage = buffer_usage((const struct vk_header *)(uintptr_t)args[1]);
        *link = object;
    }
}

static void observe_complete(const void *key, size_t index, const uint64_t args[8], uint64_t result) {
    struct life_call call = life_calls[index];
    if (call.action == DESTROY_INSTANCE || call.action == DESTROY_DEVICE || call.action == DESTROY_CHILD) return;
    int32_t status = (int32_t)result;
    void *parent = (void *)(uintptr_t)args[0];
    pthread_mutex_lock(&lifetime);
    struct vk_owner **link = owner_link(key);
    if (!*link && call.action == CREATE_INSTANCE && status == 0) {
        *link = calloc(1, sizeof(**link));
        if (*link) (*link)->key = key;
    }
    struct vk_owner *owner = *link;
    if (!owner) goto done;
    bool idle = status == 0 && idle_start.valid && idle_start.epoch == owner->submission_epoch;
    if (call.action == SUBMIT) {
        if (owner->submitting) owner->submitting--;
    } else if (call.action == CREATE_INSTANCE) {
        if (status == 0) note_instance(owner, read_handle(args[2], 0));
    } else if (call.action == CREATE_DEVICE) {
        if (status == 0) note_device(owner, read_handle(args[3], 0));
    } else if (call.action == QUEUE_IDLE) {
        struct owned_queue *queue = find_queue(owner, parent);
        if (queue && idle) queue->pending = false;
    } else if (call.action == UNTRACKED_OWNER) {
        owner->incomplete = true;
    } else {
        struct owned_device *device = *device_link(owner, parent);
        if (!device) goto done;
        if (call.action == CREATE_CHILD) note_children(device, call, args, status);
        else if (call.action == REQUIREMENTS || call.action == REQUIREMENTS2) {
            uint64_t handle = call.action == REQUIREMENTS2 ? after_header(args[1]) : args[1];
            struct owned_child *o = *child_link(device, call.type, (void *)(uintptr_t)handle);
            if (o && args[2]) {
                if (call.action == REQUIREMENTS2) o->bytes = after_header(args[2]);
                else memcpy(&o->bytes, (const void *)(uintptr_t)args[2], sizeof(o->bytes));
            }
        } else if (call.action == GET_QUEUE || call.action == GET_QUEUE2)
            note_queue(device, read_handle(args[call.action == GET_QUEUE ? 3 : 2], 0));
        else if (call.action == UNTRACKED_DEVICE) device->incomplete = true;
        else if (call.action == DEVICE_IDLE && idle) {
#ifdef __linux__
            if (getenv("PINGUIN_TEST_VK_MEMORY")) report_device_memory(device, 0);
#endif
            device->unknown_queue_pending = false;
            for (struct owned_queue *queue = device->queues; queue; queue = queue->next) queue->pending = false;
        }
    }
done:
    pthread_mutex_unlock(&lifetime);
}

static uint64_t monotonic_ns(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_nsec;
}

static void release_device_textures(void *device);

static void *reap_owner(void *data) {
    struct vk_owner *owner = data;
    unsigned children = 0, devices = 0, instances = 0, skipped = 0;
    for (struct owned_device *device = owner->devices, *next; device; device = next) {
        next = device->next;
        bool safe = device->destroy && !device->incomplete;
        if (safe && pending_work(device)) {
            int status = device->idle ? device->idle(device->handle) : -1;
            safe = status == 0 || status == -4;  // VK_ERROR_DEVICE_LOST still permits destroying the device and its objects.
        }
        if (safe) {
            release_device_textures(device->handle);
            for (int phase = POOLS; phase < PHASES; phase++)
                for (unsigned i = 0; i < CHILD_BUCKETS; i++)
                    for (struct owned_child *object = device->objects[i]; object; object = object->next)
                        if ((int)lifetimes[object->type].phase == phase) {
                            object->destroy(device->handle, object->handle, NULL);
                            children++;
                        }
            device->destroy(device->handle, NULL);
            devices++;
        } else {
            owner->incomplete = true;
            skipped++;
        }
        discard_device(device);
    }
    for (struct owned_instance *instance = owner->instances, *next; instance; instance = next) {
        next = instance->next;
        if (!owner->incomplete && instance->destroy) { instance->destroy(instance->handle, NULL); instances++; }
        else skipped++;
        free(instance);
    }
    if (owner->live_devices || owner->live_instances)
        fprintf(stderr, "vulkan: guest %d exit reclaimed %u/%u objects, %u/%u devices, %u/%u instances in %.1f ms%s\n",
                owner->pid, children, owner->live_objects, devices, owner->live_devices, instances, owner->live_instances,
                (double)(monotonic_ns() - owner->ended_ns) / 1e6,
                skipped || owner->incomplete ? " (incomplete ownership or failed queue drain)" : "");
    free(owner);
    return NULL;
}

static void follow_program_ended(int pid);

static void observe_ended(const void *key) {
    pthread_mutex_lock(&lifetime);
    struct vk_owner **link = owner_link(key);
    struct vk_owner *owner = *link;
    if (owner) *link = owner->next;
    pthread_mutex_unlock(&lifetime);
    if (!owner) return;
    owner->pid = pinguin_native_hostcall_owner_pid(key);
    follow_program_ended(owner->pid);
    owner->key = NULL;
    owner->ended_ns = monotonic_ns();
    for (struct owned_instance *instance = owner->instances; instance; instance = instance->next) owner->live_instances++;
    for (struct owned_device *device = owner->devices; device; device = device->next) {
        owner->live_devices++;
        for (unsigned i = 0; i < CHILD_BUCKETS; i++)
            for (struct owned_child *object = device->objects[i]; object; object = object->next) owner->live_objects++;
    }
    for (struct owned_device *device = owner->devices; device; device = device->next) {
        if (device->incomplete || !pending_work(device)) continue;
        // A queue can still be waiting for a future signal from the dead guest. Keep the unbounded wait out of exit.
        fprintf(stderr, "vulkan: guest %d exit defers %u objects, %u devices, %u instances while queues drain\n",
                owner->pid, owner->live_objects, owner->live_devices, owner->live_instances);
        pthread_t worker;
        if (!pthread_create(&worker, NULL, reap_owner, owner)) { pthread_detach(worker); return; }
        for (struct owned_device *other = owner->devices; other; other = other->next)
            if (pending_work(other)) other->incomplete = true;
        break;
    }
    reap_owner(owner);
}

static void track_call(const char *name, struct life_call call) {
    for (size_t i = 0; i < PINGUIN_VK_COUNT; i++) {
        if (strcmp(pinguin_vk_functions[i].name, name)) continue;
        size_t index = PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i;
        if (life_tracked[index]) {
            fprintf(stderr, "vulkan: duplicate lifetime operation %s; exit cleanup disabled\n", name);
            life_valid = false;
            return;
        }
        life_calls[index] = call;
        life_tracked[index] = 1;
        break;
    }
}

static void init_lifetimes(void) {
    const struct { const char *name; enum life_action action; } roots[] = {
        {"vkCreateInstance", CREATE_INSTANCE}, {"vkDestroyInstance", DESTROY_INSTANCE},
        {"vkCreateDevice", CREATE_DEVICE}, {"vkDestroyDevice", DESTROY_DEVICE},
        {"vkGetDeviceQueue", GET_QUEUE}, {"vkGetDeviceQueue2", GET_QUEUE2},
        {"vkQueueSubmit", SUBMIT}, {"vkQueueSubmit2", SUBMIT}, {"vkQueueSubmit2KHR", SUBMIT}, {"vkQueueBindSparse", SUBMIT},
        {"vkDeviceWaitIdle", DEVICE_IDLE}, {"vkQueueWaitIdle", QUEUE_IDLE},
        {"vkCreateExternalComputeQueueNV", UNTRACKED_DEVICE}, {"vkCreatePipelineBinariesKHR", UNTRACKED_DEVICE},
        {"vkRegisterDeviceEventEXT", UNTRACKED_DEVICE}, {"vkRegisterDisplayEventEXT", UNTRACKED_DEVICE},
        {"vkAcquirePerformanceConfigurationINTEL", UNTRACKED_DEVICE}, {"vkAcquireProfilingLockKHR", UNTRACKED_DEVICE},
        {"vkInitializePerformanceApiINTEL", UNTRACKED_DEVICE}, {"vkBuildAccelerationStructuresKHR", UNTRACKED_DEVICE},
        {"vkCopyAccelerationStructureKHR", UNTRACKED_DEVICE}, {"vkCopyMemoryToAccelerationStructureKHR", UNTRACKED_DEVICE},
        {"vkCopyAccelerationStructureToMemoryKHR", UNTRACKED_DEVICE}, {"vkBuildMicromapsEXT", UNTRACKED_DEVICE},
        {"vkCopyMicromapEXT", UNTRACKED_DEVICE}, {"vkCopyMicromapToMemoryEXT", UNTRACKED_DEVICE},
        {"vkCopyMemoryToMicromapEXT", UNTRACKED_DEVICE}, {"vkAcquireDrmDisplayEXT", UNTRACKED_OWNER},
    };
    for (unsigned i = 0; i < sizeof(roots) / sizeof(*roots); i++)
        track_call(roots[i].name, (struct life_call){.action = roots[i].action});
    for (unsigned type = 0; type < LIFE_TYPES; type++) {
        const struct object_lifetime *life = &lifetimes[type];
        if (!strcmp(life->destroy, "vkDestroyImage") || !strcmp(life->destroy, "vkDestroyBuffer")) {
            const char *object = life->destroy + strlen("vkDestroy");
            const char *suffix[] = {"", "2", "2KHR"};
            for (unsigned i = 0; i < 3; i++) {
                char query[64];
                snprintf(query, sizeof(query), "vkGet%sMemoryRequirements%s", object, suffix[i]);
                track_call(query, (struct life_call){.action = i ? REQUIREMENTS2 : REQUIREMENTS, .type = type});
            }
        }
        for (unsigned i = 0; i < sizeof(life->create) / sizeof(*life->create) && life->create[i].name; i++)
            track_call(life->create[i].name, (struct life_call){CREATE_CHILD, type, &life->create[i]});
        struct life_call destroy = {.action = DESTROY_CHILD, .type = type};
        track_call(life->destroy, destroy);
        if (life->alias) track_call(life->alias, destroy);
    }
}

static void track_lifetimes(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, init_lifetimes);
    static const pinguin_native_hostcall_lifecycle hooks = {
        .tracked = life_tracked, .count = TABLE_SIZE, .before = observe_before, .complete = observe_complete, .ended = observe_ended,
    };
    if (life_valid && instance_proc) pinguin_native_set_hostcall_lifecycle(&hooks);
}

// A device has only the functions of what it enabled. A Linux loader's entry point for one it lacks jumps to nothing,
// and zink tells two names of a function apart by which of them is there.
static uint32_t host_device_has(void *device, uint32_t position) {
    return position < PINGUIN_VK_COUNT && device_proc && device_proc(device, pinguin_vk_functions[position].name) != NULL;
}

// Submissions park on the same condition as the CPU so a guest stop wakes both.
extern int pinguin_gpu_paused(void);
extern int pinguin_gpu_wait(void);

// Frames shown without the X server (pinguin_native_set_presenter): MoltenVK gives the Metal texture behind an image.
static pinguin_native_present_fn presenter;
static void *presenter_context;
static void (*image_texture)(void *image, void **texture);

void pinguin_native_set_presenter(pinguin_native_present_fn present, void *context) {
    __atomic_store_n(&presenter_context, context, __ATOMIC_RELEASE);
    __atomic_store_n(&presenter, present, __ATOMIC_RELEASE);
}

// The rate shown frames are to be paced to from now on (pinguin_native_set_pace), 0 when the guest keeps its own.
static uint32_t pace_hz;

void pinguin_native_set_pace(unsigned hz) {
    __atomic_store_n(&pace_hz, hz >= 10 && hz <= 240 ? hz : 0, __ATOMIC_RELAXED);
}

// Microseconds the guest's schedule is to move later (pinguin_native_delay_pace), passed on with the next shown frame.
static uint32_t pace_delay_us;

void pinguin_native_delay_pace(unsigned microseconds) {
    __atomic_fetch_add(&pace_delay_us, microseconds, __ATOMIC_RELAXED);
}

static void note_present(uint64_t image, uint32_t width, uint32_t height);
static int part_to_show(uint64_t image, uint32_t *width, uint32_t *height, uint32_t *drawn_w, uint32_t *drawn_h);
static void follow_frame(int pid, int measured, uint32_t drawn_w, uint32_t drawn_h, uint32_t width, uint32_t height);
static void trace_submit(void *queue, uint32_t count, const void *infos, int version2);
static void scene_submitted(uint32_t count, const void *infos, int version2);
extern unsigned pinguin_native_x11_resize_generation(void);
static unsigned last_resize_gen;

// VK_EXT_metal_objects (vulkan_metal.h): universal zero-copy MTLTexture export for KosmicKrisp and other Metal ICDs.
struct export_metal_create_info {
    uint32_t sType;
    const void *next;
    uint32_t export_type;
};
struct export_metal_objects_info {
    uint32_t sType;
    const void *next;
};
struct export_metal_texture_info {
    uint32_t sType;
    const void *next;
    void *image;
    void *image_view;
    void *buffer_view;
    uint32_t plane;
    void *mtl_texture;
};
enum {
    VK_STYPE_EXPORT_METAL_OBJECT_CREATE_INFO = 1000311000,
    VK_STYPE_EXPORT_METAL_OBJECTS_INFO = 1000311001,
    VK_STYPE_EXPORT_METAL_TEXTURE_INFO = 1000311006,
    VK_EXPORT_METAL_TEXTURE_BIT = 0x00000008,
    VK_STYPE_MEMORY_GET_METAL_HANDLE_INFO = 1000602002,
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT = 0x00040000,
};
struct memory_get_metal_handle_info {
    uint32_t sType;
    const void *next;
    uint64_t memory;
    uint32_t handle_type;
};

static void *image_device_of(uint64_t image);
static void *image_heap_texture(uint64_t image, uint32_t width, uint32_t height);

// The guest's frame in `image`, rendered already: 1 when shown (or dropped while paused), 0 when it must go through X.
// Shown, in bits 0-7 the rate the guest paces its frames to from now on (pinguin_native_set_pace), or 255 for its own
// (PINGUIN_DISPLAY_HZ) when none is set: a new game then starts at its own rate, not at one asked of an earlier game.
// Bits 8-23: how much later the guest's schedule is to go (pinguin_native_delay_pace), in tenths of a millisecond.
// Bit 31 (0x80000000) notifies guest_wsi that pinguin_native_x11_resize ran, so it checks window geometry right away.
static void dump_boundary(void);

// The copy of the next shown frame's depth (an image of the guest WSI's, 0 for none), named by the thread that shows it
// just before host_present (host_present_depth), and its texture while host_present's presenter runs.
static __thread uint64_t next_depth;
static __thread uint32_t next_depth_flags;
static __thread void *shown_depth;
static __thread uint32_t shown_depth_flags;

static uint32_t host_present(void *image, uint32_t width, uint32_t height) {
    dump_boundary();
    pinguin_native_present_fn present = __atomic_load_n(&presenter, __ATOMIC_ACQUIRE);
    if (!present) return 0;
    if (pinguin_gpu_paused()) return 1;  // no graphics work in the background
#ifdef __APPLE__
    if (!image_texture && !export_metal_objects && !(get_memory_metal_handle && metal_heap_texture))
        return 0;  // a presenter there takes Metal textures only
#endif
    note_present((uint64_t)image, width, height);
    void *texture = image;  // without MoltenVK/KosmicKrisp (the PC's tests), the image itself
    if (image_texture) {
        image_texture(image, &texture);
    } else if (export_metal_objects) {
        void *dev = image_device_of((uint64_t)image);
        if (!dev) dev = __atomic_load_n(&export_device, __ATOMIC_ACQUIRE);
        texture = NULL;
        if (dev) {
            struct export_metal_texture_info tex = {
                .sType = VK_STYPE_EXPORT_METAL_TEXTURE_INFO, .image = image, .plane = 1 /* COLOR */,
            };
            struct export_metal_objects_info info = {
                .sType = VK_STYPE_EXPORT_METAL_OBJECTS_INFO, .next = &tex,
            };
            export_metal_objects(dev, &info);
            texture = tex.mtl_texture;
        }
    } else if (get_memory_metal_handle && metal_heap_texture) {
        texture = image_heap_texture((uint64_t)image, width, height);
    }
    // The texture is the whole image; the app shows the part its program draws (part_to_show).
    uint32_t show_w = width, show_h = height, drawn_w, drawn_h;
    int shown_before = part_to_show((uint64_t)image, &show_w, &show_h, &drawn_w, &drawn_h);
    follow_frame(pinguin_native_hostcall_caller_pid(), shown_before, drawn_w, drawn_h, width, height);
    // The frame's depth copy (host_present_depth): its texture, as the frame's.
    void *depth_texture = NULL;
    if (next_depth) {
        if (image_texture) image_texture((void *)(uintptr_t)next_depth, &depth_texture);
#ifndef __APPLE__
        else depth_texture = (void *)(uintptr_t)next_depth;  // the PC's tests: the image itself
#endif
    }
    shown_depth = depth_texture;
    shown_depth_flags = next_depth_flags;
    next_depth = 0;
    int shown = texture && present(texture, show_w, show_h, __atomic_load_n(&presenter_context, __ATOMIC_ACQUIRE));
    shown_depth = NULL;
    if (!shown) return 0;
    uint32_t hz = __atomic_load_n(&pace_hz, __ATOMIC_RELAXED);
    uint32_t ret = hz ? hz : 255;
    uint32_t later = __atomic_exchange_n(&pace_delay_us, 0, __ATOMIC_RELAXED) / 100u;
    ret |= (later > 0xffffu ? 0xffffu : later) << 8;
    unsigned rgen = pinguin_native_x11_resize_generation();
    if (rgen != __atomic_load_n(&last_resize_gen, __ATOMIC_RELAXED)) {
        __atomic_store_n(&last_resize_gen, rgen, __ATOMIC_RELAXED);
        ret |= 0x80000000u;
    }
    return ret;
}

typedef int (*submit_function)(void *queue, uint32_t count, const void *infos, uint64_t fence);
static submit_function submit, submit2, submit2_khr;

static int host_submit(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    if (!pinguin_gpu_wait()) return -4;  // VK_ERROR_DEVICE_LOST on exit
    scene_submitted(count, infos, 0);
    trace_submit(queue, count, infos, 0);
    return submit(queue, count, infos, fence);
}

static int host_submit2(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    if (!pinguin_gpu_wait()) return -4;  // VK_ERROR_DEVICE_LOST on exit
    scene_submitted(count, infos, 1);
    trace_submit(queue, count, infos, 1);
    return submit2(queue, count, infos, fence);
}

static int host_submit2_khr(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    if (!pinguin_gpu_wait()) return -4;  // VK_ERROR_DEVICE_LOST on exit
    scene_submitted(count, infos, 1);
    trace_submit(queue, count, infos, 1);
    return submit2_khr(queue, count, infos, fence);
}

// What dynamic render passes ask of the GPU (pinguin_vk_call_report): on a tiled GPU (Apple's) an attachment loaded is read
// from memory into the tiles and one stored is written back, for the whole render area, each pass. The layouts are
// Vulkan 1.3's VkRenderingInfo and VkRenderingAttachmentInfo, as far as needed.
struct rendering_attachment {
    uint32_t sType;
    const void *next;
    uint64_t view;
    uint32_t layout, resolve_mode;
    uint64_t resolve_view;
    uint32_t resolve_layout, load, store;
    uint32_t clear[4];
};
struct rendering_info {
    uint32_t sType;
    const void *next;
    uint32_t flags;
    int32_t x, y;
    uint32_t width, height, layers, view_mask, colors;
    const struct rendering_attachment *color, *depth, *stencil;
};
enum { LOAD_OP_LOAD = 0, LOAD_OP_CLEAR = 1, STORE_OP_STORE = 0, STORE_OP_DONT_CARE = 1 };
static struct {
    _Atomic uint64_t passes, pixels, color_loads, color_clears, color_stores, depth_loads, depth_clears, depth_stores;
} passes;

typedef void (*rendering_function)(void *command_buffer, const struct rendering_info *info);
static rendering_function begin_rendering, begin_rendering_khr;

static void count_rendering(const struct rendering_info *info) {
    if (!info) return;
    uint64_t area = (uint64_t)info->width * info->height;
    atomic_fetch_add(&passes.passes, 1);
    atomic_fetch_add(&passes.pixels, area);
    for (uint32_t i = 0; info->color && i < info->colors; i++) {
        if (!info->color[i].view) continue;
        if (info->color[i].load == LOAD_OP_LOAD) atomic_fetch_add(&passes.color_loads, area);
        if (info->color[i].load == LOAD_OP_CLEAR) atomic_fetch_add(&passes.color_clears, area);
        if (info->color[i].store == STORE_OP_STORE) atomic_fetch_add(&passes.color_stores, area);
    }
    if (info->depth && info->depth->view) {
        if (info->depth->load == LOAD_OP_LOAD) atomic_fetch_add(&passes.depth_loads, area);
        if (info->depth->load == LOAD_OP_CLEAR) atomic_fetch_add(&passes.depth_clears, area);
        if (info->depth->store == STORE_OP_STORE) atomic_fetch_add(&passes.depth_stores, area);
    }
}

// ---- What happens to what a pass stores (pinguin_vk_store_report) ----
// A stored attachment is written from the GPU's tiles back to memory. Its next use says whether that was needed: a
// pass that loads it, a read (a copy from it, a barrier making it readable, presenting it), or else a pass, clear or
// discarding barrier that overwrites it all. Images are known by the views passes name; a handle MoltenVK reuses is
// simply taken over. Everything here runs under pass_lock: a few thousand calls a second at most.
enum use_kind { USE_LOAD, USE_READ, USE_PRESENT, USE_OVERWRITE, USE_KINDS };
enum attachment_kind { COLOUR, DEPTH };

static pthread_mutex_t pass_lock = PTHREAD_MUTEX_INITIALIZER;

#define VIEW_BITS 15
static struct { uint64_t view, image; void *device; } views[1u << VIEW_BITS];
#define IMAGE_BITS 14
struct image_state {
    uint64_t image, area;
    void *device;
    uint64_t memory, memory_offset;
    void *mtl_texture;  // retained id<MTLTexture> aliased onto KosmicKrisp's exported MTLHeap
    uint32_t flags, usage, format, width, height, samples;
    uint8_t pending;  // 0, or 1 + COLOUR/DEPTH: stored by a pass and not used since
    uint8_t dropped;  // that store was made DONT_CARE by the prediction
    uint8_t discarded;  // the DISCARDED_ aspects its last pass stored DONT_CARE (load_after_discard)
    int16_t key;      // the prediction slot of the pass that stored it, or -1
    uint8_t shown;    // presented before (host_present): what is drawn into it is followed
    uint8_t drawn;    // drawn_* holds what was drawn into it since it was last shown
    int32_t drawn_x0, drawn_y0, drawn_x1, drawn_y1;
    // A depth image (scene_depth): draws into it since the last present (atomic), the layout its last pass used, and
    // whether that pass cleared it to 0 (reversed: 1 near, 0 far).
    uint32_t depth_draws, depth_layout;
    uint8_t depth_reversed;
    uint32_t target_passes, target_draws;  // passes drawing into it and their draws, since the last targets report
    // A depth image: the sign of the height of the viewport its last pass drew with, 0 when not known (gl_device).
    int8_t view_sign;
};
static struct image_state images[1u << IMAGE_BITS];
static uint64_t untracked;  // handles a full table could not take

static uint32_t slot_of(uint64_t handle, int bits) { return (uint32_t)((handle * 0x9E3779B97F4A7C15ull) >> (64 - bits)); }

static struct image_state *image_entry(uint64_t image, int add) {
    if (!image) return NULL;
    uint32_t mask = (1u << IMAGE_BITS) - 1, i = slot_of(image, IMAGE_BITS);
    for (int n = 0; n < 64; n++, i = (i + 1) & mask) {
        if (images[i].image == image) return &images[i];
        if (!images[i].image) {
            if (!add) return NULL;
            images[i] = (struct image_state){.image = image, .key = -1};
            return &images[i];
        }
    }
    if (add) untracked++;
    return NULL;
}

static void remember_view(uint64_t view, uint64_t image, void *device) {
    uint32_t mask = (1u << VIEW_BITS) - 1, i = slot_of(view, VIEW_BITS);
    for (int n = 0; n < 64; n++, i = (i + 1) & mask) {
        if (views[i].view == view || !views[i].view) {
            views[i].view = view, views[i].image = image, views[i].device = device;
            return;
        }
    }
    untracked++;
}

// The device a view was made on: the frame dump's, where its image's entry no longer names one.
static void *device_of_view(uint64_t view) {
    uint32_t mask = (1u << VIEW_BITS) - 1, i = slot_of(view, VIEW_BITS);
    for (int n = 0; view && n < 64 && views[i].view; n++, i = (i + 1) & mask)
        if (views[i].view == view) return views[i].device;
    return NULL;
}

static uint64_t image_of_view(uint64_t view) {
    uint32_t mask = (1u << VIEW_BITS) - 1, i = slot_of(view, VIEW_BITS);
    for (int n = 0; view && n < 64 && views[i].view; n++, i = (i + 1) & mask)
        if (views[i].view == view) return views[i].image;
    return 0;
}

// The depth store prediction: a pass, known by its depth image, its depth load and its first colour image, whose stored
// depth has been overwritten unused PREDICT_AFTER times running stores it no more. Loaded, sampled (the descriptor sets
// of a draw, below), copied or shown counts as used: the first time a depth predicted away is used after all, the pass
// never predicts again, and the frame drawn then had a wrong depth buffer. On by default; the bench's option
// (pinguin_vk_set_pass_options) turns it on and off by turns of 10 s report windows, so that one session compares the
// GPU's time with and without, heat alike.
#define KEY_SLOTS 256
#define PREDICT_AFTER 16
#define BANNED (-1)
static struct { uint64_t depth, colour; uint32_t load; int32_t overwritten; } keys[KEY_SLOTS];
// predict_depth: the bench's on and off by turns; predict_active: on, unless PINGUIN_VK_KEEP_DEPTH_STORES is set.
static int predict_depth, predict_active = 1;
// PINGUIN_VK_KEEP_DEPTH_STORES: every depth store kept, the prediction off (read once).
static int keep_depth_stores(void) {
    static int keep = -1;
    if (keep < 0) keep = getenv("PINGUIN_VK_KEEP_DEPTH_STORES") != NULL;
    return keep;
}
static _Atomic uint64_t depth_stores;  // depth stores made pending so far (attach): reads to settle since
static int sampling_unknown;           // a depth sampled where descriptors are not followed: no prediction

static int key_of(uint64_t depth, uint64_t colour, uint32_t load) {
    uint32_t i = slot_of(depth ^ (colour * 31) ^ load, 8);
    for (int n = 0; n < KEY_SLOTS; n++, i = (i + 1) & (KEY_SLOTS - 1)) {
        if (keys[i].depth == depth && keys[i].colour == colour && keys[i].load == load) return (int)i;
        if (!keys[i].depth) {
            keys[i].depth = depth, keys[i].colour = colour, keys[i].load = load, keys[i].overwritten = 0;
            return (int)i;
        }
    }
    return -1;
}

static struct { uint64_t area[2][USE_KINDS], dropped, wrong, lost[3]; } store_uses;

// A pass that loads an aspect its image's last pass stored DONT_CARE: on a tiled GPU (Apple's) it finds what memory held
// before that pass, not what the pass drew, which lavapipe keeps. A stencil a pass marked, then lost so, leaves the
// pass after it testing marks that are not there: nothing drawn where the marks were. Counted by aspect (store_uses.lost,
// Mpx/s in the stores line); a clear, a copy into the image or a discarding barrier forgets the aspects.
enum { DISCARDED_COLOUR = 1, DISCARDED_DEPTH = 2, DISCARDED_STENCIL = 4 };
static void load_after_discard(struct image_state *image, uint8_t aspect, const struct rendering_attachment *a,
                               const struct rendering_info *info) {
    if (image && a->load == LOAD_OP_LOAD && (image->discarded & aspect))
        store_uses.lost[aspect == DISCARDED_COLOUR ? 0 : aspect == DISCARDED_DEPTH ? 1 : 2] +=
            (uint64_t)info->width * info->height;
}

// What a pass's store of an aspect leaves: discarded or not.
static void stored(struct image_state *image, uint8_t aspect, const struct rendering_attachment *a) {
    if (image) image->discarded = (uint8_t)((image->discarded & ~aspect) | (a->store == STORE_OP_DONT_CARE ? aspect : 0));
}

// The use that follows a store of `image`, if one is pending.
static void settle(struct image_state *image, enum use_kind use) {
    if (!image || !image->pending) return;
    enum attachment_kind kind = image->pending - 1;
    store_uses.area[kind][use] += image->area;
    if (image->key >= 0 && keys[image->key].overwritten != BANNED) {
        if (use == USE_OVERWRITE) keys[image->key].overwritten++;
        else if (image->dropped) keys[image->key].overwritten = BANNED, store_uses.wrong++;
        else keys[image->key].overwritten = 0;
    }
    image->pending = image->dropped = 0;
    image->key = -1;
}

// ---- A trace of the commands around passes (pinguin_vk_pass_trace_line) ----
// Armed by pinguin_vk_set_pass_options, it records TRACE_EVENTS events from the 7th and the 11th store report on (about 70
// and 110 s into a session: Minecraft's world), and pinguin_vk_pass_trace_line hands them out a line at a time.
enum trace_kind { T_BEGIN_CB, T_END_CB, T_PASS, T_END_PASS, T_COPY, T_CLEAR, T_BARRIER, T_SUBMIT, T_PRESENT };
struct trace_event {
    uint64_t ns, cb, a, b;
    uint32_t kind, x, y, z;
};
#define TRACE_EVENTS 2500
static struct trace_event trace[TRACE_EVENTS];
static uint32_t trace_used, trace_shown, trace_reports;
static int trace_armed, trace_recording;

static void trace_add(enum trace_kind kind, uint64_t cb, uint64_t a, uint64_t b, uint32_t x, uint32_t y, uint32_t z) {
    if (!trace_recording) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    trace[trace_used++] = (struct trace_event){(uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec, cb, a, b,
                                               kind, x, y, z};
    if (trace_used == TRACE_EVENTS) trace_recording = 0;
}

// A frame shown straight from its image (host_present): its colour was needed.
static void note_present(uint64_t image, uint32_t width, uint32_t height) {
    pthread_mutex_lock(&pass_lock);
    settle(image_entry(image, 0), USE_PRESENT);
    trace_add(T_PRESENT, 0, image, 0, width, height, 0);
    pthread_mutex_unlock(&pass_lock);
}

static int full_area(const struct image_state *image, const struct rendering_info *info) {
    return image->width && info->x <= 0 && info->y <= 0 && info->x + (int64_t)info->width >= image->width &&
           info->y + (int64_t)info->height >= image->height;
}

// One attachment of a pass: settles its image's last store and records this one. Returns its image entry.
static struct image_state *attach(const struct rendering_info *info, const struct rendering_attachment *a,
                                  enum attachment_kind kind) {
    struct image_state *image = image_entry(image_of_view(a->view), 1);
    if (!image) return NULL;
    settle(image, a->load == LOAD_OP_LOAD || !full_area(image, info) ? USE_LOAD : USE_OVERWRITE);
    if (a->store == STORE_OP_STORE) {
        image->pending = 1 + kind;
        image->area = (uint64_t)info->width * info->height;
        if (kind == DEPTH) atomic_fetch_add_explicit(&depth_stores, 1, memory_order_relaxed);
    }
    return image;
}

// A load or store op in two bits: LOAD/STORE 0, CLEAR/DONT_CARE 1, DONT_CARE 2, NONE 3.
static uint32_t op(uint32_t value) { return value > 2 ? 3 : value; }

static void dump_note_pass(void *cb, const struct rendering_info *info);

// ---- Passes that start again on what the pass before stored (pinguin_vk_call_report) ----
// A pass that loads the colour and depth the pass before it stored, at the same size, could have been one pass with it:
// on a tiled GPU each split writes the attachments to memory and reads them back. What came between says what ended the
// first one: zink ends its pass for a query result copy, a blit, a copy, a clear or a barrier outside a pass, and a flush
// starts a new command buffer. Each start again is counted under the first kind in this order that came between, for
// the 10 s report; its last slot, nothing at all. All under pass_lock; the counts are read without it.
enum between_kind { BETWEEN_NEW_CB, BETWEEN_QUERY_COPY, BETWEEN_QUERY_RESET, BETWEEN_BLIT, BETWEEN_COPY, BETWEEN_CLEAR,
                    BETWEEN_COMPUTE, BETWEEN_BARRIER, BETWEEN_KINDS };

// ---- What a pass that started again after barriers only was ended for (pinguin_vk_split_report) ----
// zink ends the pass of a command buffer just before a barrier it must record in that command buffer, so the first
// barrier recorded there after the pass ended is the one it ended the pass for; any after it came along. Of a barrier
// command, its first image, buffer or memory barrier, in that order, is kept (zink records one per command). zink on a
// device with VK_KHR_unified_image_layouts (KosmicKrisp and lavapipe have it) keeps its images in GENERAL and syncs
// them with memory barriers as well: their stages and accesses say what was synced. When there is none there, the
// first barrier recorded on another command buffer after the pass ended is kept instead, as "elsewhere".
enum barrier_kind { BARRIER_MEMORY, BARRIER_BUFFER, BARRIER_IMAGE, BARRIER_OWN_IMAGE, BARRIER_EXECUTION };
struct barrier_sig {
    uint64_t src_stage, src_access, dst_stage, dst_access;
    uint32_t old_layout, new_layout, kind, elsewhere;
};
// Those starts again by their first barrier, the first that applies: none on the pass's command buffer, a layout
// change, a barrier on an attachment of the pass itself, then by what it syncs for: shaders, attachments, vertex input
// (and indirect arguments), a transfer, anything else. Apart, how many of them come after a write.
enum split_kind { SPLIT_ELSEWHERE, SPLIT_LAYOUT, SPLIT_OWN, SPLIT_SHADERS, SPLIT_ATTACHMENTS, SPLIT_VERTEX,
                  SPLIT_TRANSFER, SPLIT_OTHER, SPLIT_KINDS };
static _Atomic uint64_t splits[SPLIT_KINDS], splits_after_write;
// Their first barriers seen most since the last report, counted the Space-Saving way (a new one takes the place of the
// least seen with its count plus one): the most seen are counted right, the others may be counted high.
static struct { struct barrier_sig sig; uint64_t count; } split_barriers[16];
// Writes in VkAccessFlags2: shader, colour and depth attachment, transfer, host, memory, command preprocess,
// acceleration structure, transform feedback and its counter, shader storage.
#define WRITE_ACCESS (0x40ull | 0x100 | 0x400 | 0x1000 | 0x4000 | 0x10000 | 0x40000 | 0x400000 | 0x2000000 | \
                      0x8000000 | 1ull << 34)
// Uniform, input attachment, shader read and write, shader sampled, storage read and write.
#define SHADER_ACCESS (0x8ull | 0x10 | 0x20 | 0x40 | 1ull << 32 | 1ull << 33 | 1ull << 34)
// Colour and depth attachment reads and writes, and non-coherent colour attachment reads.
#define ATTACHMENT_ACCESS (0x80ull | 0x100 | 0x200 | 0x400 | 0x80000)

// Of those starts again, the ones that made the depth readable to shaders, by what the pass before wrote of its depth
// attachment, and the ones from a shader's read of it to the depth tests, by what the pass started again then wrote:
// by depth_track's bits (none, depth, stencil alone, both), [4] not known. Stencil written alone leaves the depth
// as it was: a pass need not end to read it.
static _Atomic uint64_t splits_read_after[5], splits_written_after[5];
static struct {
    uint64_t colour0, depth, attachments[9];
    uint32_t width, height, between, count;
    int ended, barrier_seen, elsewhere_seen;
    int depth_known, wrote;  // whether its draws' depth writes were seen, and what it wrote (depth_track's bits)
    int after_read;          // started again for a shader's read of the depth before the depth tests
    void *cb;
    struct barrier_sig barrier;    // the first after the pass ended, on its command buffer
    struct barrier_sig elsewhere;  // the first after the pass ended, on another command buffer
} last_pass;
static _Atomic uint64_t restarts[BETWEEN_KINDS + 1];
static _Atomic uint64_t blits_same_size, blits_scaled;
// R8_UNORM is often sampled as alpha. These count recorded commands, not completed GPU work.
static _Atomic uint64_t r8_full, r8_partial, r8_alpha_views, r8_read_barriers;

static void dump_note_between(void *cb, enum between_kind kind);

static void note_between_locked(void *cb, enum between_kind kind) {
    if (last_pass.ended) last_pass.between |= 1u << kind;
    dump_note_between(cb, kind);
}

static void note_between(void *cb, enum between_kind kind) {
    pthread_mutex_lock(&pass_lock);
    note_between_locked(cb, kind);
    pthread_mutex_unlock(&pass_lock);
}

// A barrier command on cb: of its barriers, the one described here.
static void note_barrier_locked(void *cb, enum barrier_kind kind, uint64_t image, uint64_t src_stage,
                                uint64_t src_access, uint64_t dst_stage, uint64_t dst_access, uint32_t old_layout,
                                uint32_t new_layout) {
    note_between_locked(cb, BETWEEN_BARRIER);
    int here = cb == last_pass.cb;
    if (!last_pass.ended || (here ? last_pass.barrier_seen : last_pass.elsewhere_seen)) return;
    for (uint32_t i = 0; kind == BARRIER_IMAGE && i < last_pass.count; i++)
        if (last_pass.attachments[i] == image) kind = BARRIER_OWN_IMAGE;
    struct barrier_sig *b = here ? &last_pass.barrier : &last_pass.elsewhere;
    memset(b, 0, sizeof(*b));
    b->src_stage = src_stage, b->src_access = src_access, b->dst_stage = dst_stage, b->dst_access = dst_access;
    b->old_layout = old_layout, b->new_layout = new_layout, b->kind = kind, b->elsewhere = !here;
    *(here ? &last_pass.barrier_seen : &last_pass.elsewhere_seen) = 1;
}

// A pass started again after barriers only: counted by the first barrier after the last one ended. Returns whether that
// barrier waited for a shader's read of the depth before the depth tests write it (what the pass started again writes
// is counted when it ends).
static int note_split_locked(void) {
    const struct barrier_sig *b = &last_pass.barrier;
    enum split_kind kind = !last_pass.barrier_seen                  ? SPLIT_ELSEWHERE
                           : b->old_layout != b->new_layout         ? SPLIT_LAYOUT
                           : b->kind == BARRIER_OWN_IMAGE           ? SPLIT_OWN
                           : b->dst_access & SHADER_ACCESS          ? SPLIT_SHADERS
                           : b->dst_access & ATTACHMENT_ACCESS      ? SPLIT_ATTACHMENTS
                           : b->dst_access & 0x7                    ? SPLIT_VERTEX
                           : b->dst_access & 0x1800                 ? SPLIT_TRANSFER
                                                                    : SPLIT_OTHER;
    atomic_fetch_add(&splits[kind], 1);
    if (last_pass.barrier_seen && b->src_access & WRITE_ACCESS) atomic_fetch_add(&splits_after_write, 1);
    // A depth written by fragment tests made readable to shaders: what of it was written since the pass before began?
    if (last_pass.barrier_seen && b->src_stage & 0x300 && b->dst_access & SHADER_ACCESS)
        atomic_fetch_add(&splits_read_after[last_pass.depth_known ? last_pass.wrote & 3 : 4], 1);
    int after_read = last_pass.barrier_seen && b->src_access & SHADER_ACCESS && b->dst_stage & 0x300 &&
                     b->dst_access & 0x400;  // VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
    if (!last_pass.barrier_seen) b = &last_pass.elsewhere;
    if (!last_pass.barrier_seen && !last_pass.elsewhere_seen) return after_read;
    int slot = 0;
    for (int i = 0; i < 16; i++) {
        if (split_barriers[i].count && !memcmp(&split_barriers[i].sig, b, sizeof(*b))) {
            split_barriers[i].count++;
            return after_read;
        }
        if (split_barriers[i].count < split_barriers[slot].count) slot = i;
    }
    memcpy(&split_barriers[slot].sig, b, sizeof(*b));
    split_barriers[slot].count++;
    return after_read;
}

// After the attachments of a starting pass on cb are known (`images`, its colour ones and depth): whether it starts
// again on what the last pass stored.
static void note_pass_start_locked(void *cb, const struct rendering_info *info, uint64_t colour0, uint64_t depth,
                                   const uint64_t *images, uint32_t count, int loads) {
    int after_read = 0;
    if (last_pass.ended && loads && (colour0 || depth) && colour0 == last_pass.colour0 && depth == last_pass.depth &&
        info->width == last_pass.width && info->height == last_pass.height) {
        int kind = 0;
        while (kind < BETWEEN_KINDS && !(last_pass.between >> kind & 1)) kind++;
        atomic_fetch_add(&restarts[kind], 1);
        if (kind == BETWEEN_BARRIER) after_read = note_split_locked();
    }
    last_pass.colour0 = colour0, last_pass.depth = depth;
    last_pass.width = info->width, last_pass.height = info->height;
    last_pass.between = 0, last_pass.ended = 0, last_pass.barrier_seen = last_pass.elsewhere_seen = 0;
    last_pass.after_read = after_read;
    last_pass.cb = cb;
    last_pass.count = count < 9 ? count : 9;
    memcpy(last_pass.attachments, images, last_pass.count * sizeof(*images));
}

// ---- Whether a pass wrote depth (pinguin_vk_split_report) ----
// zink turns depth writes on and off with vkCmdSetDepthWriteEnable (extended dynamic state). A pass whose draws all had
// them off, that cleared neither its depth nor its stencil as it loaded them and called no vkCmdClearAttachments on
// them, left the depth as the barrier before it had made it readable: a barrier after it that makes the depth readable
// to shaders again, ending the pass for it, had nothing new to show them: zink without tools/mesa/patches/0024 marked
// the depth written at each pass it started again, whatever its draws did. A draw with the stencil test on writes the
// attachment too where a face's operations are not all VK_STENCIL_OP_KEEP and its write mask is not 0 (zink sets all
// three as dynamic state, vkCmdSetStencilTestEnable, vkCmdSetStencilOp and vkCmdSetStencilWriteMask): counted as depth
// writes alone, Tomb Raider's passes that wrote stencil were filed as passes that wrote none, 669 splits a second on
// iPhone build 348. Per command buffer, by slot: one that shares its slot is not known. Atomics, as any recording
// thread draws. stencil_ops and stencil_masks: by face, front 1 and back 2. wrote: WROTE_DEPTH and WROTE_STENCIL, apart.
enum { WROTE_DEPTH = 1, WROTE_STENCIL = 2 };
static struct depth_track {
    _Atomic(void *) cb;
    _Atomic int write_on, known, wrote, stencil_on, stencil_ops, stencil_masks;
} depth_track[256];

static struct depth_track *depth_of(void *cb) { return &depth_track[slot_of((uint64_t)(uintptr_t)cb, 8)]; }

// cb's slot, taken from the command buffer that had it: nothing of cb's state known yet, nothing written.
static struct depth_track *depth_slot(void *cb) {
    struct depth_track *d = depth_of(cb);
    if (atomic_load_explicit(&d->cb, memory_order_relaxed) != cb) {
        atomic_store_explicit(&d->cb, cb, memory_order_relaxed);
        atomic_store_explicit(&d->write_on, 0, memory_order_relaxed);
        atomic_store_explicit(&d->known, 0, memory_order_relaxed);
        atomic_store_explicit(&d->wrote, 0, memory_order_relaxed);
        atomic_store_explicit(&d->stencil_on, 0, memory_order_relaxed);
        atomic_store_explicit(&d->stencil_ops, 0, memory_order_relaxed);
        atomic_store_explicit(&d->stencil_masks, 0, memory_order_relaxed);
    }
    return d;
}

// What cb's pass wrote (WROTE_ bits) gains `bits`. Only the thread recording cb writes its slot.
static void depth_wrote(struct depth_track *d, int bits) {
    int old = atomic_load_explicit(&d->wrote, memory_order_relaxed);
    if ((old | bits) != old) atomic_store_explicit(&d->wrote, old | bits, memory_order_relaxed);
}

// A clear of cb's depth or stencil (WROTE_ bits) in its pass: written. Its draws' depth writes are not known until it
// sets one.
static void depth_cleared(void *cb, int bits) {
    depth_wrote(depth_slot(cb), bits);
}

static void depth_write_set(void *cb, uint32_t enable) {
    struct depth_track *d = depth_slot(cb);
    atomic_store_explicit(&d->write_on, enable != 0, memory_order_relaxed);
    atomic_store_explicit(&d->known, 1, memory_order_relaxed);
}

static void stencil_test_set(void *cb, uint32_t enable) {
    atomic_store_explicit(&depth_slot(cb)->stencil_on, enable != 0, memory_order_relaxed);
}

// Sets or clears the faces of face_mask (VK_STENCIL_FACE_FRONT_BIT 1, BACK 2) in *bits.
static void stencil_faces(_Atomic int *bits, uint32_t face_mask, int on) {
    int faces = (int)(face_mask & 3);
    int old = atomic_load_explicit(bits, memory_order_relaxed);
    atomic_store_explicit(bits, on ? old | faces : old & ~faces, memory_order_relaxed);
}

static void stencil_op_set(void *cb, uint32_t face_mask, uint32_t fail, uint32_t pass, uint32_t depth_fail) {
    stencil_faces(&depth_slot(cb)->stencil_ops, face_mask, fail || pass || depth_fail);  // 0: VK_STENCIL_OP_KEEP
}

static void stencil_write_mask_set(void *cb, uint32_t face_mask, uint32_t write_mask) {
    stencil_faces(&depth_slot(cb)->stencil_masks, face_mask, write_mask != 0);
}

static void dump_note_draw(void *cb, uint32_t draws);

static void scene_depth_drawn(void *cb, uint32_t draws);

// A draw command recorded into cb, holding `draws` draws (a multi-draw's count; an indirect draw's most).
static void sampled_by(void *cb, int point);

static void depth_drawn(void *cb, uint32_t draws) {
    sampled_by(cb, 0);
    dump_note_draw(cb, draws);
    scene_depth_drawn(cb, draws);
    struct depth_track *d = depth_of(cb);
    if (atomic_load_explicit(&d->cb, memory_order_relaxed) != cb) return;
    int bits = atomic_load_explicit(&d->write_on, memory_order_relaxed) ? WROTE_DEPTH : 0;
    if (atomic_load_explicit(&d->stencil_on, memory_order_relaxed) &&
        atomic_load_explicit(&d->stencil_ops, memory_order_relaxed) &
            atomic_load_explicit(&d->stencil_masks, memory_order_relaxed))
        bits |= WROTE_STENCIL;
    if (bits) depth_wrote(d, bits);
}

// At a pass's start: nothing written in it yet, unless it clears its depth or stencil as it loads them. Caller holds
// pass_lock.
static void depth_pass_start_locked(void *cb, const struct rendering_info *info) {
    int cleared = (info->depth && info->depth->view && info->depth->load == LOAD_OP_CLEAR ? WROTE_DEPTH : 0) |
                  (info->stencil && info->stencil->view && info->stencil->load == LOAD_OP_CLEAR ? WROTE_STENCIL : 0);
    struct depth_track *d = depth_of(cb);
    if (atomic_load_explicit(&d->cb, memory_order_relaxed) == cb)
        atomic_store_explicit(&d->wrote, 0, memory_order_relaxed);
    if (cleared) depth_cleared(cb, cleared);
}

// vkCmdClearAttachments in a pass: a clear of its depth or stencil writes them.
struct clear_attachment { uint32_t aspects, colour; uint32_t value[4]; };
_Static_assert(sizeof(struct clear_attachment) == 24, "VkClearAttachment");
typedef void (*clear_attachments_function)(void *, uint32_t, const void *, uint32_t, const void *);
static clear_attachments_function clear_attachments;
static void host_clear_attachments(void *cb, uint32_t n, const void *attachments, uint32_t rects, const void *rect) {
    const struct clear_attachment *a = attachments;
    int cleared = 0;
    for (uint32_t i = 0; a && i < n; i++)  // VK_IMAGE_ASPECT_DEPTH_BIT 2, VK_IMAGE_ASPECT_STENCIL_BIT 4
        cleared |= (a[i].aspects & 0x2 ? WROTE_DEPTH : 0) | (a[i].aspects & 0x4 ? WROTE_STENCIL : 0);
    if (cleared) depth_cleared(cb, cleared);
    clear_attachments(cb, n, attachments, rects, rect);
}

typedef void (*depth_write_function)(void *, uint32_t);
static depth_write_function set_depth_write, set_depth_write_ext;
static void host_set_depth_write(void *cb, uint32_t enable) {
    depth_write_set(cb, enable);
    set_depth_write(cb, enable);
}
static void host_set_depth_write_ext(void *cb, uint32_t enable) {
    depth_write_set(cb, enable);
    set_depth_write_ext(cb, enable);
}

static depth_write_function set_stencil_test, set_stencil_test_ext;
static void host_set_stencil_test(void *cb, uint32_t enable) {
    stencil_test_set(cb, enable);
    set_stencil_test(cb, enable);
}
static void host_set_stencil_test_ext(void *cb, uint32_t enable) {
    stencil_test_set(cb, enable);
    set_stencil_test_ext(cb, enable);
}

typedef void (*stencil_op_function)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
static stencil_op_function set_stencil_op, set_stencil_op_ext;
static void host_set_stencil_op(void *cb, uint32_t faces, uint32_t fail, uint32_t pass, uint32_t depth_fail,
                                uint32_t compare) {
    stencil_op_set(cb, faces, fail, pass, depth_fail);
    set_stencil_op(cb, faces, fail, pass, depth_fail, compare);
}
static void host_set_stencil_op_ext(void *cb, uint32_t faces, uint32_t fail, uint32_t pass, uint32_t depth_fail,
                                    uint32_t compare) {
    stencil_op_set(cb, faces, fail, pass, depth_fail);
    set_stencil_op_ext(cb, faces, fail, pass, depth_fail, compare);
}

typedef void (*stencil_mask_function)(void *, uint32_t, uint32_t);
static stencil_mask_function set_stencil_write_mask;
static void host_set_stencil_write_mask(void *cb, uint32_t faces, uint32_t mask) {
    stencil_write_mask_set(cb, faces, mask);
    set_stencil_write_mask(cb, faces, mask);
}

// The draws zink makes, each noting whether its pass wrote depth.
typedef void (*draw_function)(void *, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*draw_indexed_function)(void *, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
typedef void (*draw_indirect_function)(void *, uint64_t, uint64_t, uint32_t, uint32_t);
typedef void (*draw_count_function)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t);
typedef void (*draw_multi_function)(void *, uint32_t, const void *, uint32_t, uint32_t, uint32_t);
typedef void (*draw_multi_indexed_function)(void *, uint32_t, const void *, uint32_t, uint32_t, uint32_t, const void *);
static draw_function draw;
static draw_indexed_function draw_indexed;
static draw_indirect_function draw_indirect, draw_indexed_indirect;
static draw_count_function draw_indirect_count, draw_indexed_indirect_count;
static draw_multi_function draw_multi;
static draw_multi_indexed_function draw_multi_indexed;
static void host_draw(void *cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    depth_drawn(cb, 1);
    draw(cb, a, b, c, d);
}
static void host_draw_indexed(void *cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) {
    depth_drawn(cb, 1);
    draw_indexed(cb, a, b, c, d, e);
}
static void host_draw_indirect(void *cb, uint64_t buffer, uint64_t offset, uint32_t count, uint32_t stride) {
    depth_drawn(cb, count);
    draw_indirect(cb, buffer, offset, count, stride);
}
static void host_draw_indexed_indirect(void *cb, uint64_t buffer, uint64_t offset, uint32_t count, uint32_t stride) {
    depth_drawn(cb, count);
    draw_indexed_indirect(cb, buffer, offset, count, stride);
}
static void host_draw_indirect_count(void *cb, uint64_t buffer, uint64_t offset, uint64_t counts, uint64_t at,
                                     uint32_t most, uint32_t stride) {
    depth_drawn(cb, most);
    draw_indirect_count(cb, buffer, offset, counts, at, most, stride);
}
static void host_draw_indexed_indirect_count(void *cb, uint64_t buffer, uint64_t offset, uint64_t counts, uint64_t at,
                                             uint32_t most, uint32_t stride) {
    depth_drawn(cb, most);
    draw_indexed_indirect_count(cb, buffer, offset, counts, at, most, stride);
}
static void host_draw_multi(void *cb, uint32_t n, const void *draws, uint32_t instances, uint32_t first, uint32_t stride) {
    depth_drawn(cb, n);
    draw_multi(cb, n, draws, instances, first, stride);
}
static void host_draw_multi_indexed(void *cb, uint32_t n, const void *draws, uint32_t instances, uint32_t first,
                                    uint32_t stride, const void *offset) {
    depth_drawn(cb, n);
    draw_multi_indexed(cb, n, draws, instances, first, stride, offset);
}

static void note_pass_end(void *cb) {
    pthread_mutex_lock(&pass_lock);
    struct depth_track *d = depth_of(cb);
    bool mine = atomic_load_explicit(&d->cb, memory_order_relaxed) == cb;
    last_pass.wrote = mine ? atomic_load_explicit(&d->wrote, memory_order_relaxed) & 3 : 0;
    last_pass.depth_known = last_pass.wrote || (mine && atomic_load_explicit(&d->known, memory_order_relaxed));
    if (last_pass.after_read && cb == last_pass.cb) {  // the pass the flag was set for
        atomic_fetch_add(&splits_written_after[last_pass.depth_known ? last_pass.wrote : 4], 1);
        last_pass.after_read = 0;
    }
    last_pass.ended = 1;
    last_pass.between = 0, last_pass.barrier_seen = last_pass.elsewhere_seen = 0;
    pthread_mutex_unlock(&pass_lock);
}

// VkImageBlit's offsets (srcOffsets at 16 bytes, dstOffsets at 56; VkImageBlit2 has 16 more in front): a blit whose
// regions keep their size could be a copy.
static void count_blit(const uint8_t *regions, uint32_t n, size_t stride, size_t head) {
    int scaled = 0;
    for (uint32_t i = 0; regions && i < n; i++) {
        int32_t o[12];
        memcpy(o, regions + i * stride + head + 16, 24);
        memcpy(o + 6, regions + i * stride + head + 56, 24);
        for (int axis = 0; axis < 3; axis++) {
            int32_t src = o[3 + axis] - o[axis], dst = o[9 + axis] - o[6 + axis];
            if ((src < 0 ? -src : src) != (dst < 0 ? -dst : dst)) scaled = 1;
        }
    }
    atomic_fetch_add(scaled ? &blits_scaled : &blits_same_size, 1);
}

// ---- The part of a shown image its program draws (host_present) ----
// A program that goes on drawing at its size after its window grew is shown at that size, which the app scales and
// centres: Tomb Raider drew its 2248x1206 picture into the left of a 2616x1206 swapchain when the app made the X screen
// wider (its Full screen setting), and a dark strip filled the right. What a program draws into an image is told by
// the viewports set while passes render into it and by the regions blitted, copied or resolved into it; clears do not
// count. Only images presented before are followed. Under pass_lock.
static struct drawing {
    void *cb;
    uint64_t images[4];  // the shown images the command buffer's pass renders into
    uint32_t count;
    int32_t x0, y0, x1, y1;  // the viewports it set last, as one rectangle
    float near, far;         // and the first one's depth range
    int8_t sign;             // and the sign of the first one's height
    uint8_t viewport;
} drawings[256];

// A command buffer's entry; one that shares its slot is forgotten.
static struct drawing *drawing_of(void *cb) {
    struct drawing *d = &drawings[slot_of((uint64_t)(uintptr_t)cb, 8)];
    if (d->cb != cb) *d = (struct drawing){.cb = cb};
    return d;
}

static void draw_into(uint64_t handle, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    struct image_state *image = image_entry(handle, 0);
    if (!image || !image->shown || x1 <= x0 || y1 <= y0) return;
    if (!image->drawn) {
        image->drawn = 1;
        image->drawn_x0 = x0, image->drawn_y0 = y0, image->drawn_x1 = x1, image->drawn_y1 = y1;
        return;
    }
    if (x0 < image->drawn_x0) image->drawn_x0 = x0;
    if (y0 < image->drawn_y0) image->drawn_y0 = y0;
    if (x1 > image->drawn_x1) image->drawn_x1 = x1;
    if (y1 > image->drawn_y1) image->drawn_y1 = y1;
}

static void drawing_starts(void *cb, const struct rendering_info *info) {
    struct drawing *d = drawing_of(cb);
    d->count = 0;
    for (uint32_t i = 0; info->color && i < info->colors && d->count < 4; i++) {
        uint64_t views[2] = {info->color[i].view, info->color[i].resolve_mode ? info->color[i].resolve_view : 0};
        for (int k = 0; k < 2 && d->count < 4; k++) {
            struct image_state *image = views[k] ? image_entry(image_of_view(views[k]), 0) : NULL;
            if (image && image->shown) d->images[d->count++] = image->image;
        }
    }
    // Viewports set before the pass hold in it.
    for (uint32_t i = 0; d->viewport && i < d->count; i++) draw_into(d->images[i], d->x0, d->y0, d->x1, d->y1);
}

static void drawing_ends(void *cb) {
    struct drawing *d = &drawings[slot_of((uint64_t)(uintptr_t)cb, 8)];
    if (d->cb == cb) d->count = 0;
}

// VkViewport: x, y, width, height, minDepth, maxDepth; a negative height flips it.
static void drawn_way_up_locked(void *cb, int8_t sign);

static void viewports_set(void *cb, uint32_t count, const float *v) {
    if (!count || !v) return;
    float near = v[4], far = v[5], height = v[3];
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
    for (uint32_t i = 0; i < count; i++, v += 6) {
        float ax = v[0], bx = v[0] + v[2], ay = v[1], by = v[1] + v[3];
        if (bx < ax) { float t = ax; ax = bx; bx = t; }
        if (by < ay) { float t = ay; ay = by; by = t; }
        if ((int32_t)ax < x0) x0 = (int32_t)ax;
        if ((int32_t)ay < y0) y0 = (int32_t)ay;
        if ((int32_t)(bx + 0.999f) > x1) x1 = (int32_t)(bx + 0.999f);
        if ((int32_t)(by + 0.999f) > y1) y1 = (int32_t)(by + 0.999f);
    }
    int8_t sign = height < 0 ? -1 : 1;
    pthread_mutex_lock(&pass_lock);
    struct drawing *d = drawing_of(cb);
    d->x0 = x0, d->y0 = y0, d->x1 = x1, d->y1 = y1, d->viewport = 1;
    d->near = near, d->far = far, d->sign = sign;
    for (uint32_t i = 0; i < d->count; i++) draw_into(d->images[i], x0, y0, x1, y1);
    drawn_way_up_locked(cb, sign);
    pthread_mutex_unlock(&pass_lock);
}

typedef void (*viewport_function)(void *cb, uint32_t first, uint32_t count, const void *viewports);
typedef void (*viewport_count_function)(void *cb, uint32_t count, const void *viewports);
static viewport_function set_viewport;
static viewport_count_function set_viewport_with_count, set_viewport_with_count_ext;

static void host_set_viewport(void *cb, uint32_t first, uint32_t count, const void *viewports) {
    viewports_set(cb, count, viewports);
    set_viewport(cb, first, count, viewports);
}

static void host_set_viewport_with_count(void *cb, uint32_t count, const void *viewports) {
    viewports_set(cb, count, viewports);
    set_viewport_with_count(cb, count, viewports);
}

static void host_set_viewport_with_count_ext(void *cb, uint32_t count, const void *viewports) {
    viewports_set(cb, count, viewports);
    set_viewport_with_count_ext(cb, count, viewports);
}

// Regions of `n` structures of `stride` bytes written into `dst`: two VkOffset3D at `corners` (a blit), or a
// VkOffset3D at `corners` and a VkExtent3D after it (a copy or a resolve).
static void drawn_regions(uint64_t dst, const void *regions, uint32_t n, size_t stride, size_t corners, int blit) {
    if (!regions) return;
    pthread_mutex_lock(&pass_lock);
    for (uint32_t i = 0; i < n; i++) {
        int32_t v[6];
        memcpy(v, (const uint8_t *)regions + i * stride + corners, sizeof(v));
        int32_t x0 = v[0], y0 = v[1], x1 = blit ? v[3] : v[0] + v[3], y1 = blit ? v[4] : v[1] + v[4];
        if (x1 < x0) { int32_t t = x0; x0 = x1; x1 = t; }
        if (y1 < y0) { int32_t t = y0; y0 = y1; y1 = t; }
        draw_into(dst, x0, y0, x1, y1);
    }
    pthread_mutex_unlock(&pass_lock);
}

// The size a frame renders at (follow_frame): its largest colour pass into an image never shown (its scene), square
// ones left out (shadow and reflection maps); without one, the part of the shown image it draws into (part_to_show).
// Under pass_lock, taken by each shown frame.
static uint32_t scene_w, scene_h;

static void scene_pass(uint32_t width, uint32_t height) {
    if (width != height && (uint64_t)width * height > (uint64_t)scene_w * scene_h) scene_w = width, scene_h = height;
}

// The part of a frame of width x height to show: its top-left part that its program alone drew into, once that held for
// three frames in a row, at least a quarter of each side; the whole frame otherwise, and from each new frame size.
// *drawn_w x *drawn_h: that part in this frame alone, or the whole frame, or the picture drawn when it goes past the
// frame's edges (said once a frame size, after 3 frames: the frame then holds only part of it). Only for a frame
// drawn straight into its image: after a scene pass (scene_pass), the viewport it set holds on into the next pass of
// the command buffer here, which then looks drawn past the edges when a blit or a draw of its own scales the scene
// down. 1 when the image was shown before.
static struct { uint32_t width, height, want_w, want_h, w, h, seen, past, past_said; } shown_part;

static int part_to_show(uint64_t image, uint32_t *width, uint32_t *height, uint32_t *drawn_w, uint32_t *drawn_h) {
    *drawn_w = *width, *drawn_h = *height;
    pthread_mutex_lock(&pass_lock);
    if (shown_part.width != *width || shown_part.height != *height) {
        memset(&shown_part, 0, sizeof(shown_part));
        shown_part.width = shown_part.w = *width, shown_part.height = shown_part.h = *height;
    }
    // Taken in when first shown: an image only blitted or copied into has no entry from a pass.
    struct image_state *st = image_entry(image, 1);
    if (st && st->drawn) {
        uint32_t w = *width, h = *height;
        if (st->drawn_x0 <= 0 && st->drawn_y0 <= 0 && st->drawn_x1 > 0 && st->drawn_y1 > 0 &&
            ((uint32_t)st->drawn_x1 < w || (uint32_t)st->drawn_y1 < h) && (uint32_t)st->drawn_x1 * 4 >= w &&
            (uint32_t)st->drawn_y1 * 4 >= h) {
            if ((uint32_t)st->drawn_x1 < w) w = (uint32_t)st->drawn_x1;
            if ((uint32_t)st->drawn_y1 < h) h = (uint32_t)st->drawn_y1;
        }
        *drawn_w = w, *drawn_h = h;
        // A picture bigger than the frame, drawn past its edges: a program that kept its size when its window shrank.
        int64_t pw = (int64_t)st->drawn_x1 - st->drawn_x0, ph = (int64_t)st->drawn_y1 - st->drawn_y0;
        int past = !scene_w && (pw > (int64_t)*width + *width / 32 || ph > (int64_t)*height + *height / 32);
        if (past) {
            *drawn_w = (uint32_t)(pw > (int64_t)*width ? pw : (int64_t)*width);
            *drawn_h = (uint32_t)(ph > (int64_t)*height ? ph : (int64_t)*height);
        }
        shown_part.past = past ? shown_part.past + 1 : 0;
        if (shown_part.past == 3 && !shown_part.past_said) {
            shown_part.past_said = 1;
            fprintf(stderr, "vulkan: frames of %ux%u drawn from (%d, %d) to (%d, %d) for 3 frames: they hold only part "
                            "of the program's picture\n", *width, *height, st->drawn_x0, st->drawn_y0, st->drawn_x1,
                    st->drawn_y1);
        }
        if (w == shown_part.want_w && h == shown_part.want_h) {
            shown_part.seen++;
        } else {
            shown_part.want_w = w, shown_part.want_h = h, shown_part.seen = 1;
        }
        if (shown_part.seen >= 3 && (w != shown_part.w || h != shown_part.h)) {
            if (w < *width || h < *height)
                fprintf(stderr, "vulkan: frames of %ux%u drawn in their top-left %ux%u for 3 frames: shown at that size\n",
                        *width, *height, w, h);
            else
                fprintf(stderr, "vulkan: frames of %ux%u drawn whole again: shown whole\n", *width, *height);
            shown_part.w = w, shown_part.h = h;
        }
    }
    int before = st && st->shown;
    if (st) st->shown = 1, st->drawn = 0;
    *width = shown_part.w, *height = shown_part.h;
    pthread_mutex_unlock(&pass_lock);
    return before;
}

// ---- Whether the program follows the X screen's size (pinguin_native_set_follow_watcher) ----
static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pinguin_native_follow_fn watcher;
    void *context;
    int thread, watching, drawn;  // the deadline thread runs; a resize or a new program is not told yet; a frame was measured
    int pid;                      // the process that showed the last frame
    uint64_t launched;            // when a new program's watch began (CLOCK_MONOTONIC ns), 0 for a resize's
    uint64_t deadline;            // when the watch answers at the latest (CLOCK_MONOTONIC ns)
    uint32_t screen_w, screen_h;  // the X screen asked
    uint32_t before_w, before_h, before_sw, before_sh;  // rendered at and shown at before the resize
    uint32_t last_w, last_h, image_w, image_h;         // the last frame measured: rendered at, its image's size
    uint32_t same, after;  // frames in a row rendered at last_w x last_h, frames measured since the resize
    uint64_t held_since;   // when frames began to be rendered at last_w x last_h (CLOCK_MONOTONIC ns)
    int told_keep;         // the last answer said it keeps a size of its own: told again once it follows
} follow = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER};

struct follow_told {
    pinguin_native_follow_fn watcher;
    void *context;
    int followed;
    uint32_t width, height;
};

static uint64_t follow_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

// Under follow.lock: rendering at width x height follows the screen asked, being its size or having changed in its
// proportion since the resize (to 2 %).
static int follows_screen(uint32_t width, uint32_t height) {
    if (width == follow.screen_w && height == follow.screen_h) return 1;
    if (!follow.before_w || !follow.before_sw || (width == follow.before_w && height == follow.before_h)) return 0;
    uint64_t a = (uint64_t)width * follow.before_sw, b = (uint64_t)follow.before_w * follow.screen_w;
    uint64_t c = (uint64_t)height * follow.before_sh, d = (uint64_t)follow.before_h * follow.screen_h;
    return a * 50 >= b * 49 && a * 50 <= b * 51 && c * 50 >= d * 49 && c * 50 <= d * 51;
}

// Under follow.lock: ends the watch with its answer, which the caller gives the watcher once unlocked; `again` when
// it corrects an answer that it keeps a size of its own.
static void follow_answer(struct follow_told *told, int followed, uint32_t width, uint32_t height, int again) {
    follow.watching = 0;
    follow.told_keep = !followed;
    *told = (struct follow_told){follow.watcher, follow.context, followed, width, height};
    fprintf(stderr, "vulkan: the program %srenders at %ux%u with the X screen at %ux%u: %s\n", again ? "now " : "",
            width, height, follow.screen_w, follow.screen_h,
            followed ? "it follows the screen" : "it keeps a size of its own");
}

static void follow_tell(const struct follow_told *told) {
    if (told->watcher) told->watcher(told->followed, told->width, told->height, told->context);
}

static void follow_watch_locked(uint32_t screen_w, uint32_t screen_h);

// Each shown frame (host_present) of process `pid`: measured when its image was shown before, so that passes into it
// were not taken for its scene. A process that had not shown frames before is a new program: a watch from its first
// frame, against the screen's size, which its frames have (only windows filling the screen are shown here), replacing
// one not answered; what was measured of the program before it does not count. A program told to keep a size of its
// own is told again, once, when three frames in a row show it following the screen after all: Tomb Raider's first
// frames came at 1920x1080 (its logos and videos, iPhone builds 370 and 371), then the game at the screen's size.
static void follow_frame(int pid, int measured, uint32_t drawn_w, uint32_t drawn_h, uint32_t width, uint32_t height) {
    pthread_mutex_lock(&pass_lock);
    uint32_t w = scene_w, h = scene_h;
    scene_w = scene_h = 0;
    pthread_mutex_unlock(&pass_lock);
    if (!w) w = drawn_w, h = drawn_h;
    struct follow_told told = {0};
    pthread_mutex_lock(&follow.lock);
    if (follow.watcher && pid && pid != follow.pid) {
        follow.pid = pid;
        follow_watch_locked(width, height);
        follow.before_w = follow.before_h = follow.before_sw = follow.before_sh = 0;
        follow.last_w = follow.last_h = follow.image_w = follow.image_h = 0;
        follow.drawn = 0;
        follow.launched = follow_now();
    }
    if (follow.watcher && measured) {
        int same = w == follow.last_w && h == follow.last_h;
        follow.same = same ? follow.same + 1 : 1;
        if (!same) follow.held_since = follow_now();
        follow.last_w = w, follow.last_h = h, follow.image_w = width, follow.image_h = height, follow.drawn = 1;
        if (follow.watching && ++follow.after >= 3 && follow.same >= 3 && follows_screen(w, h))
            follow_answer(&told, 1, w, h, 0);
        else if (!follow.watching && follow.told_keep && follow.same >= 3 && follows_screen(w, h))
            follow_answer(&told, 1, w, h, 1);
    }
    pthread_mutex_unlock(&follow.lock);
    follow_tell(&told);
}

// A watch that no frame answered ends 2 s after its resize, with what the last frame measured says: the size from
// before the resize when none came since, the screen's when the program never drew with the GPU. A new program's waits
// for its first frame measured (its swapchain's images are each shown once first), 10 s at most, and says it keeps a
// size of its own once frames held that size 5 s (a game's logos, videos and menus come at sizes of their own before
// it renders at the screen's), 60 s after its first frame at most.
static void *follow_deadlines(void *unused) {
    (void)unused;
    pthread_mutex_lock(&follow.lock);
    for (;;) {
        while (!follow.watching) pthread_cond_wait(&follow.wake, &follow.lock);
        uint64_t now = follow_now();
        if (follow.launched && !follow.after && now >= follow.deadline && now < follow.launched + 10000000000ull)
            follow.deadline = now + 100000000ull;
        if (follow.launched && follow.after && follow.drawn && now >= follow.deadline &&
            !follows_screen(follow.last_w, follow.last_h)) {
            uint64_t held = follow.held_since + 5000000000ull, latest = follow.launched + 60000000000ull;
            if (now < held && now < latest) follow.deadline = held < latest ? held : latest;
        }
        if (now < follow.deadline) {
            uint64_t wait = (follow.deadline - now) / 1000;
            pthread_mutex_unlock(&follow.lock);
            usleep((useconds_t)(wait < 100000 ? wait : 100000));
            pthread_mutex_lock(&follow.lock);
            continue;
        }
        struct follow_told told;
        if (follow.drawn)
            follow_answer(&told, follows_screen(follow.last_w, follow.last_h), follow.last_w, follow.last_h, 0);
        else
            follow_answer(&told, 1, follow.screen_w, follow.screen_h, 0);
        pthread_mutex_unlock(&follow.lock);
        follow_tell(&told);
        pthread_mutex_lock(&follow.lock);
    }
    return NULL;
}

extern void pinguin_native_x11_set_resize_hook(void (*hook)(int width, int height));

// Under follow.lock: a watch from now against a screen of screen_w x screen_h, replacing one not answered.
static void follow_watch_locked(uint32_t screen_w, uint32_t screen_h) {
    follow.watching = 1, follow.launched = 0, follow.told_keep = 0;
    follow.screen_w = screen_w, follow.screen_h = screen_h;
    follow.before_w = follow.last_w, follow.before_h = follow.last_h;
    follow.before_sw = follow.image_w, follow.before_sh = follow.image_h;
    follow.same = follow.after = 0;
    follow.deadline = follow_now() + 2000000000ull;
    pthread_t thread;
    if (!follow.thread && !pthread_create(&thread, NULL, follow_deadlines, NULL)) {
        pthread_detach(thread);
        follow.thread = 1;
    }
    pthread_cond_signal(&follow.wake);
}

// The guest process `pid` ended (its Vulkan objects are being reclaimed): if it showed the last frames, nothing it
// rendered counts any more, and a resize with no program showing frames is answered with the screen's size.
static void follow_program_ended(int pid) {
    pthread_mutex_lock(&follow.lock);
    if (pid && pid == follow.pid) {
        follow.pid = 0;
        follow.drawn = 0, follow.told_keep = 0;
        follow.last_w = follow.last_h = follow.image_w = follow.image_h = 0;
        follow.same = 0;
    }
    pthread_mutex_unlock(&follow.lock);
}

// pinguin_native_x11_resize's hook: a watch from now, replacing one not answered.
static void follow_resized(int width, int height) {
    pthread_mutex_lock(&follow.lock);
    if (follow.watcher) follow_watch_locked((uint32_t)width, (uint32_t)height);
    pthread_mutex_unlock(&follow.lock);
}

void pinguin_native_set_follow_watcher(pinguin_native_follow_fn watcher, void *context) {
    pthread_mutex_lock(&follow.lock);
    follow.watcher = watcher, follow.context = context;
    if (!watcher) follow.watching = 0;
    pthread_mutex_unlock(&follow.lock);
    pinguin_native_x11_set_resize_hook(watcher ? follow_resized : NULL);
}

// ---- The scene's depth, for frame generation (pinguin_native_want_depth) ----
// The app makes frames between a game's frames better when it knows their depth. At each present the guest's WSI asks
// which depth image the frame drew most into (host_frame_depth), copies it in the present's own submission, after the
// frame on its queue, and names the copy before the frame is shown (host_present_depth); host_present then gives that
// copy's texture to the presenter (pinguin_native_present_depth). Reading the game's own depth image when the frame is
// shown would be too late: the guest's shower thread shows a frame while the game already draws the next into it.
// Draws are counted by command buffer as they are recorded, and on the depth images of their passes as the command
// buffer is submitted (scene_submitted). Images made with a depth format to be drawn into can also be copied from
// (host_create_image): games rarely ask for that.
static int want_depth;
enum { DEPTH_IMAGES = 64 };
static struct { uint64_t handle; struct image_state *state; } depth_images[DEPTH_IMAGES];  // under pass_lock
static struct {
    _Atomic(void *) cb;
    _Atomic(struct image_state *) depth, colour;  // the pass's depth and first colour attachment
    _Atomic(atomic_uint *) counted;               // where its draws into depth are counted; NULL: on depth itself
} scene_passes[256];  // by cb's slot

// The draws each command buffer recorded into depth images since it began, by image, counted on them each time it is
// submitted: zink and DXVK record a frame on one thread while another submits and presents the one before, and draws
// counted as recorded went to the frame before (host_frame_depth found none for the next, which came without depth).
// Submitted again, a command buffer counts again. An entry is taken under pass_lock: a free one near the command
// buffer's slot, else one submitted already, else the slot's own, whose draws are then counted at once.
enum { SCENE_CB_BITS = 10, SCENE_CBS = 1 << SCENE_CB_BITS, SCENE_PROBES = 16, SCENE_DEPTHS = 4 };
static struct scene_cb {
    _Atomic(void *) cb;
    atomic_bool submitted;  // since it last began
    struct {
        _Atomic(struct image_state *) image;
        _Atomic uint64_t handle;  // image's then: the image is still that one when it is counted
        atomic_uint draws;
    } depth[SCENE_DEPTHS];
} scene_cbs[SCENE_CBS];

static struct scene_cb *scene_cb_of(void *cb) {
    uint32_t home = slot_of((uint64_t)(uintptr_t)cb, SCENE_CB_BITS);
    for (uint32_t i = 0; i < SCENE_PROBES; i++) {
        struct scene_cb *s = &scene_cbs[(home + i) % SCENE_CBS];
        if (atomic_load_explicit(&s->cb, memory_order_relaxed) == cb) return s;
    }
    return NULL;
}

// Adds the entry's draws to its depth images.
static void scene_cb_count(struct scene_cb *s) {
    for (int i = 0; i < SCENE_DEPTHS; i++) {
        struct image_state *e = atomic_load_explicit(&s->depth[i].image, memory_order_relaxed);
        uint32_t draws = atomic_load_explicit(&s->depth[i].draws, memory_order_relaxed);
        if (e && draws && e->image == atomic_load_explicit(&s->depth[i].handle, memory_order_relaxed) && e->device)
            __atomic_fetch_add(&e->depth_draws, draws, __ATOMIC_RELAXED);
    }
}

static void scene_cb_clear(struct scene_cb *s) {
    for (int i = 0; i < SCENE_DEPTHS; i++) {
        atomic_store_explicit(&s->depth[i].image, NULL, memory_order_relaxed);
        atomic_store_explicit(&s->depth[i].draws, 0, memory_order_relaxed);
    }
    atomic_store_explicit(&s->submitted, false, memory_order_relaxed);
}

// cb's entry, taken for it when it has none. Caller holds pass_lock.
static struct scene_cb *scene_cb_locked(void *cb) {
    struct scene_cb *s = scene_cb_of(cb);
    if (s) return s;
    uint32_t home = slot_of((uint64_t)(uintptr_t)cb, SCENE_CB_BITS);
    struct scene_cb *free_entry = NULL, *done = NULL;
    for (uint32_t i = 0; i < SCENE_PROBES && !free_entry; i++) {
        struct scene_cb *e = &scene_cbs[(home + i) % SCENE_CBS];
        if (!atomic_load_explicit(&e->cb, memory_order_relaxed)) free_entry = e;
        else if (!done && atomic_load_explicit(&e->submitted, memory_order_relaxed)) done = e;
    }
    s = free_entry ? free_entry : done ? done : &scene_cbs[home];
    if (!free_entry && !done) scene_cb_count(s);  // not submitted yet: its draws counted now rather than lost
    scene_cb_clear(s);
    atomic_store_explicit(&s->cb, cb, memory_order_relaxed);
    return s;
}

// cb begins: what it recorded before will not be submitted. Caller holds pass_lock.
static void scene_begin_locked(void *cb) { scene_cb_clear(scene_cb_locked(cb)); }

// Where cb counts its draws into depth until it is submitted; NULL when its entry has no room for another depth image
// (its draws are then counted on the image as recorded). Caller holds pass_lock.
static atomic_uint *scene_counter_locked(void *cb, struct image_state *depth) {
    struct scene_cb *s = scene_cb_locked(cb);
    for (int i = 0; i < SCENE_DEPTHS; i++) {
        struct image_state *e = atomic_load_explicit(&s->depth[i].image, memory_order_relaxed);
        if (e && e != depth) continue;
        atomic_store_explicit(&s->depth[i].handle, depth->image, memory_order_relaxed);
        if (!e) atomic_store_explicit(&s->depth[i].image, depth, memory_order_relaxed);
        return &s->depth[i].draws;
    }
    return NULL;
}

void pinguin_native_want_depth(int want) { __atomic_store_n(&want_depth, want != 0, __ATOMIC_RELAXED); }

// VK_FORMAT_D16_UNORM, X8_D24_UNORM_PACK32, D32_SFLOAT, D16_UNORM_S8_UINT, D24_UNORM_S8_UINT, D32_SFLOAT_S8_UINT.
static int is_depth_format(uint32_t format) { return format >= 124 && format <= 130 && format != 127; }

// A depth image made to be drawn into, noted for host_frame_depth. Caller holds pass_lock.
static void note_depth_image_locked(struct image_state *image) {
    int free_slot = -1;
    for (int i = 0; i < DEPTH_IMAGES; i++) {
        struct image_state *e = depth_images[i].state;
        int stale = !e || e->image != depth_images[i].handle || !e->device;  // destroyed, or its slot taken again
        if (e == image && !stale) return;
        if (stale && free_slot < 0) free_slot = i;
    }
    if (free_slot >= 0) depth_images[free_slot].handle = image->image, depth_images[free_slot].state = image;
}

// The pass starting on cb draws into `depth` and `colour` (NULL: none). Caller holds pass_lock.
static void scene_pass_locked(void *cb, struct image_state *depth, struct image_state *colour,
                              const struct rendering_attachment *a) {
    uint32_t slot = slot_of((uint64_t)(uintptr_t)cb, 8);
    atomic_store_explicit(&scene_passes[slot].cb, cb, memory_order_relaxed);
    atomic_store_explicit(&scene_passes[slot].depth, depth, memory_order_relaxed);
    atomic_store_explicit(&scene_passes[slot].colour, colour, memory_order_relaxed);
    atomic_store_explicit(&scene_passes[slot].counted, depth ? scene_counter_locked(cb, depth) : NULL,
                          memory_order_relaxed);
    if (depth && a) {
        depth->depth_layout = a->layout;
        if (a->load == LOAD_OP_CLEAR) {
            float clear;
            memcpy(&clear, &a->clear[0], sizeof(clear));
            depth->depth_reversed = clear == 0.0f;
        }
    }
}

static void scene_depth_drawn(void *cb, uint32_t draws) {
    uint32_t slot = slot_of((uint64_t)(uintptr_t)cb, 8);
    if (atomic_load_explicit(&scene_passes[slot].cb, memory_order_relaxed) != cb) return;
    struct image_state *depth = atomic_load_explicit(&scene_passes[slot].depth, memory_order_relaxed);
    struct image_state *colour = atomic_load_explicit(&scene_passes[slot].colour, memory_order_relaxed);
    atomic_uint *counted = atomic_load_explicit(&scene_passes[slot].counted, memory_order_relaxed);
    if (counted) atomic_fetch_add_explicit(counted, draws, memory_order_relaxed);
    else if (depth) __atomic_fetch_add(&depth->depth_draws, draws, __ATOMIC_RELAXED);
    if (depth) __atomic_fetch_add(&depth->target_draws, draws, __ATOMIC_RELAXED);
    if (colour) __atomic_fetch_add(&colour->target_draws, draws, __ATOMIC_RELAXED);
}

// ---- The images frames draw into (pinguin_vk_targets_report) ----
// Which attachments the passes draw into, by size and format: a game's own motion vectors would show as a two-channel
// float target the size of its scene (RG16F), drawn into with the scene or by a pass of its own.
static const char *format_name(uint32_t format) {
    switch (format) {
    case 37: return "RGBA8";
    case 43: return "RGBA8 sRGB";
    case 44: return "BGRA8";
    case 50: return "BGRA8 sRGB";
    case 64: return "A2B10G10R10";
    case 76: return "R16F";
    case 83: return "RG16F";
    case 97: return "RGBA16F";
    case 100: return "R32F";
    case 103: return "RG32F";
    case 109: return "RGBA32F";
    case 122: return "B10G11R11F";
    case 124: return "D16";
    case 126: return "D32F";
    case 129: return "D24S8";
    case 130: return "D32FS8";
    default: return NULL;
    }
}

void pinguin_vk_targets_report(char *out, size_t cap, double seconds) {
    if (!cap) return;
    out[0] = 0;
    enum { MOST = 12 };
    struct { struct image_state *image; uint32_t passes, draws; } most[MOST];
    int n = 0;
    pthread_mutex_lock(&pass_lock);
    for (uint32_t i = 0; i < (1u << IMAGE_BITS); i++) {
        struct image_state *e = &images[i];
        uint32_t passes = e->target_passes, draws = __atomic_exchange_n(&e->target_draws, 0, __ATOMIC_RELAXED);
        e->target_passes = 0;
        if (!e->image || !passes) continue;
        int at;
        if (n < MOST) at = n++;
        else if (most[MOST - 1].passes < passes) at = MOST - 1;
        else continue;
        most[at].image = e, most[at].passes = passes, most[at].draws = draws;
        for (; at > 0 && most[at].passes > most[at - 1].passes; at--) {
            __typeof__(most[0]) t = most[at];
            most[at] = most[at - 1];
            most[at - 1] = t;
        }
    }
    size_t used = (size_t)snprintf(out, cap, "vulkan targets drawn into most, per second over %.0f s:", seconds);
    for (int i = 0; i < n && used < cap; i++) {
        struct image_state *e = most[i].image;
        const char *name = format_name(e->format);
        char format[16];
        if (!name) snprintf(format, sizeof(format), "format %u", e->format), name = format;
        used += (size_t)snprintf(out + used, cap - used, "%s %ux%u %s%s, %.1f passes, %.0f draws", i ? ";" : "",
                                 e->width, e->height, name, e->samples > 1 ? " MSAA" : "", most[i].passes / seconds,
                                 most[i].draws / seconds);
    }
    pthread_mutex_unlock(&pass_lock);
    if (!n) out[0] = 0;
}

// host_frame_depth's answer, in guest memory (vk/guest_wsi.c's struct frame_depth).
struct frame_depth {
    uint64_t image;
    uint32_t format, width, height, layout, flags;  // flags: FRAME_DEPTH_REVERSED, FRAME_DEPTH_UPSIDE_DOWN
};
enum { FRAME_DEPTH_REVERSED = 1, FRAME_DEPTH_UPSIDE_DOWN = 2 };

// The pass cb draws into set a viewport whose height has `sign`: its depth was drawn that way up. Caller holds
// pass_lock.
static void drawn_way_up_locked(void *cb, int8_t sign) {
    uint32_t slot = slot_of((uint64_t)(uintptr_t)cb, 8);
    if (atomic_load_explicit(&scene_passes[slot].cb, memory_order_relaxed) != cb) return;
    struct image_state *depth = atomic_load_explicit(&scene_passes[slot].depth, memory_order_relaxed);
    if (depth) depth->view_sign = sign;
}

// Devices of Mesa's zink, GL over Vulkan (its instance's engine is "mesa zink"), the last 8 made. GL keeps a picture
// with its first row at the bottom; Mesa turns a window's pictures over as they are drawn, with a viewport of negative
// height, but not those of a framebuffer of the program's own, which the program then shows turned over (a blit, or a
// quad drawn into the window). So the depth of a GL program drawn with a positive viewport is upside down from the
// frames shown, however it reaches the window. D3D through DXVK or vkd3d, and Vulkan, keep their first row at the top:
// the sign of their viewports says which way their projection goes, not which way up the picture is kept.
static void *_Atomic gl_devices[8];
static atomic_uint gl_devices_made;
static __thread int instance_is_gl;  // the instance this thread made last is zink's (a device follows on that thread)

static int gl_device(void *device) {
    for (int i = 0; device && i < 8; i++)
        if (atomic_load_explicit(&gl_devices[i], memory_order_relaxed) == device) return 1;
    return 0;
}

static void forget_gl_device(void *device) {
    for (int i = 0; device && i < 8; i++) {
        void *expected = device;
        atomic_compare_exchange_strong(&gl_devices[i], &expected, NULL);
    }
}

// Whether `depth` is upside down from the frames shown: a GL program's own framebuffer's.
static int upside_down_locked(const struct image_state *depth) {
    return depth->view_sign > 0 && gl_device(depth->device);
}
_Static_assert(sizeof(struct frame_depth) == 32, "struct frame_depth");

// The depth image a frame of width x height, about to show `shown`, drew most into since the last call, on the same device
// and at least a quarter of its area: 1 and *out, or 0 when the app does not want depth or the frame drew into none (a
// menu, a 2D game).
static uint32_t host_frame_depth(void *out, void *shown, uint32_t width, uint32_t height) {
    struct frame_depth *answer = out;
    if (!answer) return 0;
    int want = __atomic_load_n(&want_depth, __ATOMIC_RELAXED);
    struct image_state *best = NULL;
    uint32_t most = 0;
    pthread_mutex_lock(&pass_lock);
    struct image_state *frame = image_entry((uint64_t)(uintptr_t)shown, 0);
    void *device = frame ? frame->device : NULL;
    for (int i = 0; i < DEPTH_IMAGES; i++) {
        struct image_state *e = depth_images[i].state;
        if (!e || e->image != depth_images[i].handle || !e->device) continue;
        uint32_t draws = __atomic_exchange_n(&e->depth_draws, 0, __ATOMIC_RELAXED);
        if (draws > most && (uint64_t)e->width * e->height * 4 >= (uint64_t)width * height && e->samples <= 1 &&
            (e->usage & 0x01u) /* TRANSFER_SRC: copyable */ && (!device || e->device == device))
            best = e, most = draws;
    }
    if (best && want)
        *answer = (struct frame_depth){.image = best->image, .format = best->format, .width = best->width,
                                       .height = best->height,
                                       .layout = best->depth_layout ? best->depth_layout : 3 /* attachment optimal */,
                                       .flags = (best->depth_reversed ? FRAME_DEPTH_REVERSED : 0) |
                                                (upside_down_locked(best) ? FRAME_DEPTH_UPSIDE_DOWN : 0)};
    pthread_mutex_unlock(&pass_lock);
    return best && want;
}

static uint32_t host_present_depth(void *image, uint32_t flags) {
    next_depth = (uint64_t)(uintptr_t)image;
    next_depth_flags = flags;
    return 1;
}

int pinguin_native_present_depth(void **texture, unsigned *flags) {
    if (texture) *texture = shown_depth;
    if (flags) *flags = shown_depth_flags;
    return shown_depth != NULL;
}

static const struct rendering_info *track_rendering(void *command_buffer, const struct rendering_info *info,
                                                    struct rendering_info *copy, struct rendering_attachment *depth,
                                                    struct rendering_attachment *stencil) {
    count_rendering(info);
    if (!info) return info;
    pthread_mutex_lock(&pass_lock);
    uint64_t colour0 = 0, depth_image = 0, images[9];
    uint32_t ops = 0, count = 0;
    int loads = 0;
    for (uint32_t i = 0; info->color && i < info->colors; i++) {
        if (!info->color[i].view) continue;
        struct image_state *image = attach(info, &info->color[i], COLOUR);
        load_after_discard(image, DISCARDED_COLOUR, &info->color[i], info);
        stored(image, DISCARDED_COLOUR, &info->color[i]);
        if (image && count < 8) images[count++] = image->image;
        if (image && !image->shown) scene_pass(info->width, info->height);
        if (!colour0) {
            colour0 = image ? image->image : 0;
            ops = op(info->color[i].load) | op(info->color[i].store) << 2;
            loads = info->color[i].load == LOAD_OP_LOAD;
        }
    }
    const struct rendering_info *out = info;
    struct image_state *scene_depth = NULL, *depth_entry = NULL, *stencil_entry = NULL;
    if (info->depth && info->depth->view) {
        struct image_state *image = attach(info, info->depth, DEPTH);
        depth_entry = image;
        load_after_discard(image, DISCARDED_DEPTH, info->depth, info);
        scene_depth = image && is_depth_format(image->format) ? image : NULL;
        ops |= (op(info->depth->load) | op(info->depth->store) << 2) << 4;
        loads |= info->depth->load == LOAD_OP_LOAD;
        if (image) {
            depth_image = image->image;
            images[count++] = image->image;
            int key = key_of(image->image, colour0, info->depth->load);
            image->key = (int16_t)key;
            int shared_stencil = !info->stencil || !info->stencil->view || info->stencil->view == info->depth->view;
            if (scene_depth && (scene_depth->usage & 0x01u) && info->depth->store != STORE_OP_STORE &&
                __atomic_load_n(&want_depth, __ATOMIC_RELAXED)) {
                // Frame generation copies the scene's depth after the frame: a depth stored DONT_CARE holds nothing
                // then on a tiled GPU (Apple's), whatever lavapipe keeps. While it is wanted, every depth it could
                // copy is stored (the depth images made while it wanted depth: TRANSFER_SRC).
                *copy = *info;
                *depth = *info->depth;
                depth->store = STORE_OP_STORE;
                copy->depth = depth;
                out = copy;
            } else if (predict_active && !keep_depth_stores() && !sampling_unknown && key >= 0 && image->pending &&
                       shared_stencil &&
                       keys[key].overwritten >= PREDICT_AFTER &&
                       !((image->usage & 0x01u) && __atomic_load_n(&want_depth, __ATOMIC_RELAXED))) {
                *copy = *info;
                *depth = *info->depth;
                depth->store = STORE_OP_DONT_CARE;
                copy->depth = depth;
                if (info->stencil && info->stencil->view) {
                    *stencil = *info->stencil;
                    stencil->store = STORE_OP_DONT_CARE;
                    copy->stencil = stencil;
                }
                image->dropped = 1;
                store_uses.dropped += image->area;
                ops |= 1u << 8;
                out = copy;
            }
        }
    }
    if (info->stencil && info->stencil->view) {
        stencil_entry = image_entry(image_of_view(info->stencil->view), 1);
        load_after_discard(stencil_entry, DISCARDED_STENCIL, info->stencil, info);
    }
    if (depth_entry) stored(depth_entry, DISCARDED_DEPTH, out->depth);  // the stores the pass makes, ours included
    if (stencil_entry) stored(stencil_entry, DISCARDED_STENCIL, out->stencil);
    trace_add(T_PASS, (uint64_t)command_buffer, colour0, depth_image, ops, info->width, info->height | info->colors << 16);
    for (uint32_t i = 0; i < count; i++) {
        struct image_state *target = image_entry(images[i], 0);
        if (target) target->target_passes++;
    }
    scene_pass_locked(command_buffer, scene_depth, image_entry(colour0, 0), scene_depth ? info->depth : NULL);
    drawing_starts(command_buffer, info);
    struct drawing *starting = &drawings[slot_of((uint64_t)(uintptr_t)command_buffer, 8)];
    if (starting->cb == command_buffer && starting->viewport) drawn_way_up_locked(command_buffer, starting->sign);
    note_pass_start_locked(command_buffer, info, colour0, depth_image, images, count, loads);
    depth_pass_start_locked(command_buffer, info);
    dump_note_pass(command_buffer, info);
    pthread_mutex_unlock(&pass_lock);
    return out;
}

static void host_begin_rendering(void *command_buffer, const struct rendering_info *info) {
    struct rendering_info copy;
    struct rendering_attachment depth, stencil;
    begin_rendering(command_buffer, track_rendering(command_buffer, info, &copy, &depth, &stencil));
}

static void host_begin_rendering_khr(void *command_buffer, const struct rendering_info *info) {
    struct rendering_info copy;
    struct rendering_attachment depth, stencil;
    begin_rendering_khr(command_buffer, track_rendering(command_buffer, info, &copy, &depth, &stencil));
}

// A use of `image` outside passes: a read, or an overwrite; traced as `kind` with `detail`.
static void image_use(void *command_buffer, uint64_t image, enum use_kind use, enum trace_kind kind, uint64_t other,
                      uint32_t detail) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *entry = image_entry(image, 0);
    settle(entry, use);
    if (entry && use == USE_OVERWRITE) entry->discarded = 0;
    trace_add(kind, (uint64_t)command_buffer, image, other, detail, 0, 0);
    note_between_locked(command_buffer, kind == T_CLEAR ? BETWEEN_CLEAR : detail == 3 ? BETWEEN_BLIT : BETWEEN_COPY);
    pthread_mutex_unlock(&pass_lock);
}

// The layouts and accesses of image barriers: VkImageMemoryBarrier and VkImageMemoryBarrier2, as far as needed.
struct image_barrier {
    uint32_t sType;
    const void *next;
    uint32_t src_access, dst_access, old_layout, new_layout, src_family, dst_family;
    uint64_t image;
    uint32_t range[5];
};
struct image_barrier2 {
    uint32_t sType;
    const void *next;
    uint64_t src_stage, src_access, dst_stage, dst_access;
    uint32_t old_layout, new_layout, src_family, dst_family;
    uint64_t image;
    uint32_t range[5];
};
struct dependency_info {
    uint32_t sType;
    const void *next;
    uint32_t flags, memory_count;
    const void *memory;
    uint32_t buffer_count;
    const void *buffers;
    uint32_t image_count;
    const struct image_barrier2 *images;
};
// Input attachment, shader, transfer and memory reads; sampled and storage reads (VkAccessFlags2).
#define READ_ACCESS (0x10ull | 0x20 | 0x800 | 0x8000 | 3ull << 32)
_Static_assert(sizeof(struct image_barrier) == 72 && sizeof(struct image_barrier2) == 96, "image barriers");

static void barrier_use(void *command_buffer, uint64_t image, uint32_t old_layout, uint32_t new_layout,
                        uint64_t dst_access) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *entry = image_entry(image, 0);
    if (entry && entry->format == 9 && (dst_access & (0x20ull | (1ull << 32)))) r8_read_barriers++;
    if (entry && entry->pending) {
        if (old_layout == 0) settle(entry, USE_OVERWRITE);  // from VK_IMAGE_LAYOUT_UNDEFINED: contents discarded
        else if (dst_access & READ_ACCESS) settle(entry, USE_READ);
    }
    if (entry && old_layout == 0) entry->discarded = 0;  // the program discards it itself
    if (entry) trace_add(T_BARRIER, (uint64_t)command_buffer, image, dst_access, old_layout, new_layout, 0);
    pthread_mutex_unlock(&pass_lock);
}

typedef void (*barrier_function)(void *, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint32_t, const void *,
                                 uint32_t, const struct image_barrier *);
typedef void (*barrier2_function)(void *, const struct dependency_info *);
static barrier_function pipeline_barrier;
static barrier2_function pipeline_barrier2, pipeline_barrier2_khr;

static uint64_t field_at(const void *base, size_t offset, size_t size) {
    uint64_t value = 0;
    memcpy(&value, (const uint8_t *)base + offset, size);
    return value;
}

// ---- Depth images that shaders sample: a stored depth's "read" (pinguin_vk_store_report) ----
// zink makes a depth readable to its shaders with a barrier. On the phone it is a memory barrier, which names no image
// (KosmicKrisp keeps images in GENERAL and offers no feedback loop layout): a depth sampled after its store was counted
// as overwritten when the next frame cleared it, Tomb Raider's shadow maps on iPhone build 371 among them. A draw or a
// dispatch reads what the descriptor sets bound for it name instead. zink fills its sets with update templates, which
// keep where their image descriptors lie (templates); sets keep the depth images they name (sets); each command buffer
// keeps the sets bound at each index, and the depth images they name together (set_binds), which its draws settle as
// read. What cannot be followed (a template or set beyond its table, a push descriptor or descriptor buffer, an index
// past BIND_SETS) stops the depth store prediction for the session (sampling_unknown). Under pass_lock, apart from the
// draws' first look.
static int image_descriptor(uint32_t type) { return type == 1 || type == 2 || type == 3 || type == 10; }

#define TEMPLATE_BITS 10
#define TEMPLATE_SLOTS (1u << TEMPLATE_BITS)
#define TEMPLATE_ENTRIES 16
static struct {
    uint64_t handle;
    uint32_t entries;
    struct { uint32_t count, offset, stride; } at[TEMPLATE_ENTRIES];  // image descriptors (VkDescriptorImageInfo)
} templates[TEMPLATE_SLOTS];

#define SET_BITS 13
#define SET_DEPTHS 8
struct set_names { uint64_t set, depth[SET_DEPTHS]; uint32_t count; };
static struct set_names sets[1u << SET_BITS];

#define BIND_SLOTS 256
#define BIND_SETS 8
static struct set_binds {
    _Atomic(void *) cb;
    uint64_t bound[2][BIND_SETS];   // graphics, compute
    uint64_t depth[2][SET_DEPTHS];  // the depth images they name together
    _Atomic uint32_t count[2];
    _Atomic uint64_t settled;       // depth_stores when its draws last settled them
} set_binds[BIND_SLOTS];

static int template_slot(uint64_t handle, int add) {
    uint32_t i = slot_of(handle, TEMPLATE_BITS);
    for (int n = 0; handle && n < 64; n++, i = (i + 1) & (TEMPLATE_SLOTS - 1)) {
        if (templates[i].handle == handle) return (int)i;
        if (!templates[i].handle) {
            if (!add) return -1;
            templates[i].handle = handle, templates[i].entries = 0;
            return (int)i;
        }
    }
    return -1;
}

static struct set_names *set_entry(uint64_t set, int add) {
    uint32_t mask = (1u << SET_BITS) - 1, i = slot_of(set, SET_BITS);
    for (int n = 0; set && n < 64; n++, i = (i + 1) & mask) {
        if (sets[i].set == set) return &sets[i];
        if (!sets[i].set) {
            if (!add) return NULL;
            sets[i].set = set, sets[i].count = 0;
            return &sets[i];
        }
    }
    return NULL;
}

static void add_depth(uint64_t *list, uint32_t *count, uint64_t image) {
    for (uint32_t i = 0; i < *count; i++)
        if (list[i] == image) return;
    if (*count < SET_DEPTHS) list[(*count)++] = image;
    else sampling_unknown = 1;
}

// The depth image a VkDescriptorImageInfo names (its view at 8), added to list.
static void add_named_depth(const uint8_t *image_info, uint64_t *list, uint32_t *count) {
    struct image_state *image = image_entry(image_of_view(field_at(image_info, 8, 8)), 0);
    if (image && is_depth_format(image->format)) add_depth(list, count, image->image);
}

// What `set` names is now `list` (replace), or adds `list` (a partial update).
static void set_names_locked(uint64_t set, const uint64_t *list, uint32_t count, int replace) {
    struct set_names *s = set_entry(set, count != 0);
    if (!s) {
        if (count) sampling_unknown = 1;
        return;
    }
    if (replace) s->count = 0;
    for (uint32_t i = 0; i < count; i++) add_depth(s->depth, &s->count, list[i]);
}

// The depth images a template's image descriptors in `data` name.
static void template_names_locked(uint64_t handle, const uint8_t *data, uint64_t *list, uint32_t *count) {
    int t = template_slot(handle, 0);
    for (uint32_t e = 0; t >= 0 && data && e < templates[t].entries; e++)
        for (uint32_t k = 0; k < templates[t].at[e].count; k++)
            add_named_depth(data + templates[t].at[e].offset + (size_t)k * templates[t].at[e].stride, list, count);
}

// The depth images the image descriptors of VkWriteDescriptorSet `w` name.
static void write_names_locked(const uint8_t *w, uint64_t *list, uint32_t *count) {
    if (!image_descriptor((uint32_t)field_at(w, 36, 4))) return;
    const uint8_t *infos = (const uint8_t *)(uintptr_t)field_at(w, 40, 8);
    for (uint32_t k = 0; infos && k < (uint32_t)field_at(w, 32, 4); k++) add_named_depth(infos + k * 24, list, count);
}

static struct set_binds *binds_of(void *cb, int add) {
    uint32_t i = slot_of((uint64_t)(uintptr_t)cb, 8);
    for (int n = 0; cb && n < BIND_SLOTS; n++, i = (i + 1) & (BIND_SLOTS - 1)) {
        void *at = atomic_load_explicit(&set_binds[i].cb, memory_order_acquire);
        if (at == cb) return &set_binds[i];
        if (!at) {
            if (!add) return NULL;
            memset(set_binds[i].bound, 0, sizeof(set_binds[i].bound));
            atomic_store_explicit(&set_binds[i].count[0], 0, memory_order_relaxed);
            atomic_store_explicit(&set_binds[i].count[1], 0, memory_order_relaxed);
            atomic_store_explicit(&set_binds[i].settled, 0, memory_order_relaxed);
            atomic_store_explicit(&set_binds[i].cb, cb, memory_order_release);
            return &set_binds[i];
        }
    }
    return NULL;
}

static void unbind_sets_locked(void *cb) {
    struct set_binds *b = binds_of(cb, 0);
    if (!b) return;
    memset(b->bound, 0, sizeof(b->bound));
    atomic_store_explicit(&b->count[0], 0, memory_order_relaxed);
    atomic_store_explicit(&b->count[1], 0, memory_order_relaxed);
}

// Sets bound at `first` on (graphics 0, compute 1): what the sets bound there now name together.
static void bind_sets(void *cb, int point, uint32_t first, uint32_t count, const uint64_t *handles) {
    pthread_mutex_lock(&pass_lock);
    struct set_binds *b = binds_of(cb, 1);
    if (!b) sampling_unknown = 1;
    for (uint32_t i = 0; b && handles && i < count; i++) {
        if (first + i < BIND_SETS) b->bound[point][first + i] = handles[i];
        else if (set_entry(handles[i], 0)) sampling_unknown = 1;
    }
    if (b) {
        uint64_t list[SET_DEPTHS];
        uint32_t named = 0;
        for (uint32_t i = 0; i < BIND_SETS; i++) {
            const struct set_names *s = set_entry(b->bound[point][i], 0);
            for (uint32_t k = 0; s && k < s->count; k++) add_depth(list, &named, s->depth[k]);
        }
        memcpy(b->depth[point], list, named * sizeof(*list));
        atomic_store_explicit(&b->count[point], named, memory_order_release);
        atomic_store_explicit(&b->settled, 0, memory_order_relaxed);
    }
    pthread_mutex_unlock(&pass_lock);
}

// A draw (point 0) or dispatch (1) on cb: the depth images its sets name are read, if stored since it last looked.
static void sampled_by(void *cb, int point) {
    struct set_binds *b = binds_of(cb, 0);
    if (!b || !atomic_load_explicit(&b->count[point], memory_order_acquire)) return;
    uint64_t stores = atomic_load_explicit(&depth_stores, memory_order_relaxed);
    if (atomic_load_explicit(&b->settled, memory_order_relaxed) == stores) return;
    pthread_mutex_lock(&pass_lock);
    for (uint32_t i = 0; i < atomic_load_explicit(&b->count[point], memory_order_relaxed); i++)
        settle(image_entry(b->depth[point][i], 0), USE_READ);
    atomic_store_explicit(&b->settled, stores, memory_order_relaxed);
    pthread_mutex_unlock(&pass_lock);
}

typedef int (*template_function)(void *, const void *, const void *, uint64_t *);
typedef void (*update_template_function)(void *, uint64_t, uint64_t, const void *);
typedef void (*update_sets_function)(void *, uint32_t, const void *, uint32_t, const void *);
typedef void (*bind_sets_function)(void *, uint32_t, uint64_t, uint32_t, uint32_t, const uint64_t *, uint32_t,
                                   const uint32_t *);
typedef void (*bind_sets2_function)(void *, const void *);
typedef void (*push_set_function)(void *, uint32_t, uint64_t, uint32_t, uint32_t, const void *);
typedef void (*push_template_function)(void *, uint64_t, uint64_t, uint32_t, const void *);
typedef void (*push_info_function)(void *, const void *);
typedef void (*bind_buffers_function)(void *, uint32_t, const void *);
static template_function create_template, create_template_khr;
static update_template_function update_with_template, update_with_template_khr;
static update_sets_function update_sets;
static bind_sets_function bind_descriptor_sets;
static bind_sets2_function bind_descriptor_sets2, bind_descriptor_sets2_khr;
static push_set_function push_set, push_set_khr;
static push_template_function push_template, push_template_khr;
static push_info_function push_set2, push_set2_khr, push_template2, push_template2_khr;
static bind_buffers_function bind_descriptor_buffers;

// VkDescriptorUpdateTemplateCreateInfo: its entries' count at 20 and array at 24; VkDescriptorUpdateTemplateEntry
// (32 bytes): descriptorCount at 8, descriptorType at 12, offset at 16, stride at 24.
static int created_template(int result, const void *info, uint64_t *out) {
    if (result || !info || !out) return result;
    const uint8_t *entries = (const uint8_t *)(uintptr_t)field_at(info, 24, 8);
    uint32_t count = entries ? (uint32_t)field_at(info, 20, 4) : 0, images = 0;
    for (uint32_t e = 0; e < count; e++) images += image_descriptor((uint32_t)field_at(entries + e * 32, 12, 4));
    pthread_mutex_lock(&pass_lock);
    // Kept only with image descriptors; a handle made again forgets what it was.
    int t = template_slot(*out, images != 0);
    if (t >= 0) templates[t].entries = 0;
    else if (images) sampling_unknown = 1;
    for (uint32_t e = 0; t >= 0 && e < count; e++) {
        const uint8_t *entry = entries + e * 32;
        if (!image_descriptor((uint32_t)field_at(entry, 12, 4))) continue;
        uint64_t offset = field_at(entry, 16, 8), stride = field_at(entry, 24, 8);
        if (templates[t].entries == TEMPLATE_ENTRIES || offset > UINT32_MAX || stride > UINT32_MAX) {
            sampling_unknown = 1;
            break;
        }
        templates[t].at[templates[t].entries].count = (uint32_t)field_at(entry, 8, 4);
        templates[t].at[templates[t].entries].offset = (uint32_t)offset;
        templates[t].at[templates[t].entries++].stride = (uint32_t)stride;
    }
    pthread_mutex_unlock(&pass_lock);
    return result;
}

static int host_create_template(void *device, const void *info, const void *allocator, uint64_t *out) {
    return created_template(create_template(device, info, allocator, out), info, out);
}

static int host_create_template_khr(void *device, const void *info, const void *allocator, uint64_t *out) {
    return created_template(create_template_khr(device, info, allocator, out), info, out);
}

static void updated_with_template(uint64_t set, uint64_t handle, const void *data) {
    pthread_mutex_lock(&pass_lock);
    uint64_t list[SET_DEPTHS];
    uint32_t count = 0;
    template_names_locked(handle, data, list, &count);
    set_names_locked(set, list, count, 1);
    pthread_mutex_unlock(&pass_lock);
}

static void host_update_with_template(void *device, uint64_t set, uint64_t handle, const void *data) {
    updated_with_template(set, handle, data);
    update_with_template(device, set, handle, data);
}

static void host_update_with_template_khr(void *device, uint64_t set, uint64_t handle, const void *data) {
    updated_with_template(set, handle, data);
    update_with_template_khr(device, set, handle, data);
}

// VkWriteDescriptorSet (64 bytes): dstSet at 16; VkCopyDescriptorSet (56 bytes): srcSet at 16, dstSet at 32.
static void host_update_sets(void *device, uint32_t write_count, const void *writes, uint32_t copy_count,
                             const void *copies) {
    pthread_mutex_lock(&pass_lock);
    for (uint32_t i = 0; writes && i < write_count; i++) {
        const uint8_t *w = (const uint8_t *)writes + i * 64;
        uint64_t list[SET_DEPTHS];
        uint32_t count = 0;
        write_names_locked(w, list, &count);
        set_names_locked(field_at(w, 16, 8), list, count, 0);
    }
    for (uint32_t i = 0; copies && i < copy_count; i++) {
        const uint8_t *c = (const uint8_t *)copies + i * 56;
        const struct set_names *from = set_entry(field_at(c, 16, 8), 0);
        if (from) set_names_locked(field_at(c, 32, 8), from->depth, from->count, 0);
    }
    pthread_mutex_unlock(&pass_lock);
    update_sets(device, write_count, writes, copy_count, copies);
}

static void host_bind_descriptor_sets(void *cb, uint32_t point, uint64_t layout, uint32_t first, uint32_t count,
                                      const uint64_t *handles, uint32_t dynamic_count, const uint32_t *dynamic) {
    if (point <= 1) bind_sets(cb, (int)point, first, count, handles);
    bind_descriptor_sets(cb, point, layout, first, count, handles, dynamic_count, dynamic);
}

// VkBindDescriptorSetsInfo: stageFlags at 16, firstSet at 32, descriptorSetCount at 36, pDescriptorSets at 40.
static void bound_sets2(void *cb, const void *info) {
    if (!info) return;
    uint32_t stages = (uint32_t)field_at(info, 16, 4), first = (uint32_t)field_at(info, 32, 4);
    uint32_t count = (uint32_t)field_at(info, 36, 4);
    const uint64_t *handles = (const uint64_t *)(uintptr_t)field_at(info, 40, 8);
    if (stages & 0x1Fu) bind_sets(cb, 0, first, count, handles);  // vertex to fragment stages
    if (stages & 0x20u) bind_sets(cb, 1, first, count, handles);  // compute
}

static void host_bind_descriptor_sets2(void *cb, const void *info) {
    bound_sets2(cb, info);
    bind_descriptor_sets2(cb, info);
}

static void host_bind_descriptor_sets2_khr(void *cb, const void *info) {
    bound_sets2(cb, info);
    bind_descriptor_sets2_khr(cb, info);
}

// Push descriptors stay bound like a set: one that names a depth image is not followed.
static void pushed(int names_depth) {
    if (!names_depth) return;
    pthread_mutex_lock(&pass_lock);
    sampling_unknown = 1;
    pthread_mutex_unlock(&pass_lock);
}

static int writes_name_depth(uint32_t count, const void *writes) {
    pthread_mutex_lock(&pass_lock);
    uint64_t list[SET_DEPTHS];
    uint32_t named = 0;
    for (uint32_t i = 0; writes && i < count; i++) write_names_locked((const uint8_t *)writes + i * 64, list, &named);
    pthread_mutex_unlock(&pass_lock);
    return named != 0;
}

static int template_names_depth(uint64_t handle, const void *data) {
    pthread_mutex_lock(&pass_lock);
    uint64_t list[SET_DEPTHS];
    uint32_t named = 0;
    template_names_locked(handle, data, list, &named);
    pthread_mutex_unlock(&pass_lock);
    return named != 0;
}

static void host_push_set(void *cb, uint32_t point, uint64_t layout, uint32_t set, uint32_t count, const void *writes) {
    pushed(writes_name_depth(count, writes));
    push_set(cb, point, layout, set, count, writes);
}

static void host_push_set_khr(void *cb, uint32_t point, uint64_t layout, uint32_t set, uint32_t count,
                              const void *writes) {
    pushed(writes_name_depth(count, writes));
    push_set_khr(cb, point, layout, set, count, writes);
}

static void host_push_template(void *cb, uint64_t handle, uint64_t layout, uint32_t set, const void *data) {
    pushed(template_names_depth(handle, data));
    push_template(cb, handle, layout, set, data);
}

static void host_push_template_khr(void *cb, uint64_t handle, uint64_t layout, uint32_t set, const void *data) {
    pushed(template_names_depth(handle, data));
    push_template_khr(cb, handle, layout, set, data);
}

// The VkPushDescriptorSetInfo and VkPushDescriptorSetWithTemplateInfo forms, and descriptor buffers: not followed.
static void host_push_set2(void *cb, const void *info) {
    pushed(1);
    push_set2(cb, info);
}

static void host_push_set2_khr(void *cb, const void *info) {
    pushed(1);
    push_set2_khr(cb, info);
}

static void host_push_template2(void *cb, const void *info) {
    pushed(1);
    push_template2(cb, info);
}

static void host_push_template2_khr(void *cb, const void *info) {
    pushed(1);
    push_template2_khr(cb, info);
}

static void host_bind_descriptor_buffers(void *cb, uint32_t count, const void *infos) {
    pushed(1);
    bind_descriptor_buffers(cb, count, infos);
}

static void host_pipeline_barrier(void *cb, uint32_t src, uint32_t dst, uint32_t flags, uint32_t memory_count,
                                  const void *memory, uint32_t buffer_count, const void *buffers, uint32_t image_count,
                                  const struct image_barrier *barriers) {
    pthread_mutex_lock(&pass_lock);
    // VkBufferMemoryBarrier and VkMemoryBarrier: source and destination access at 16 and 20.
    if (barriers && image_count)
        note_barrier_locked(cb, BARRIER_IMAGE, barriers->image, src, barriers->src_access, dst, barriers->dst_access,
                            barriers->old_layout, barriers->new_layout);
    else if (buffers && buffer_count)
        note_barrier_locked(cb, BARRIER_BUFFER, 0, src, field_at(buffers, 16, 4), dst, field_at(buffers, 20, 4), 0, 0);
    else if (memory && memory_count)
        note_barrier_locked(cb, BARRIER_MEMORY, 0, src, field_at(memory, 16, 4), dst, field_at(memory, 20, 4), 0, 0);
    else
        note_barrier_locked(cb, BARRIER_EXECUTION, 0, src, 0, dst, 0, 0, 0);
    pthread_mutex_unlock(&pass_lock);
    for (uint32_t i = 0; barriers && i < image_count; i++)
        barrier_use(cb, barriers[i].image, barriers[i].old_layout, barriers[i].new_layout, barriers[i].dst_access);
    pipeline_barrier(cb, src, dst, flags, memory_count, memory, buffer_count, buffers, image_count, barriers);
}

static void barriers2(void *cb, const struct dependency_info *info) {
    pthread_mutex_lock(&pass_lock);
    // VkBufferMemoryBarrier2 and VkMemoryBarrier2: source stage and access at 16 and 24, destination at 32 and 40.
    const struct image_barrier2 *image = info && info->images && info->image_count ? info->images : NULL;
    const void *other = !info ? NULL : info->buffers && info->buffer_count ? info->buffers :
                                       info->memory && info->memory_count ? info->memory : NULL;
    if (image)
        note_barrier_locked(cb, BARRIER_IMAGE, image->image, image->src_stage, image->src_access, image->dst_stage,
                            image->dst_access, image->old_layout, image->new_layout);
    else if (other)
        note_barrier_locked(cb, other == info->buffers ? BARRIER_BUFFER : BARRIER_MEMORY, 0, field_at(other, 16, 8),
                            field_at(other, 24, 8), field_at(other, 32, 8), field_at(other, 40, 8), 0, 0);
    else
        note_barrier_locked(cb, BARRIER_EXECUTION, 0, 0, 0, 0, 0, 0, 0);
    pthread_mutex_unlock(&pass_lock);
    for (uint32_t i = 0; info && info->images && i < info->image_count; i++)
        barrier_use(cb, info->images[i].image, info->images[i].old_layout, info->images[i].new_layout,
                    info->images[i].dst_access);
}

static void host_pipeline_barrier2(void *cb, const struct dependency_info *info) {
    barriers2(cb, info);
    pipeline_barrier2(cb, info);
}

static void host_pipeline_barrier2_khr(void *cb, const struct dependency_info *info) {
    barriers2(cb, info);
    pipeline_barrier2_khr(cb, info);
}

// Copies, blits and resolves read their source; clears of a whole image overwrite it.
typedef void (*copy_image_function)(void *, uint64_t, uint32_t, uint64_t, uint32_t, uint32_t, const void *);
typedef void (*blit_function)(void *, uint64_t, uint32_t, uint64_t, uint32_t, uint32_t, const void *, uint32_t);
typedef void (*image_buffer_function)(void *, uint64_t, uint32_t, uint64_t, uint32_t, const void *);
typedef void (*buffer_image_function)(void *, uint64_t, uint64_t, uint32_t, uint32_t, const void *);
typedef void (*clear_function)(void *, uint64_t, uint32_t, const void *, uint32_t, const void *);
typedef void (*info2_function)(void *, const void *);
static copy_image_function copy_image, resolve_image;
static blit_function blit_image;
static image_buffer_function copy_image_to_buffer;
static buffer_image_function copy_buffer_to_image;
static clear_function clear_colour_image, clear_depth_image;
static info2_function copy_image2, blit_image2, copy_image_to_buffer2;
// VkCopyImageInfo2, VkBlitImageInfo2 and VkCopyImageToBufferInfo2 start alike: the source image, its layout, then
// the destination.
struct copy_info2 {
    uint32_t sType;
    const void *next;
    uint64_t src;
    uint32_t src_layout;
    uint64_t dst;
};

static void host_copy_image(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t dl, uint32_t n, const void *r) {
    image_use(cb, src, USE_READ, T_COPY, dst, 0);
    drawn_regions(dst, r, n, 68, 44, 0);  // VkImageCopy: dstOffset, then extent
    copy_image(cb, src, sl, dst, dl, n, r);
}

static void host_resolve_image(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t dl, uint32_t n,
                               const void *r) {
    image_use(cb, src, USE_READ, T_COPY, dst, 4);
    drawn_regions(dst, r, n, 68, 44, 0);  // VkImageResolve, as VkImageCopy
    resolve_image(cb, src, sl, dst, dl, n, r);
}

static void host_blit_image(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t dl, uint32_t n, const void *r,
                            uint32_t filter) {
    image_use(cb, src, USE_READ, T_COPY, dst, 3);
    count_blit(r, n, 80, 0);
    drawn_regions(dst, r, n, 80, 56, 1);  // VkImageBlit: dstOffsets
    blit_image(cb, src, sl, dst, dl, n, r, filter);
}

// PINGUIN_TEST_VK_ASTC_BLOCKS (below): VK_FORMAT_ASTC_4x4_UNORM_BLOCK and _SRGB_BLOCK, and R32G32B32A32_UINT.
enum { ASTC_4X4_UNORM = 157, ASTC_4X4_SRGB = 158, BLOCK_TEXELS = 107 };
static bool astc_4x4(uint32_t format);

// VkBufferImageCopy regions of an image kept as blocks (PINGUIN_TEST_VK_ASTC_BLOCKS): texels become blocks. NULL when
// the image is not one; else regions to free.
static void *block_regions(uint64_t image, uint32_t n, const void *r) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *e = image_entry(image, 0);
    bool blocks = e && astc_4x4(e->format);
    pthread_mutex_unlock(&pass_lock);
    if (!blocks || !r || !n) return NULL;
    char *copy = malloc((size_t)n * 56);
    if (!copy) return NULL;
    memcpy(copy, r, (size_t)n * 56);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t *u = (uint32_t *)(copy + (size_t)i * 56);
        u[2] = (u[2] + 3) / 4, u[3] = (u[3] + 3) / 4;    // bufferRowLength, bufferImageHeight (0 stays 0)
        u[8] = (uint32_t)((int32_t)u[8] / 4), u[9] = (uint32_t)((int32_t)u[9] / 4);  // imageOffset x, y
        u[11] = (u[11] + 3) / 4, u[12] = (u[12] + 3) / 4;  // imageExtent width, height
    }
    return copy;
}

static void host_copy_image_to_buffer(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t n, const void *r) {
    image_use(cb, src, USE_READ, T_COPY, dst, 1);
    void *blocks = block_regions(src, n, r);
    copy_image_to_buffer(cb, src, sl, dst, n, blocks ? blocks : r);
    free(blocks);
}

static void host_copy_buffer_to_image(void *cb, uint64_t src, uint64_t dst, uint32_t dl, uint32_t n, const void *r) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *image = image_entry(dst, 0);
    if (image) trace_add(T_COPY, (uint64_t)cb, src, dst, 2, 0, 0);
    if (image && image->format == 9 && r) {
        // VkBufferImageCopy. Count base-level updates, excluding the smaller mip levels.
        for (uint32_t i = 0; i < n; i++) {
            uint32_t level, extent[2];
            const char *region = (const char *)r + (size_t)i * 56;
            memcpy(&level, region + 20, sizeof(level));
            if (level) continue;
            memcpy(extent, region + 44, sizeof(extent));
            if (extent[0] == image->width && extent[1] == image->height) r8_full++;
            else r8_partial++;
        }
    }
    note_between_locked(cb, BETWEEN_COPY);
    pthread_mutex_unlock(&pass_lock);
    void *blocks = block_regions(dst, n, r);
    copy_buffer_to_image(cb, src, dst, dl, n, blocks ? blocks : r);
    free(blocks);
}

static void host_clear_colour_image(void *cb, uint64_t image, uint32_t layout, const void *value, uint32_t n,
                                    const void *ranges) {
    image_use(cb, image, USE_OVERWRITE, T_CLEAR, 0, 0);
    clear_colour_image(cb, image, layout, value, n, ranges);
}

static void host_clear_depth_image(void *cb, uint64_t image, uint32_t layout, const void *value, uint32_t n,
                                   const void *ranges) {
    image_use(cb, image, USE_OVERWRITE, T_CLEAR, 0, 1);
    clear_depth_image(cb, image, layout, value, n, ranges);
}

static void host_copy_image2(void *cb, const void *info) {
    const struct copy_info2 *c = info;
    if (c) image_use(cb, c->src, USE_READ, T_COPY, c->dst, 0);
    copy_image2(cb, info);
}

static void host_blit_image2(void *cb, const void *info) {
    const struct copy_info2 *c = info;
    if (c) image_use(cb, c->src, USE_READ, T_COPY, c->dst, 3);
    if (c) {
        uint32_t n;
        const uint8_t *regions;
        memcpy(&n, (const uint8_t *)info + 44, 4);  // VkBlitImageInfo2: regionCount, then pRegions
        memcpy(&regions, (const uint8_t *)info + 48, sizeof(regions));
        count_blit(regions, n, 96, 16);
    }
    blit_image2(cb, info);
}

static void host_copy_image_to_buffer2(void *cb, const void *info) {
    const struct copy_info2 *c = info;
    if (c) image_use(cb, c->src, USE_READ, T_COPY, c->dst, 1);
    copy_image_to_buffer2(cb, info);
}

// Commands outside passes that touch no tracked image: only noted as what came between two passes.
typedef void (*query_copy_function)(void *, uint64_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t, uint32_t);
typedef void (*query_reset_function)(void *, uint64_t, uint32_t, uint32_t);
typedef void (*dispatch_function)(void *, uint32_t, uint32_t, uint32_t);
typedef void (*dispatch_indirect_function)(void *, uint64_t, uint64_t);
typedef void (*copy_buffer_function)(void *, uint64_t, uint64_t, uint32_t, const void *);
typedef void (*update_buffer_function)(void *, uint64_t, uint64_t, uint64_t, const void *);
typedef void (*fill_buffer_function)(void *, uint64_t, uint64_t, uint64_t, uint32_t);
static query_copy_function copy_query_results;
static query_reset_function reset_query_pool;
static dispatch_function dispatch;
static dispatch_indirect_function dispatch_indirect;
static copy_buffer_function copy_buffer;
static info2_function copy_buffer2;
static update_buffer_function update_buffer;
static fill_buffer_function fill_buffer;

static void host_copy_query_results(void *cb, uint64_t pool, uint32_t first, uint32_t count, uint64_t dst,
                                    uint64_t offset, uint64_t stride, uint32_t flags) {
    note_between(cb, BETWEEN_QUERY_COPY);
    copy_query_results(cb, pool, first, count, dst, offset, stride, flags);
}

static void host_reset_query_pool(void *cb, uint64_t pool, uint32_t first, uint32_t count) {
    note_between(cb, BETWEEN_QUERY_RESET);
    reset_query_pool(cb, pool, first, count);
}

static void host_dispatch(void *cb, uint32_t x, uint32_t y, uint32_t z) {
    sampled_by(cb, 1);
    note_between(cb, BETWEEN_COMPUTE);
    dispatch(cb, x, y, z);
}

static void host_dispatch_indirect(void *cb, uint64_t buffer, uint64_t offset) {
    sampled_by(cb, 1);
    note_between(cb, BETWEEN_COMPUTE);
    dispatch_indirect(cb, buffer, offset);
}

static void host_copy_buffer(void *cb, uint64_t src, uint64_t dst, uint32_t n, const void *regions) {
    note_between(cb, BETWEEN_COPY);
    copy_buffer(cb, src, dst, n, regions);
}

static void host_copy_buffer2(void *cb, const void *info) {
    note_between(cb, BETWEEN_COPY);
    copy_buffer2(cb, info);
}

static void host_update_buffer(void *cb, uint64_t dst, uint64_t offset, uint64_t size, const void *data) {
    note_between(cb, BETWEEN_COPY);
    update_buffer(cb, dst, offset, size, data);
}

static void host_fill_buffer(void *cb, uint64_t dst, uint64_t offset, uint64_t size, uint32_t data) {
    note_between(cb, BETWEEN_COPY);
    fill_buffer(cb, dst, offset, size, data);
}

static void *image_device_of(uint64_t image) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *e = image_entry(image, 0);
    void *dev = e ? e->device : NULL;
    pthread_mutex_unlock(&pass_lock);
    return dev;
}

static void release_cached_texture(struct image_state *e) {
    if (e && e->mtl_texture) {
        if (metal_release_texture) metal_release_texture(e->mtl_texture);
        e->mtl_texture = NULL;
    }
}

static void release_device_textures(void *device) {
    if (!device) return;
    pthread_mutex_lock(&pass_lock);
    for (size_t i = 0; i < (1u << IMAGE_BITS); i++) {
        if (images[i].device == device) {
            release_cached_texture(&images[i]);
            images[i].memory = 0;
            images[i].memory_offset = 0;
            images[i].device = NULL;
        }
    }
    pthread_mutex_unlock(&pass_lock);
}

static void *image_heap_texture(uint64_t image, uint32_t width, uint32_t height) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *e = image_entry(image, 0);
    if (!e || !e->memory) {
        pthread_mutex_unlock(&pass_lock);
        return NULL;
    }
    if (e->mtl_texture) {
        void *tex = e->mtl_texture;
        pthread_mutex_unlock(&pass_lock);
        return tex;
    }
    void *dev = e->device ? e->device : __atomic_load_n(&export_device, __ATOMIC_ACQUIRE);
    uint64_t memory = e->memory, offset = e->memory_offset;
    uint32_t format = e->format, usage = e->usage, flags = e->flags;
    uint32_t w = e->width ? e->width : width, h = e->height ? e->height : height;
    pthread_mutex_unlock(&pass_lock);
    if (!dev || !get_memory_metal_handle || !metal_heap_texture) return NULL;
    struct memory_get_metal_handle_info info = {
        .sType = VK_STYPE_MEMORY_GET_METAL_HANDLE_INFO,
        .memory = memory,
        .handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_MTLHEAP_BIT,
    };
    void *mtl_heap = NULL;
    if (get_memory_metal_handle(dev, &info, &mtl_heap) != 0 || !mtl_heap) return NULL;
    void *tex = metal_heap_texture(mtl_heap, offset, w, h, format, usage, flags);
    if (!tex) return NULL;
    pthread_mutex_lock(&pass_lock);
    e = image_entry(image, 0);
    if (e && e->memory == memory && !e->mtl_texture) {
        e->mtl_texture = tex;
    } else if (e && e->mtl_texture) {
        if (metal_release_texture) metal_release_texture(tex);
        tex = e->mtl_texture;
    } else {
        if (metal_release_texture) metal_release_texture(tex);
        tex = NULL;
    }
    pthread_mutex_unlock(&pass_lock);
    return tex;
}

// Images and views: what a pass's views name. Full VkImageCreateInfo (88 bytes) so VK_EXT_metal_objects can be
// chained onto presentable 2D BGRA8 images for Metal ICDs that support it.
struct image_create {
    uint32_t sType;
    const void *next;
    uint32_t flags, type, format, width, height, depth, levels, layers, samples, tiling, usage, sharing, queue_count;
    const uint32_t *queues;
    uint32_t initial_layout;
};
struct bind_image_memory_info {
    uint32_t sType;
    const void *next;
    uint64_t image, memory, memory_offset;
};
struct view_create {
    uint32_t sType;
    const void *next;
    uint32_t flags;
    uint64_t image;
    uint32_t type, format, red, green, blue, alpha;
};
_Static_assert(sizeof(struct image_create) == 88, "VkImageCreateInfo");
_Static_assert(sizeof(struct bind_image_memory_info) == 40, "VkBindImageMemoryInfo");
_Static_assert(sizeof(struct rendering_info) == 72 && sizeof(struct rendering_attachment) == 72, "VkRenderingInfo");
typedef int (*create_function)(void *device, const void *info, const void *allocator, uint64_t *out);
typedef void (*destroy_image_function)(void *device, uint64_t image, const void *allocator);
typedef int (*bind_image_function)(void *device, uint64_t image, uint64_t memory, uint64_t offset);
typedef int (*bind_image2_function)(void *device, uint32_t count, const void *infos);
static create_function create_image, create_image_view;
static destroy_image_function destroy_image;
static bind_image_function bind_image_memory;
static bind_image2_function bind_image_memory2, bind_image_memory2_khr;

static int host_create_image(void *device, const void *info, const void *allocator, uint64_t *out) {
    const struct image_create *c = info;
    struct image_create copy;
    struct export_metal_create_info export_ci;
    const void *use_info = info;
    if (c && astc_4x4(c->format)) {  // PINGUIN_TEST_VK_ASTC_BLOCKS: a texel of 16 bytes per block
        copy = *c;
        copy.format = BLOCK_TEXELS;
        copy.width = (c->width + 3) / 4;
        copy.height = (c->height + 3) / 4;
        use_info = &copy;
    } else if (c && is_depth_format(c->format) && (c->usage & 0x20u) && !(c->usage & 0x01u) &&
               __atomic_load_n(&want_depth, __ATOMIC_RELAXED)) {
        // VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, + TRANSFER_SRC_BIT: frame generation copies the scene's depth.
        // Only while it wants depth (pinguin_native_want_depth, from when it starts): images made otherwise are left
        // as the game made them, and not offered (host_frame_depth).
        copy = *c;
        copy.usage |= 0x01u;
        use_info = &copy;
    } else if (!image_texture && export_metal_objects && c && c->type == 1 && c->levels == 1 && c->layers == 1 &&
        (c->usage & 0x05u) == 0x05u && (c->format == 44 || c->format == 50)) {
        copy = *c;
        export_ci = (struct export_metal_create_info){
            .sType = VK_STYPE_EXPORT_METAL_OBJECT_CREATE_INFO, .next = c->next,
            .export_type = VK_EXPORT_METAL_TEXTURE_BIT,
        };
        copy.next = &export_ci;
        use_info = &copy;
    }
    int result = create_image(device, use_info, allocator, out);
    if (result || !c || !out) return result;
    pthread_mutex_lock(&pass_lock);
    struct image_state *image = image_entry(*out, 1);
    if (image) {
        release_cached_texture(image);
        *image = (struct image_state){.image = *out, .device = device, .flags = c->flags,
                                      .usage = ((const struct image_create *)use_info)->usage,
                                      .format = c->format, .width = c->width, .height = c->height,
                                      .samples = c->samples, .key = -1};
        if (is_depth_format(c->format) && (c->usage & 0x20u)) note_depth_image_locked(image);
    }
    pthread_mutex_unlock(&pass_lock);
    return result;
}

static void host_destroy_image(void *device, uint64_t image, const void *allocator) {
    if (image) {
        pthread_mutex_lock(&pass_lock);
        struct image_state *e = image_entry(image, 0);
        if (e) {
            release_cached_texture(e);
            e->memory = 0;
            e->memory_offset = 0;
            e->device = NULL;
        }
        pthread_mutex_unlock(&pass_lock);
    }
    destroy_image(device, image, allocator);
}

static void note_image_bind(uint64_t image, uint64_t memory, uint64_t offset) {
    pthread_mutex_lock(&pass_lock);
    struct image_state *e = image_entry(image, 0);
    if (e) {
        release_cached_texture(e);
        e->memory = memory;
        e->memory_offset = offset;
    }
    pthread_mutex_unlock(&pass_lock);
}

static int host_bind_image_memory(void *device, uint64_t image, uint64_t memory, uint64_t offset) {
    int result = bind_image_memory(device, image, memory, offset);
    if (!result) note_image_bind(image, memory, offset);
    return result;
}

static int host_bind_image_memory2(void *device, uint32_t count, const void *infos) {
    int result = bind_image_memory2(device, count, infos);
    if (!result && infos) {
        const struct bind_image_memory_info *b = infos;
        for (uint32_t i = 0; i < count; i++) note_image_bind(b[i].image, b[i].memory, b[i].memory_offset);
    }
    return result;
}

static int host_bind_image_memory2_khr(void *device, uint32_t count, const void *infos) {
    int result = bind_image_memory2_khr(device, count, infos);
    if (!result && infos) {
        const struct bind_image_memory_info *b = infos;
        for (uint32_t i = 0; i < count; i++) note_image_bind(b[i].image, b[i].memory, b[i].memory_offset);
    }
    return result;
}

static int host_create_image_view(void *device, const void *info, const void *allocator, uint64_t *out) {
    const struct view_create *c = info;
    char copy[80];  // VkImageViewCreateInfo
    if (c && astc_4x4(c->format)) {
        memcpy(copy, info, sizeof(copy));
        ((struct view_create *)copy)->format = BLOCK_TEXELS;
        info = copy;
    }
    int result = create_image_view(device, info, allocator, out);
    if (result || !c || !out) return result;
    if (c->format == 9 && c->alpha == 3 /* VK_COMPONENT_SWIZZLE_R */) r8_alpha_views++;
    pthread_mutex_lock(&pass_lock);
    remember_view(*out, c->image, device);
    pthread_mutex_unlock(&pass_lock);
    return result;
}

// Command buffers and passes, for the trace only.
typedef int (*begin_cb_function)(void *, const void *);
typedef int (*end_cb_function)(void *);
typedef void (*end_rendering_function)(void *);
static begin_cb_function begin_command_buffer;
static end_cb_function end_command_buffer;
static end_rendering_function end_rendering, end_rendering_khr;

static void trace_only(enum trace_kind kind, void *cb) {
    if (!__atomic_load_n(&trace_recording, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&pass_lock);
    trace_add(kind, (uint64_t)cb, 0, 0, 0, 0, 0);
    pthread_mutex_unlock(&pass_lock);
}

static int host_begin_command_buffer(void *cb, const void *info) {
    trace_only(T_BEGIN_CB, cb);
    pthread_mutex_lock(&pass_lock);
    struct drawing *d = drawing_of(cb);
    d->count = 0, d->viewport = 0;
    unbind_sets_locked(cb);
    scene_begin_locked(cb);
    pthread_mutex_unlock(&pass_lock);
    note_between(cb, BETWEEN_NEW_CB);
    return begin_command_buffer(cb, info);
}

static int host_end_command_buffer(void *cb) {
    trace_only(T_END_CB, cb);
    return end_command_buffer(cb);
}

static void *last_instance;

// ---- A dump of consecutive frames' passes (pinguin_native_dump_frames) ----
// Asked for, the frames after the next present record, after each pass, a sample of every attachment it drew into
// (level 0, layer 0; a depth and stencil attachment's two aspects apart): DUMP_POINTS texels on a grid, and while the
// budget lasts, the whole attachment, copied to memory the host reads. An attachment left out is counted by why in the
// last line (an image not known, no device, no size, multisampled, transient, a compressed format, too large, no room);
// a whole copy that a PNG cannot hold as it is (depth, stencil, floating point, 16 bits, signed) is also written raw,
// as ".png.raw" beside its PNG. At the present that ends the last of them, once the GPU is idle, frame.txt gives every
// pass of every frame in the order recorded (its attachments, formats, sizes, load and store operations, what its
// command buffer did since its last pass, and what the samples show), samples.txt the samples, and each whole copy a
// PNG. Rendering wrong where no Mac can capture it (Rocket League's car paint on KosmicKrisp) shows which pass draws it
// wrong; something that comes and goes from frame to frame (Garry's Mod's sky) shows in which frames and from which
// pass. Floating-point formats are shown through x / (1 + x); depth stretched from its least to its greatest value.
enum { DUMP_IDLE, DUMP_ARMED, DUMP_RECORDING, DUMP_FULL, DUMP_WRITING };
enum { DUMP_MAX = 192, DUMP_PASSES = 1024, DUMP_FRAMES_MAX = 16, DUMP_SAMPLES = 8192, DUMP_COLUMNS = 12, DUMP_ROWS = 8,
       DUMP_POINTS = DUMP_COLUMNS * DUMP_ROWS };
static int dump_state;
static char dump_dir[512];
static void *dump_physical, *dump_device;
static struct dump_copy {
    void *device;
    uint64_t image, buffer, memory, bytes;
    void *mapped;
    uint32_t format, width, height, frame, pass, slot, depth, load, store;
} dumps[DUMP_MAX];
// One sampled attachment of one pass; `copy` indexes dumps[] when it was copied whole too, else -1.
static struct dump_sample {
    void *cb;
    uint64_t image, offset;
    uint32_t format, width, height, frame, pass, slot, depth, load, store, before;
    int32_t copy;
    uint32_t draws;           // the draws of its pass (an indirect draw's most)
    int32_t unrolled, skipped;  // its draw commands KosmicKrisp unrolled with a compute pass or skipped; -1: not known
    char viewport[48];        // the viewports its command buffer had set at its end, or "-"
} dump_rows[DUMP_SAMPLES];
static uint32_t dump_count, dump_passes, dump_sample_count, dump_frame, dump_frames, dump_total;
static uint64_t dump_bytes;
// Where the samples go: one buffer on the first device a pass is sampled on.
static struct { void *device; uint64_t buffer, memory, used, size; uint8_t *mapped; } dump_points;
// The pass each command buffer is in, as its BeginRendering named it, with what that buffer did since its last pass.
static struct {
    void *cb;
    uint64_t views[8], depth_view, stencil_view;
    uint32_t colours, loads[10], stores[10], before, draws, width, height;  // [8] depth, [9] stencil
    uint64_t unrolled, skipped;  // KosmicKrisp's counts at the pass's start
} dump_open[32];
// KosmicKrisp's counter `stat` as it stands, not cleared (tools/kosmickrisp/patches/0025); NULL elsewhere.
static uint64_t (*kk_peek)(uint32_t stat);

// The draws KosmicKrisp unrolled with a compute pass so far (enum kk_pinguin_stat: fan, index, robust, restart and
// flat, 1 to 5), and those it skipped while their pipeline compiled (19).
static uint64_t kk_unrolled_now(void) {
    uint64_t (*peek)(uint32_t) = __atomic_load_n(&kk_peek, __ATOMIC_ACQUIRE);
    uint64_t n = 0;
    for (uint32_t stat = 1; peek && stat <= 5; stat++) n += peek(stat);
    return n;
}

static uint64_t kk_skipped_now(void) {
    uint64_t (*peek)(uint32_t) = __atomic_load_n(&kk_peek, __ATOMIC_ACQUIRE);
    return peek ? peek(19) : 0;
}

// Since the count `then`; the 10 s report clears the counters, so one below it started again from 0.
static int32_t kk_since(uint64_t now, uint64_t then) {
    if (!__atomic_load_n(&kk_peek, __ATOMIC_ACQUIRE)) return -1;
    return (int32_t)(now >= then ? now - then : now);
}
static struct { void *cb; uint32_t kinds; } dump_between[32];

int pinguin_native_dump_frames(const char *directory, unsigned frames) {
    if (!directory || strlen(directory) >= sizeof(dump_dir) || !frames) return -1;
    pthread_mutex_lock(&pass_lock);
    int r = -1;
    if (dump_state == DUMP_IDLE) {
        snprintf(dump_dir, sizeof(dump_dir), "%s", directory);
        dump_frames = frames < DUMP_FRAMES_MAX ? frames : DUMP_FRAMES_MAX;
        dump_state = DUMP_ARMED;
        r = 0;
    }
    pthread_mutex_unlock(&pass_lock);
    return r;
}

int pinguin_native_dump_frame(const char *directory) {
    return pinguin_native_dump_frames(directory, 4);
}

// What command buffer cb did outside a pass, while frames record. Caller holds pass_lock.
static void dump_note_between(void *cb, enum between_kind kind) {
    if (dump_state != DUMP_RECORDING || !cb) return;
    int slot = -1;
    for (int i = 0; i < 32 && slot < 0; i++) if (dump_between[i].cb == cb) slot = i;
    for (int i = 0; i < 32 && slot < 0; i++) if (!dump_between[i].cb) slot = i;
    if (slot < 0) return;
    dump_between[slot].cb = cb;
    dump_between[slot].kinds |= 1u << kind;
}

// Draws in the pass cb is in, while frames record: a pass that drew nothing differs from one whose draws were culled.
static void dump_note_draw(void *cb, uint32_t draws) {
    if (__atomic_load_n(&dump_state, __ATOMIC_RELAXED) != DUMP_RECORDING) return;
    pthread_mutex_lock(&pass_lock);
    for (int i = 0; i < 32; i++)
        if (dump_open[i].cb == cb) {
            dump_open[i].draws += draws;
            break;
        }
    pthread_mutex_unlock(&pass_lock);
}

// Caller holds pass_lock.
static void dump_note_pass(void *cb, const struct rendering_info *info) {
    if (dump_state != DUMP_RECORDING || !info) return;
    int slot = -1;
    for (int i = 0; i < 32 && slot < 0; i++) if (dump_open[i].cb == cb) slot = i;
    for (int i = 0; i < 32 && slot < 0; i++) if (!dump_open[i].cb) slot = i;
    if (slot < 0) return;
    memset(&dump_open[slot], 0, sizeof(dump_open[slot]));
    dump_open[slot].cb = cb;
    dump_open[slot].unrolled = kk_unrolled_now(), dump_open[slot].skipped = kk_skipped_now();
    for (int i = 0; i < 32; i++)
        if (dump_between[i].cb == cb) {
            dump_open[slot].before = dump_between[i].kinds;
            dump_between[i].cb = NULL, dump_between[i].kinds = 0;
        }
    for (uint32_t i = 0; info->color && i < info->colors && i < 8; i++) {
        dump_open[slot].views[i] = info->color[i].view;
        dump_open[slot].loads[i] = info->color[i].load;
        dump_open[slot].stores[i] = info->color[i].store;
    }
    dump_open[slot].colours = info->colors < 8 ? info->colors : 8;
    if (info->depth && info->depth->view) {
        dump_open[slot].depth_view = info->depth->view;
        dump_open[slot].loads[8] = info->depth->load;
        dump_open[slot].stores[8] = info->depth->store;
    }
    if (info->stencil && info->stencil->view) {
        dump_open[slot].stencil_view = info->stencil->view;
        dump_open[slot].loads[9] = info->stencil->load;
        dump_open[slot].stores[9] = info->stencil->store;
    }
    dump_open[slot].width = info->width, dump_open[slot].height = info->height;
}

// The bytes of one texel of `format` as a copy to a buffer gives them, for the aspect: 0 colour, 1 depth, 2 stencil; 0
// for a compressed format, or an aspect the format lacks.
static uint32_t dump_texel_bytes(uint32_t format, int aspect) {
    if (aspect == 1) {
        switch (format) {
        case 124: case 128: return 2;            // D16, D16_S8
        case 125: case 126: case 129: case 130: return 4;  // X8_D24, D32, D24_S8, D32_S8 (depth as 32 bits)
        default: return 0;
        }
    }
    if (aspect == 2) return format >= 127 && format <= 130 ? 1 : 0;  // S8, and the stencil of D16/D24/D32_S8
    if (format >= 1 && format <= 8) return format == 1 ? 1 : 2;  // R4G4, then 16-bit packed
    if (format <= 15) return 1;                                  // R8
    if (format <= 22) return 2;                                  // R8G8
    if (format <= 36) return 3;                                  // R8G8B8, B8G8R8
    if (format <= 69) return 4;                                  // RGBA8, BGRA8, A8B8G8R8, A2R10G10B10, A2B10G10R10
    if (format <= 76) return 2;                                  // R16
    if (format <= 83) return 4;                                  // R16G16
    if (format <= 90) return 6;                                  // R16G16B16
    if (format <= 97) return 8;                                  // R16G16B16A16
    if (format <= 100) return 4;                                 // R32
    if (format <= 103) return 8;                                 // R32G32
    if (format <= 106) return 12;                                // R32G32B32
    if (format <= 109) return 16;                                // R32G32B32A32
    if (format <= 121) return 8 * ((format - 110) / 3 + 1);      // R64 to R64G64B64A64
    if (format <= 123) return 4;                                 // B10G11R11_UFLOAT, E5B9G9R9
    return 0;
}

// Why an attachment of a recorded pass was not sampled, counted for the dump's last line.
enum { DUMP_SKIP_NOT_KNOWN, DUMP_SKIP_NO_DEVICE, DUMP_SKIP_NO_SIZE, DUMP_SKIP_MULTISAMPLED, DUMP_SKIP_TRANSIENT,
       DUMP_SKIP_FORMAT, DUMP_SKIP_TOO_LARGE, DUMP_SKIP_ROOM, DUMP_SKIPS };
static uint32_t dump_skips[DUMP_SKIPS], dump_skip_formats[8];
static void dump_skip(int why, uint32_t format) {
    dump_skips[why]++;
    if (why != DUMP_SKIP_FORMAT) return;
    for (int i = 0; i < 8; i++)
        if (dump_skip_formats[i] == format || !dump_skip_formats[i]) { dump_skip_formats[i] = format; return; }
}

struct vk_memory_requirements { uint64_t size, alignment; uint32_t types; };
struct vk_memory_properties { uint32_t type_count; struct { uint32_t flags, heap; } types[32]; uint32_t heap_count;
                              struct { uint64_t size; uint32_t flags, pad; } heaps[16]; };

// A buffer of `bytes` on device, bound to host-visible coherent memory and mapped; 0 when one is made.
static int dump_host_buffer(void *device, uint64_t bytes, uint64_t *buffer, uint64_t *memory, void **mapped) {
    int (*create_buffer)(void *, const void *, const void *, uint64_t *) = device_proc(device, "vkCreateBuffer");
    void (*requirements)(void *, uint64_t, struct vk_memory_requirements *) =
        device_proc(device, "vkGetBufferMemoryRequirements");
    int (*allocate)(void *, const void *, const void *, uint64_t *) = device_proc(device, "vkAllocateMemory");
    int (*bind)(void *, uint64_t, uint64_t, uint64_t) = device_proc(device, "vkBindBufferMemory");
    int (*map)(void *, uint64_t, uint64_t, uint64_t, uint32_t, void **) = device_proc(device, "vkMapMemory");
    void (*memory_properties)(void *, struct vk_memory_properties *) =
        last_instance && instance_proc ? instance_proc(last_instance, "vkGetPhysicalDeviceMemoryProperties") : NULL;
    if (!create_buffer || !requirements || !allocate || !bind || !map || !memory_properties || !dump_physical) return -1;
    struct { uint32_t sType; const void *next; uint32_t flags; uint64_t size; uint32_t usage, sharing, families;
             const uint32_t *family; } bci = {12, NULL, 0, bytes, 0x2 /* TRANSFER_DST */, 0, 0, NULL};
    *buffer = *memory = 0;
    *mapped = NULL;
    if (create_buffer(device, &bci, NULL, buffer) || !*buffer) return -1;
    struct vk_memory_requirements req;
    requirements(device, *buffer, &req);
    struct vk_memory_properties props;
    memset(&props, 0, sizeof(props));
    memory_properties(dump_physical, &props);
    uint32_t type = 32;
    for (uint32_t t = 0; t < props.type_count && t < 32 && type == 32; t++)
        if ((req.types & (1u << t)) && (props.types[t].flags & 0x6u) == 0x6u) type = t;  // host visible, coherent
    struct { uint32_t sType; const void *next; uint64_t size; uint32_t type; } mai = {5, NULL, req.size, type};
    if (type == 32 || allocate(device, &mai, NULL, memory) || bind(device, *buffer, *memory, 0) ||
        map(device, *memory, 0, ~0ull, 0, mapped) || !*mapped) {
        void (*destroy_buffer)(void *, uint64_t, const void *) = device_proc(device, "vkDestroyBuffer");
        void (*free_memory)(void *, uint64_t, const void *) = device_proc(device, "vkFreeMemory");
        if (destroy_buffer) destroy_buffer(device, *buffer, NULL);
        if (*memory && free_memory) free_memory(device, *memory, NULL);
        *buffer = *memory = 0;
        *mapped = NULL;
        return -1;
    }
    return 0;
}

static void dump_free_buffer(void *device, uint64_t buffer, uint64_t memory) {
    void (*destroy_buffer)(void *, uint64_t, const void *) = device_proc(device, "vkDestroyBuffer");
    void (*free_memory)(void *, uint64_t, const void *) = device_proc(device, "vkFreeMemory");
    if (destroy_buffer && buffer) destroy_buffer(device, buffer, NULL);
    if (free_memory && memory) free_memory(device, memory, NULL);
}

// VkBufferImageCopy.
struct dump_region { uint64_t offset; uint32_t row, height; uint32_t aspect, level, layer, layers; int32_t x, y, z;
                     uint32_t w, h, d; };

// After a pass ends in cb, while frames record: samples its attachments, and copies them whole while the budget
// lasts. Caller holds pass_lock.
static void dump_after_pass(void *cb) {
    if (dump_state != DUMP_RECORDING || !device_proc) return;
    int slot = -1;
    for (int i = 0; i < 32 && slot < 0; i++) if (dump_open[i].cb == cb) slot = i;
    if (slot < 0) return;
    uint32_t pass = dump_passes++;
    int barriered = 0;
    int32_t unrolled = kk_since(kk_unrolled_now(), dump_open[slot].unrolled);
    int32_t skipped = kk_since(kk_skipped_now(), dump_open[slot].skipped);
    char viewport[48] = "-";
    struct drawing *d = &drawings[slot_of((uint64_t)(uintptr_t)cb, 8)];
    if (d->cb == cb && d->viewport)
        snprintf(viewport, sizeof(viewport), "%d,%d,%d,%d@%.3g-%.3g", d->x0, d->y0, d->x1, d->y1, d->near, d->far);
    void (*barrier)(void *, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint32_t, const void *, uint32_t,
                    const void *) = NULL;
    for (uint32_t k = 0; k <= 9; k++) {
        uint64_t view = k < 8 ? (k < dump_open[slot].colours ? dump_open[slot].views[k] : 0)
                      : k == 8 ? dump_open[slot].depth_view : dump_open[slot].stencil_view;
        if (!view) continue;
        // depth: the aspect, 0 colour, 1 depth, 2 stencil (k 9, the same image as the depth's or one of its own)
        int depth = k < 8 ? 0 : k == 8 ? 1 : 2;
        struct image_state *image = image_entry(image_of_view(view), 0);
        if (!image) { dump_skip(DUMP_SKIP_NOT_KNOWN, 0); continue; }
        if (depth && !dump_texel_bytes(image->format, depth)) continue;  // a depth without stencil, or the reverse
        if (dump_sample_count >= DUMP_SAMPLES) { dump_skip(DUMP_SKIP_ROOM, 0); continue; }
        // The device the image was made on, else its view's; its size, else the pass's.
        void *device = image->device ? image->device : device_of_view(view);
        uint32_t width = image->width ? image->width : dump_open[slot].width;
        uint32_t height = image->height ? image->height : dump_open[slot].height;
        if (!device) { dump_skip(DUMP_SKIP_NO_DEVICE, 0); continue; }
        if (!width || !height) { dump_skip(DUMP_SKIP_NO_SIZE, 0); continue; }
        // Neither a multisampled image (no copy to a buffer) nor a transient one (memoryless on Metal: nothing to copy).
        if (image->samples > 1) { dump_skip(DUMP_SKIP_MULTISAMPLED, 0); continue; }
        if (image->usage & 0x40) { dump_skip(DUMP_SKIP_TRANSIENT, 0); continue; }
        uint32_t texel = dump_texel_bytes(image->format, depth);
        if (!texel) { dump_skip(DUMP_SKIP_FORMAT, image->format); continue; }
        if (width > 8192 || height > 8192) { dump_skip(DUMP_SKIP_TOO_LARGE, 0); continue; }
        uint32_t aspect_bit = depth == 1 ? 0x2u : depth == 2 ? 0x4u : 0x1u;
        barrier = device_proc(device, "vkCmdPipelineBarrier");
        void (*copy)(void *, uint64_t, uint32_t, uint64_t, uint32_t, const void *) =
            device_proc(device, "vkCmdCopyImageToBuffer");
        if (!barrier || !copy) continue;
        if (!dump_points.device) {
            uint64_t size = (uint64_t)DUMP_SAMPLES * DUMP_POINTS * 16;
            void *mapped = NULL;
            if (dump_host_buffer(device, size, &dump_points.buffer, &dump_points.memory, &mapped)) continue;
            dump_points.device = device, dump_points.mapped = mapped, dump_points.size = size, dump_points.used = 0;
        }
        if (device != dump_points.device || dump_points.used + DUMP_POINTS * texel > dump_points.size) {
            dump_skip(DUMP_SKIP_ROOM, 0);
            continue;
        }
        if (!barriered) {
            // The pass's writes before the copies (layouts: KosmicKrisp keeps none).
            struct { uint32_t sType; const void *next; uint32_t src, dst; } before = {46, NULL, 0x10000, 0x800};
            barrier(cb, 0x10000 /* ALL_COMMANDS */, 0x1000 /* TRANSFER */, 0, 1, &before, 0, NULL, 0, NULL);
            barriered = 1;
        }
        struct dump_region points[DUMP_POINTS];
        for (uint32_t p = 0; p < DUMP_POINTS; p++) {
            uint32_t column = p % DUMP_COLUMNS, row = p / DUMP_COLUMNS;
            points[p] = (struct dump_region){dump_points.used + (uint64_t)p * texel, 0, 0, aspect_bit, 0, 0, 1,
                                             (int32_t)((2 * column + 1) * width / (2 * DUMP_COLUMNS)),
                                             (int32_t)((2 * row + 1) * height / (2 * DUMP_ROWS)), 0, 1, 1, 1};
        }
        copy(cb, image->image, 1 /* GENERAL */, dump_points.buffer, DUMP_POINTS, points);
        struct dump_sample *s = &dump_rows[dump_sample_count++];
        *s = (struct dump_sample){cb, image->image, dump_points.used, image->format, width, height,
                                  dump_frame, pass, k, (uint32_t)depth, dump_open[slot].loads[k],
                                  dump_open[slot].stores[k], dump_open[slot].before, -1, dump_open[slot].draws,
                                  unrolled, skipped, {0}};
        memcpy(s->viewport, viewport, sizeof(viewport));
        dump_points.used += DUMP_POINTS * texel;
        dump_device = device;
        // The whole attachment, while the budget lasts.
        uint64_t bytes = (uint64_t)width * height * texel;
        if (dump_count >= DUMP_MAX || dump_bytes + bytes > (512ull << 20)) continue;
        uint64_t buffer = 0, memory = 0;
        void *mapped = NULL;
        if (dump_host_buffer(device, bytes, &buffer, &memory, &mapped)) continue;
        struct dump_region whole = {0, 0, 0, aspect_bit, 0, 0, 1, 0, 0, 0, width, height, 1};
        copy(cb, image->image, 1 /* GENERAL */, buffer, 1, &whole);
        s->copy = (int32_t)dump_count;
        dumps[dump_count++] = (struct dump_copy){device, image->image, buffer, memory, bytes, mapped, image->format,
                                                 width, height, dump_frame, pass, k, (uint32_t)depth,
                                                 dump_open[slot].loads[k], dump_open[slot].stores[k]};
        dump_bytes += bytes;
    }
    if (barriered) {
        // The copies before the host reads.
        struct { uint32_t sType; const void *next; uint32_t src, dst; } after = {46, NULL, 0x1000, 0x2000};
        barrier(cb, 0x1000, 0x4000 /* HOST */, 0, 1, &after, 0, NULL, 0, NULL);
    }
    dump_open[slot].cb = NULL;
    if (dump_passes >= DUMP_PASSES) dump_state = DUMP_FULL;  // enough for this frame: copy no more until its present
}

static uint32_t png_crc(const uint8_t *p, size_t n, uint32_t crc) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t head[8] = {n >> 24, n >> 16, n >> 8, n, (uint8_t)type[0], (uint8_t)type[1], (uint8_t)type[2], (uint8_t)type[3]};
    fwrite(head, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    uint32_t crc = png_crc(head + 4, 4, 0);
    crc = png_crc(data, n, crc);
    uint8_t tail[4] = {crc >> 24, crc >> 16, crc >> 8, crc};
    fwrite(tail, 1, 4, f);
}

// An RGBA8 picture as a PNG whose data is stored, not compressed: no library needed.
static int png_write(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    static const uint8_t magic[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    fwrite(magic, 1, 8, f);
    uint8_t ihdr[13] = {w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, 6, 0, 0, 0};
    png_chunk(f, "IHDR", ihdr, 13);
    size_t row = (size_t)w * 4 + 1, raw = row * h, blocks = (raw + 65534) / 65535;
    size_t size = 2 + raw + blocks * 5 + 4;
    uint8_t *z = malloc(size);
    if (!z) { fclose(f); return -1; }
    size_t at = 0;
    z[at++] = 0x78, z[at++] = 0x01;
    uint32_t a = 1, b = 0;
    size_t done = 0, block_left = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (size_t x = 0; x < row; x++) {
            if (!block_left) {
                block_left = raw - done < 65535 ? raw - done : 65535;
                z[at++] = done + block_left == raw ? 1 : 0;
                z[at++] = (uint8_t)block_left, z[at++] = (uint8_t)(block_left >> 8);
                z[at++] = (uint8_t)~block_left, z[at++] = (uint8_t)(~block_left >> 8);
            }
            uint8_t v = x == 0 ? 0 : rgba[(size_t)y * w * 4 + x - 1];
            z[at++] = v;
            a = (a + v) % 65521, b = (b + a) % 65521;
            done++, block_left--;
        }
    }
    uint32_t adler = b << 16 | a;
    z[at++] = adler >> 24, z[at++] = adler >> 16, z[at++] = adler >> 8, z[at++] = adler;
    png_chunk(f, "IDAT", z, (uint32_t)at);
    png_chunk(f, "IEND", NULL, 0);
    free(z);
    return fclose(f);
}

static float half_to_float(uint16_t h) {
    int exp = (h >> 10) & 0x1f, man = h & 0x3ff;
    float v = exp == 0 ? ldexpf((float)man, -24) : exp == 31 ? 65504.0f : ldexpf((float)(man | 0x400), exp - 25);
    return h & 0x8000 ? -v : v;
}

static float small_float(uint32_t bits, int mantissa) {  // B10G11R11's 10 and 11 bit floats, no sign
    uint32_t exp = bits >> mantissa, man = bits & ((1u << mantissa) - 1);
    if (!exp) return (float)man / (float)(1u << mantissa) / 16384.0f;
    if (exp == 31) return 65504.0f;
    return ldexpf(1.0f + (float)man / (float)(1u << mantissa), (int)exp - 15);
}

static uint8_t tone(float v) { v = v > 0 ? v / (1 + v) : 0; return (uint8_t)(v * 255.0f + 0.5f); }
static uint8_t unit(float v) { v = v < 0 ? 0 : v > 1 ? 1 : v; return (uint8_t)(v * 255.0f + 0.5f); }

// One texel as RGBA8: colour as shown, depth (format 124, 125, 129 or a float) as its value in *value.
static void dump_texel(uint32_t format, int depth, const uint8_t *in, uint8_t *o, float *value) {
    if (depth == 2) {  // stencil: its value, shown as grey
        if (value) *value = in[0];
        if (o) o[0] = o[1] = o[2] = in[0], o[3] = 255;
        return;
    }
    if (depth) {
        float v;
        if (format == 124 || format == 128) { uint16_t u; memcpy(&u, in, 2); v = u / 65535.0f; }
        else if (format == 129 || format == 125) { uint32_t u; memcpy(&u, in, 4); v = (u & 0xffffff) / 16777215.0f; }
        else memcpy(&v, in, 4);
        *value = v;
        return;
    }
    switch (format) {
    // R8G8B8A8 and A8B8G8R8 (packed: the same bytes in memory), UNORM or SRGB (shown as stored, sRGB as a PNG is).
    case 37: case 43: case 51: case 57: memcpy(o, in, 4); break;
    case 44: case 50: o[0] = in[2], o[1] = in[1], o[2] = in[0]; break;
    case 9: o[0] = o[1] = o[2] = in[0]; break;
    case 16: o[0] = in[0], o[1] = in[1], o[2] = 0; break;
    case 64: { uint32_t u; memcpy(&u, in, 4);
               o[0] = unit((u & 1023) / 1023.0f), o[1] = unit(((u >> 10) & 1023) / 1023.0f);
               o[2] = unit(((u >> 20) & 1023) / 1023.0f); break; }
    case 58: { uint32_t u; memcpy(&u, in, 4);  // A2R10G10B10: red in the high bits
               o[0] = unit(((u >> 20) & 1023) / 1023.0f), o[1] = unit(((u >> 10) & 1023) / 1023.0f);
               o[2] = unit((u & 1023) / 1023.0f); break; }
    case 122: { uint32_t u; memcpy(&u, in, 4);
                o[0] = tone(small_float(u & 0x7ff, 6)), o[1] = tone(small_float((u >> 11) & 0x7ff, 6));
                o[2] = tone(small_float(u >> 22, 5)); break; }
    case 76: { uint16_t u; memcpy(&u, in, 2); o[0] = o[1] = o[2] = tone(half_to_float(u)); break; }
    case 83: { uint16_t u[2]; memcpy(u, in, 4); o[0] = tone(half_to_float(u[0])), o[1] = tone(half_to_float(u[1])), o[2] = 0; break; }
    case 100: { float v; memcpy(&v, in, 4); o[0] = o[1] = o[2] = tone(v); break; }
    case 91: { uint16_t u[4]; memcpy(u, in, 8); for (int c = 0; c < 3; c++) o[c] = (uint8_t)(u[c] >> 8); break; }
    case 97: { uint16_t u[4]; memcpy(u, in, 8); for (int c = 0; c < 3; c++) o[c] = tone(half_to_float(u[c])); break; }
    case 109: { float v[4]; memcpy(v, in, 16); for (int c = 0; c < 3; c++) o[c] = tone(v[c]); break; }
    case 38: for (int c = 0; c < 3; c++) o[c] = (uint8_t)((int8_t)in[c] + 128); break;  // R8G8B8A8_SNORM: -1 dark
    case 77: o[0] = in[1], o[1] = in[3], o[2] = 0; break;                              // R16G16_UNORM: high bytes
    default: {  // the first bytes as they are; the .raw file has the texels
        uint32_t n = dump_texel_bytes(format, 0);
        for (uint32_t c = 0; c < 3; c++) o[c] = c < n ? in[c] : 0;
    }
    }
    o[3] = 255;  // alpha is often not coverage (here a blend factor); viewers would lay the picture over white
}

// A whole copy as RGBA8. A depth attachment is shown stretched from its lowest value to its highest, which go in *low
// and *high.
static void dump_convert(const struct dump_copy *d, uint8_t *out, float *low, float *high) {
    size_t n = (size_t)d->width * d->height;
    uint32_t texel = dump_texel_bytes(d->format, (int)d->depth);
    const uint8_t *in = d->mapped;
    if (d->depth == 1) {
        float lo = 1e30f, hi = -1e30f, v;
        for (size_t i = 0; i < n; i++) {
            dump_texel(d->format, 1, in + i * texel, NULL, &v);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        for (size_t i = 0; i < n; i++) {
            dump_texel(d->format, 1, in + i * texel, NULL, &v);
            uint8_t g = unit(hi > lo ? (v - lo) / (hi - lo) : 0);
            out[i * 4] = out[i * 4 + 1] = out[i * 4 + 2] = g, out[i * 4 + 3] = 255;
        }
        *low = lo, *high = hi;
        return;
    }
    for (size_t i = 0; i < n; i++) dump_texel(d->format, (int)d->depth, in + i * texel, out + i * 4, NULL);
}

// Whether a PNG holds a copy of this format as it is: 8-bit RGBA, BGRA or R; anything else is also written raw.
static int dump_png_exact(const struct dump_copy *d) {
    if (d->depth) return 0;
    switch (d->format) {
    case 9: case 37: case 43: case 44: case 50: case 51: case 57: return 1;
    default: return 0;
    }
}

// The letters of what a command buffer did before a pass: n(ew command buffer), q(uery results copied), r(eset of
// queries), b(lit), c(opy or buffer update), l (clear), d(ispatch), m(emory barrier); "-" for nothing.
static void dump_before(uint32_t kinds, char out[BETWEEN_KINDS + 1]) {
    static const char letters[BETWEEN_KINDS] = {'n', 'q', 'r', 'b', 'c', 'l', 'd', 'm'};
    int n = 0;
    for (int k = 0; k < BETWEEN_KINDS; k++) if (kinds >> k & 1) out[n++] = letters[k];
    if (!n) out[n++] = '-';
    out[n] = 0;
}

// At a present: arms the recording of the frames that follow, moves to the next one, or writes them all.
static void dump_boundary(void) {
    if (!__atomic_load_n(&dump_state, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&pass_lock);
    if (dump_state == DUMP_ARMED) {
        dump_state = DUMP_RECORDING;
        dump_count = dump_passes = dump_sample_count = dump_frame = dump_total = 0;
        dump_bytes = 0;
        memset(dump_open, 0, sizeof(dump_open));
        memset(dump_between, 0, sizeof(dump_between));
        memset(&dump_points, 0, sizeof(dump_points));
        memset(dump_skips, 0, sizeof(dump_skips));
        memset(dump_skip_formats, 0, sizeof(dump_skip_formats));
        dump_device = NULL;
        pthread_mutex_unlock(&pass_lock);
        return;
    }
    if (dump_state != DUMP_RECORDING && dump_state != DUMP_FULL) { pthread_mutex_unlock(&pass_lock); return; }
    dump_total += dump_passes;
    if (dump_frame + 1 < dump_frames) {
        dump_frame++;
        dump_passes = 0;
        dump_state = DUMP_RECORDING;
        pthread_mutex_unlock(&pass_lock);
        return;
    }
    dump_state = DUMP_WRITING;  // no new copies
    uint32_t count = dump_count, sampled = dump_sample_count, frames = dump_frames, passes_seen = dump_total;
    pthread_mutex_unlock(&pass_lock);
    if (dump_device && device_proc) {
        int (*wait_idle)(void *) = device_proc(dump_device, "vkDeviceWaitIdle");
        if (wait_idle) wait_idle(dump_device);
    }
    char path[700];
    uint32_t written = 0;
    static float lows[DUMP_MAX], highs[DUMP_MAX];
    static char names[DUMP_MAX][64];
    for (uint32_t i = 0; i < count; i++) {
        struct dump_copy *d = &dumps[i];
        uint8_t *rgba = malloc((size_t)d->width * d->height * 4);
        lows[i] = highs[i] = 0;
        snprintf(names[i], sizeof(names[i]), "f%u-pass%03u-%s%u.png", d->frame, d->pass,
                 d->depth == 1 ? "depth" : d->depth == 2 ? "stencil" : "colour", d->depth ? 0 : d->slot);
        snprintf(path, sizeof(path), "%s/%s", dump_dir, names[i]);
        if (rgba) {
            dump_convert(d, rgba, &lows[i], &highs[i]);
            if (!png_write(path, rgba, d->width, d->height)) written++;
            free(rgba);
        }
        if (!dump_png_exact(d)) {
            // The texels as the GPU holds them, beside the PNG ("....png.raw"): format, width and height in frame.txt.
            snprintf(path, sizeof(path), "%s/%s.raw", dump_dir, names[i]);
            FILE *raw = fopen(path, "wb");
            if (raw) {
                fwrite(d->mapped, 1, (size_t)d->bytes, raw);
                fclose(raw);
            }
        }
        dump_free_buffer(d->device, d->buffer, d->memory);
    }
    snprintf(path, sizeof(path), "%s/frame.txt", dump_dir);
    FILE *index = fopen(path, "w");
    snprintf(path, sizeof(path), "%s/samples.txt", dump_dir);
    FILE *points = fopen(path, "w");
    // For depth, its lowest and highest values as they are (the PNG is stretched between them; without a whole copy,
    // the samples'): what a pass cleared to and what it wrote, such as a sky drawn at the far plane. top and bottom:
    // the samples' mean in the upper and lower half (colour as RRGGBB, depth as a value); top-black: how many of the
    // upper half's colour samples are black.
    if (index)
        fprintf(index, "frame pass slot image format width height load store before cb file depth-min depth-max top "
                       "bottom top-black draws unrolled skipped viewport\n");
    if (points) fprintf(points, "frame pass slot then %u samples, %u rows of %u from the top left: RRGGBB or depth\n",
                        DUMP_POINTS, DUMP_ROWS, DUMP_COLUMNS);
    for (uint32_t i = 0; i < sampled; i++) {
        const struct dump_sample *s = &dump_rows[i];
        uint32_t texel = dump_texel_bytes(s->format, (int)s->depth);
        const uint8_t *in = dump_points.mapped + s->offset;
        double sum[2][3] = {{0}}, depth_sum[2] = {0};
        float low = 1e30f, high = -1e30f;
        uint32_t black = 0;
        if (points)
            fprintf(points, "%u %u %s%u", s->frame, s->pass,
                    s->depth == 1 ? "depth" : s->depth == 2 ? "stencil" : "colour", s->depth ? 0 : s->slot);
        for (uint32_t p = 0; p < DUMP_POINTS; p++) {
            uint8_t o[4] = {0, 0, 0, 255};
            float v = 0;
            int lower = p / DUMP_COLUMNS >= DUMP_ROWS / 2;
            dump_texel(s->format, (int)s->depth, in + (size_t)p * texel, o, &v);
            if (s->depth == 1) {
                depth_sum[lower] += v;
                if (v < low) low = v;
                if (v > high) high = v;
                if (points) fprintf(points, " %.5f", v);
            } else {
                for (int c = 0; c < 3; c++) sum[lower][c] += o[c];
                if (!lower && o[0] < 16 && o[1] < 16 && o[2] < 16) black++;
                if (points) fprintf(points, " %02x%02x%02x", o[0], o[1], o[2]);
            }
        }
        if (points) fputc('\n', points);
        if (!index) continue;
        const double half = DUMP_POINTS / 2;
        char before[BETWEEN_KINDS + 1], top[16], bottom[16], dark[16];
        dump_before(s->before, before);
        if (s->depth == 1) {
            snprintf(top, sizeof(top), "%.4f", depth_sum[0] / half);
            snprintf(bottom, sizeof(bottom), "%.4f", depth_sum[1] / half);
            snprintf(dark, sizeof(dark), "-");
        } else {
            snprintf(top, sizeof(top), "%02x%02x%02x", (unsigned)(sum[0][0] / half + 0.5), (unsigned)(sum[0][1] / half + 0.5),
                     (unsigned)(sum[0][2] / half + 0.5));
            snprintf(bottom, sizeof(bottom), "%02x%02x%02x", (unsigned)(sum[1][0] / half + 0.5),
                     (unsigned)(sum[1][1] / half + 0.5), (unsigned)(sum[1][2] / half + 0.5));
            snprintf(dark, sizeof(dark), "%u", black);
        }
        if (s->copy >= 0 && s->depth == 1) low = lows[s->copy], high = highs[s->copy];
        char unrolled[12] = "-", skipped[12] = "-";
        if (s->unrolled >= 0) snprintf(unrolled, sizeof(unrolled), "%d", s->unrolled);
        if (s->skipped >= 0) snprintf(skipped, sizeof(skipped), "%d", s->skipped);
        fprintf(index, "%u %u %s%u 0x%llx %u %u %u %u %u %s %p %s %.9g %.9g %s %s %s %u %s %s %s\n", s->frame, s->pass,
                s->depth == 1 ? "depth" : s->depth == 2 ? "stencil" : "colour", s->depth ? 0 : s->slot,
                (unsigned long long)s->image, s->format, s->width, s->height, s->load, s->store, before, s->cb,
                s->copy >= 0 ? names[s->copy] : "-", s->depth == 1 ? low : 0.0, s->depth == 1 ? high : 0.0, top,
                bottom, dark, s->draws, unrolled, skipped,
                s->viewport);
    }
    if (index) fclose(index);
    if (points) fclose(points);
    if (dump_points.device) dump_free_buffer(dump_points.device, dump_points.buffer, dump_points.memory);
    char formats[64] = "";
    for (int i = 0, n = 0; i < 8 && dump_skip_formats[i]; i++)
        n += snprintf(formats + n, sizeof(formats) - (size_t)n, "%s%u", i ? " " : "", dump_skip_formats[i]);
    fprintf(stderr,
            "vulkan: frame dump: %u passes in %u frames, %u of %u attachments written, %u sampled; not sampled: image "
            "not known %u, no device %u, no size %u, multisampled %u, transient %u, format %u%s%s%s, too large %u, no "
            "room %u; to %s\n",
            passes_seen, frames, written, count, sampled, dump_skips[DUMP_SKIP_NOT_KNOWN],
            dump_skips[DUMP_SKIP_NO_DEVICE], dump_skips[DUMP_SKIP_NO_SIZE], dump_skips[DUMP_SKIP_MULTISAMPLED],
            dump_skips[DUMP_SKIP_TRANSIENT], dump_skips[DUMP_SKIP_FORMAT], formats[0] ? " (" : "", formats,
            formats[0] ? ")" : "", dump_skips[DUMP_SKIP_TOO_LARGE], dump_skips[DUMP_SKIP_ROOM], dump_dir);
    pthread_mutex_lock(&pass_lock);
    dump_state = DUMP_IDLE;
    pthread_mutex_unlock(&pass_lock);
}

static void host_end_rendering(void *cb) {
    trace_only(T_END_PASS, cb);
    pthread_mutex_lock(&pass_lock);
    drawing_ends(cb);
    pthread_mutex_unlock(&pass_lock);
    end_rendering(cb);
    note_pass_end(cb);
    if (__atomic_load_n(&dump_state, __ATOMIC_RELAXED) == DUMP_RECORDING) {
        pthread_mutex_lock(&pass_lock);
        dump_after_pass(cb);
        pthread_mutex_unlock(&pass_lock);
    }
}

static void host_end_rendering_khr(void *cb) {
    trace_only(T_END_PASS, cb);
    pthread_mutex_lock(&pass_lock);
    drawing_ends(cb);
    pthread_mutex_unlock(&pass_lock);
    end_rendering_khr(cb);
    note_pass_end(cb);
    if (__atomic_load_n(&dump_state, __ATOMIC_RELAXED) == DUMP_RECORDING) {
        pthread_mutex_lock(&pass_lock);
        dump_after_pass(cb);
        pthread_mutex_unlock(&pass_lock);
    }
}

// VkSubmitInfo and VkSubmitInfo2 with VkCommandBufferSubmitInfo, as far as needed: the trace's submits.
struct submit_info {
    uint32_t sType;
    const void *next;
    uint32_t waits;
    const void *wait_semaphores, *wait_stages;
    uint32_t count;
    void *const *command_buffers;
    uint32_t signals;
    const void *signal_semaphores;
};
struct submit_info2 {
    uint32_t sType;
    const void *next;
    uint32_t flags, waits;
    const void *wait_infos;
    uint32_t count;
    const struct { uint32_t sType; const void *next; void *command_buffer; uint32_t mask; } *command_buffers;
    uint32_t signals;
    const void *signal_infos;
};
_Static_assert(sizeof(struct submit_info) == 72 && sizeof(struct submit_info2) == 64, "VkSubmitInfo, VkSubmitInfo2");

static void trace_submit(void *queue, uint32_t count, const void *infos, int version2) {
    if (!__atomic_load_n(&trace_recording, __ATOMIC_RELAXED) || !infos) return;
    uint64_t first = 0, last = 0;
    uint32_t buffers = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t n = version2 ? ((const struct submit_info2 *)infos)[i].count : ((const struct submit_info *)infos)[i].count;
        for (uint32_t j = 0; j < n; j++) {
            uint64_t cb = version2 ? (uint64_t)((const struct submit_info2 *)infos)[i].command_buffers[j].command_buffer
                                   : (uint64_t)((const struct submit_info *)infos)[i].command_buffers[j];
            if (!first) first = cb;
            last = cb;
            buffers++;
        }
    }
    pthread_mutex_lock(&pass_lock);
    trace_add(T_SUBMIT, (uint64_t)queue, first, last, buffers, count, 0);
    pthread_mutex_unlock(&pass_lock);
}

// The command buffers submitted count their draws on the depth images they drew into (scene_cbs), in the order their
// frames are presented after: host_frame_depth then finds the frame's own. No lock: a command buffer is not recorded
// while it is submitted.
static void scene_submitted(uint32_t count, const void *infos, int version2) {
    if (!infos) return;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t n = version2 ? ((const struct submit_info2 *)infos)[i].count
                              : ((const struct submit_info *)infos)[i].count;
        for (uint32_t j = 0; j < n; j++) {
            void *cb = version2 ? ((const struct submit_info2 *)infos)[i].command_buffers[j].command_buffer
                                : ((const struct submit_info *)infos)[i].command_buffers[j];
            struct scene_cb *s = scene_cb_of(cb);
            if (!s) continue;
            scene_cb_count(s);
            atomic_store_explicit(&s->submitted, true, memory_order_relaxed);
        }
    }
}

// PINGUIN_TEST_VK_NO_BC=1: the device says it takes no BC texture, as Apple's A16 GPU does, so that the PC's tests run
// Mesa's path for such a GPU (zink then has no S3TC) on lavapipe. Features, format features and image formats.
typedef void (*features_function)(void *, void *);
typedef void (*format_properties_function)(void *, uint32_t, void *);
typedef int (*image_format_function)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void *);
typedef int (*image_format2_function)(void *, const void *, void *);
static features_function get_features, get_features2, get_features2_khr;
static format_properties_function get_format_properties, get_format_properties2, get_format_properties2_khr;
static image_format_function get_image_format;
static image_format2_function get_image_format2, get_image_format2_khr;

static bool hide_bc(void) {
    static int hide = -1;
    if (hide < 0) hide = getenv("PINGUIN_TEST_VK_NO_BC") && strcmp(getenv("PINGUIN_TEST_VK_NO_BC"), "0");
    return hide;
}

static bool bc_format(uint32_t format) {
    return format >= 131 && format <= 146;  // VK_FORMAT_BC1_RGB_UNORM_BLOCK to VK_FORMAT_BC7_SRGB_BLOCK
}

// PINGUIN_TEST_VK_ASTC_BLOCKS=1, for lavapipe, which takes no ASTC: the device says it takes ASTC 4x4 and keeps each
// such image as one of a 16-byte texel per block (R32G32B32A32_UINT), copies scaled to blocks. Its memory and the
// bytes copied in and out are those of ASTC; sampling it gives no picture. Images whose levels round to blocks
// differently (sides that are not powers of 2) are not handled.

static bool astc_blocks(void) {
    static int on = -1;
    if (on < 0) on = getenv("PINGUIN_TEST_VK_ASTC_BLOCKS") && strcmp(getenv("PINGUIN_TEST_VK_ASTC_BLOCKS"), "0");
    return on;
}

static bool astc_4x4(uint32_t format) {
    return astc_blocks() && (format == ASTC_4X4_UNORM || format == ASTC_4X4_SRGB);
}

// What a GPU says of ASTC 4x4: sampled, filtered, a blit source, copied in and out.
#define ASTC_FEATURES 0xD401u

// textureCompressionETC2, _ASTC_LDR and _BC are 20, 21 and 22 of VkPhysicalDeviceFeatures.
static void test_features(uint32_t *f) {
    if (hide_bc()) f[22] = 0;
    if (astc_blocks()) f[21] = 1;
}

static void host_get_features(void *physical, void *features) {
    get_features(physical, features);
    test_features(features);
}

// VkPhysicalDeviceFeatures2: sType, pNext, then VkPhysicalDeviceFeatures.
static void host_get_features2(void *physical, void *features) {
    get_features2(physical, features);
    test_features((uint32_t *)((char *)features + 16));
}

static void host_get_features2_khr(void *physical, void *features) {
    get_features2_khr(physical, features);
    test_features((uint32_t *)((char *)features + 16));
}

static void host_get_format_properties(void *physical, uint32_t format, void *properties) {
    get_format_properties(physical, format, properties);
    if (hide_bc() && bc_format(format)) memset(properties, 0, 12);
    if (astc_4x4(format)) {
        uint32_t *p = properties;
        p[0] = 0, p[1] = ASTC_FEATURES, p[2] = 0;  // linear, optimal tiling, buffers
    }
}

// VkFormatProperties2 holds VkFormatProperties after sType and pNext; a VkFormatProperties3 in its chain holds three
// 64-bit feature masks there too.
static void clear_format_properties2(uint32_t format, void *properties) {
    bool bc = hide_bc() && bc_format(format), astc = astc_4x4(format);
    if (!bc && !astc) return;
    uint32_t *p = (uint32_t *)((char *)properties + 16);
    p[0] = 0, p[1] = astc ? ASTC_FEATURES : 0, p[2] = 0;
    for (char *next = *(char **)((char *)properties + 8); next; next = *(char **)(next + 8))
        if (*(uint32_t *)next == 1000360000) {  // VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3
            uint64_t *q = (uint64_t *)(next + 16);
            q[0] = 0, q[1] = astc ? ASTC_FEATURES : 0, q[2] = 0;
        }
}

static void host_get_format_properties2(void *physical, uint32_t format, void *properties) {
    get_format_properties2(physical, format, properties);
    clear_format_properties2(format, properties);
}

static void host_get_format_properties2_khr(void *physical, uint32_t format, void *properties) {
    get_format_properties2_khr(physical, format, properties);
    clear_format_properties2(format, properties);
}

static int host_get_image_format(void *physical, uint32_t format, uint32_t type, uint32_t tiling, uint32_t usage,
                                 uint32_t flags, void *properties) {
    if (hide_bc() && bc_format(format)) return -11;  // VK_ERROR_FORMAT_NOT_SUPPORTED
    if (astc_4x4(format)) format = BLOCK_TEXELS;
    return get_image_format(physical, format, type, tiling, usage, flags, properties);
}

// VkPhysicalDeviceImageFormatInfo2: sType, pNext, then the format.
static int image_format2(image_format2_function query, void *physical, const void *info, void *properties) {
    uint32_t format = *(const uint32_t *)((const char *)info + 16);
    if (hide_bc() && bc_format(format)) return -11;
    if (!astc_4x4(format)) return query(physical, info, properties);
    char copy[48];  // VkPhysicalDeviceImageFormatInfo2 is 40 bytes
    memcpy(copy, info, 40);
    *(uint32_t *)(copy + 16) = BLOCK_TEXELS;
    return query(physical, copy, properties);
}

static int host_get_image_format2(void *physical, const void *info, void *properties) {
    return image_format2(get_image_format2, physical, info, properties);
}

static int host_get_image_format2_khr(void *physical, const void *info, void *properties) {
    return image_format2(get_image_format2_khr, physical, info, properties);
}

// `function` itself, or for a queue submission the one that waits at the gate before calling it, or for the start of
// a dynamic render pass, a barrier, a copy, a clear or an image or view creation the one that follows stores.
static int host_create_device(void *physical, const void *info, const void *allocator, void **device);

static void *gated(const char *name, void *function) {
    if (!function) return NULL;
    if (!strcmp(name, "vkCreateDevice")) return create_device = (int (*)(void *, const void *, const void *, void **))function, (void *)host_create_device;
    if (!strcmp(name, "vkQueueSubmit")) return submit = (submit_function)function, (void *)host_submit;
    if (!strcmp(name, "vkQueueSubmit2")) return submit2 = (submit_function)function, (void *)host_submit2;
    if (!strcmp(name, "vkQueueSubmit2KHR")) return submit2_khr = (submit_function)function, (void *)host_submit2_khr;
#define WRAP(vk_name, pointer, type, wrapper) \
    if (!strcmp(name, vk_name)) return pointer = (type)function, (void *)wrapper
    WRAP("vkCmdBeginRendering", begin_rendering, rendering_function, host_begin_rendering);
    WRAP("vkCmdBeginRenderingKHR", begin_rendering_khr, rendering_function, host_begin_rendering_khr);
    WRAP("vkCmdEndRendering", end_rendering, end_rendering_function, host_end_rendering);
    WRAP("vkCmdEndRenderingKHR", end_rendering_khr, end_rendering_function, host_end_rendering_khr);
    WRAP("vkBeginCommandBuffer", begin_command_buffer, begin_cb_function, host_begin_command_buffer);
    WRAP("vkEndCommandBuffer", end_command_buffer, end_cb_function, host_end_command_buffer);
    WRAP("vkCmdPipelineBarrier", pipeline_barrier, barrier_function, host_pipeline_barrier);
    WRAP("vkCmdPipelineBarrier2", pipeline_barrier2, barrier2_function, host_pipeline_barrier2);
    WRAP("vkCmdPipelineBarrier2KHR", pipeline_barrier2_khr, barrier2_function, host_pipeline_barrier2_khr);
    WRAP("vkCmdCopyImage", copy_image, copy_image_function, host_copy_image);
    WRAP("vkCmdResolveImage", resolve_image, copy_image_function, host_resolve_image);
    WRAP("vkCmdBlitImage", blit_image, blit_function, host_blit_image);
    WRAP("vkCmdSetViewport", set_viewport, viewport_function, host_set_viewport);
    WRAP("vkCmdSetDepthWriteEnable", set_depth_write, depth_write_function, host_set_depth_write);
    WRAP("vkCmdSetDepthWriteEnableEXT", set_depth_write_ext, depth_write_function, host_set_depth_write_ext);
    WRAP("vkCmdSetStencilTestEnable", set_stencil_test, depth_write_function, host_set_stencil_test);
    WRAP("vkCmdSetStencilTestEnableEXT", set_stencil_test_ext, depth_write_function, host_set_stencil_test_ext);
    WRAP("vkCmdSetStencilOp", set_stencil_op, stencil_op_function, host_set_stencil_op);
    WRAP("vkCmdSetStencilOpEXT", set_stencil_op_ext, stencil_op_function, host_set_stencil_op_ext);
    WRAP("vkCmdSetStencilWriteMask", set_stencil_write_mask, stencil_mask_function, host_set_stencil_write_mask);
    WRAP("vkCmdClearAttachments", clear_attachments, clear_attachments_function, host_clear_attachments);
    WRAP("vkCmdDraw", draw, draw_function, host_draw);
    WRAP("vkCmdDrawIndexed", draw_indexed, draw_indexed_function, host_draw_indexed);
    WRAP("vkCmdDrawIndirect", draw_indirect, draw_indirect_function, host_draw_indirect);
    WRAP("vkCmdDrawIndexedIndirect", draw_indexed_indirect, draw_indirect_function, host_draw_indexed_indirect);
    WRAP("vkCmdDrawIndirectCount", draw_indirect_count, draw_count_function, host_draw_indirect_count);
    WRAP("vkCmdDrawIndexedIndirectCount", draw_indexed_indirect_count, draw_count_function,
         host_draw_indexed_indirect_count);
    WRAP("vkCmdDrawMultiEXT", draw_multi, draw_multi_function, host_draw_multi);
    WRAP("vkCmdDrawMultiIndexedEXT", draw_multi_indexed, draw_multi_indexed_function, host_draw_multi_indexed);
    WRAP("vkCmdSetViewportWithCount", set_viewport_with_count, viewport_count_function, host_set_viewport_with_count);
    WRAP("vkCmdSetViewportWithCountEXT", set_viewport_with_count_ext, viewport_count_function,
         host_set_viewport_with_count_ext);
    WRAP("vkCmdCopyImageToBuffer", copy_image_to_buffer, image_buffer_function, host_copy_image_to_buffer);
    WRAP("vkCmdCopyBufferToImage", copy_buffer_to_image, buffer_image_function, host_copy_buffer_to_image);
    WRAP("vkCmdClearColorImage", clear_colour_image, clear_function, host_clear_colour_image);
    WRAP("vkCmdClearDepthStencilImage", clear_depth_image, clear_function, host_clear_depth_image);
    WRAP("vkCmdCopyImage2", copy_image2, info2_function, host_copy_image2);
    WRAP("vkCmdBlitImage2", blit_image2, info2_function, host_blit_image2);
    WRAP("vkCmdCopyImageToBuffer2", copy_image_to_buffer2, info2_function, host_copy_image_to_buffer2);
    WRAP("vkCmdCopyQueryPoolResults", copy_query_results, query_copy_function, host_copy_query_results);
    WRAP("vkCmdResetQueryPool", reset_query_pool, query_reset_function, host_reset_query_pool);
    WRAP("vkCmdDispatch", dispatch, dispatch_function, host_dispatch);
    WRAP("vkCmdDispatchIndirect", dispatch_indirect, dispatch_indirect_function, host_dispatch_indirect);
    WRAP("vkCmdCopyBuffer", copy_buffer, copy_buffer_function, host_copy_buffer);
    WRAP("vkCmdCopyBuffer2", copy_buffer2, info2_function, host_copy_buffer2);
    WRAP("vkCmdUpdateBuffer", update_buffer, update_buffer_function, host_update_buffer);
    WRAP("vkCmdFillBuffer", fill_buffer, fill_buffer_function, host_fill_buffer);
    WRAP("vkCreateImage", create_image, create_function, host_create_image);
    WRAP("vkDestroyImage", destroy_image, destroy_image_function, host_destroy_image);
    WRAP("vkBindImageMemory", bind_image_memory, bind_image_function, host_bind_image_memory);
    WRAP("vkBindImageMemory2", bind_image_memory2, bind_image2_function, host_bind_image_memory2);
    WRAP("vkBindImageMemory2KHR", bind_image_memory2_khr, bind_image2_function, host_bind_image_memory2_khr);
    WRAP("vkCreateImageView", create_image_view, create_function, host_create_image_view);
    WRAP("vkCreateDescriptorUpdateTemplate", create_template, template_function, host_create_template);
    WRAP("vkCreateDescriptorUpdateTemplateKHR", create_template_khr, template_function, host_create_template_khr);
    WRAP("vkUpdateDescriptorSetWithTemplate", update_with_template, update_template_function,
         host_update_with_template);
    WRAP("vkUpdateDescriptorSetWithTemplateKHR", update_with_template_khr, update_template_function,
         host_update_with_template_khr);
    WRAP("vkUpdateDescriptorSets", update_sets, update_sets_function, host_update_sets);
    WRAP("vkCmdBindDescriptorSets", bind_descriptor_sets, bind_sets_function, host_bind_descriptor_sets);
    WRAP("vkCmdBindDescriptorSets2", bind_descriptor_sets2, bind_sets2_function, host_bind_descriptor_sets2);
    WRAP("vkCmdBindDescriptorSets2KHR", bind_descriptor_sets2_khr, bind_sets2_function, host_bind_descriptor_sets2_khr);
    WRAP("vkCmdPushDescriptorSet", push_set, push_set_function, host_push_set);
    WRAP("vkCmdPushDescriptorSetKHR", push_set_khr, push_set_function, host_push_set_khr);
    WRAP("vkCmdPushDescriptorSetWithTemplate", push_template, push_template_function, host_push_template);
    WRAP("vkCmdPushDescriptorSetWithTemplateKHR", push_template_khr, push_template_function, host_push_template_khr);
    WRAP("vkCmdPushDescriptorSet2", push_set2, push_info_function, host_push_set2);
    WRAP("vkCmdPushDescriptorSet2KHR", push_set2_khr, push_info_function, host_push_set2_khr);
    WRAP("vkCmdPushDescriptorSetWithTemplate2", push_template2, push_info_function, host_push_template2);
    WRAP("vkCmdPushDescriptorSetWithTemplate2KHR", push_template2_khr, push_info_function, host_push_template2_khr);
    WRAP("vkCmdBindDescriptorBuffersEXT", bind_descriptor_buffers, bind_buffers_function, host_bind_descriptor_buffers);
    if (hide_bc() || astc_blocks()) {
        WRAP("vkGetPhysicalDeviceFeatures", get_features, features_function, host_get_features);
        WRAP("vkGetPhysicalDeviceFeatures2", get_features2, features_function, host_get_features2);
        WRAP("vkGetPhysicalDeviceFeatures2KHR", get_features2_khr, features_function, host_get_features2_khr);
        WRAP("vkGetPhysicalDeviceFormatProperties", get_format_properties, format_properties_function,
             host_get_format_properties);
        WRAP("vkGetPhysicalDeviceFormatProperties2", get_format_properties2, format_properties_function,
             host_get_format_properties2);
        WRAP("vkGetPhysicalDeviceFormatProperties2KHR", get_format_properties2_khr, format_properties_function,
             host_get_format_properties2_khr);
        WRAP("vkGetPhysicalDeviceImageFormatProperties", get_image_format, image_format_function,
             host_get_image_format);
        WRAP("vkGetPhysicalDeviceImageFormatProperties2", get_image_format2, image_format2_function,
             host_get_image_format2);
        WRAP("vkGetPhysicalDeviceImageFormatProperties2KHR", get_image_format2_khr, image_format2_function,
             host_get_image_format2_khr);
    }
#undef WRAP
    return function;
}

void pinguin_vk_set_pass_options(int trace_passes, int predict_depth_stores) {
    pthread_mutex_lock(&pass_lock);
    trace_armed = trace_passes;
    trace_recording = 0;
    trace_used = trace_shown = trace_reports = 0;
    predict_depth = predict_depth_stores;
    predict_active = 1;
    memset(keys, 0, sizeof(keys));
    memset(&store_uses, 0, sizeof(store_uses));
    pthread_mutex_unlock(&pass_lock);
}

void pinguin_vk_store_report(char *out, size_t cap, double seconds) {
    out[0] = 0;
    if (seconds <= 0) return;
    pthread_mutex_lock(&pass_lock);
    typeof(store_uses) u = store_uses;
    memset(&store_uses, 0, sizeof(store_uses));
    trace_reports++;
    int predicted = predict_active && !keep_depth_stores(), unknown = sampling_unknown;
    if (predict_depth) predict_active = trace_reports % 2;
    if (trace_armed && (trace_reports == 7 || trace_reports == 11) && !trace_recording && trace_shown >= trace_used)
        trace_used = trace_shown = 0, trace_recording = 1;
    pthread_mutex_unlock(&pass_lock);
    double s = seconds * 1e6;
    snprintf(out, cap,
             "stores, Mpx/s, by next use: colour loaded %.0f, read %.0f, shown %.0f, overwritten %.0f; depth loaded "
             "%.0f, read %.0f, overwritten %.0f; prediction %s, predicted away %.0f, %llu wrong; loaded after a "
             "DONT_CARE store: colour %.0f, depth %.0f, stencil %.0f; %llu untracked",
             u.area[COLOUR][USE_LOAD] / s, u.area[COLOUR][USE_READ] / s, u.area[COLOUR][USE_PRESENT] / s,
             u.area[COLOUR][USE_OVERWRITE] / s, u.area[DEPTH][USE_LOAD] / s,
             (u.area[DEPTH][USE_READ] + u.area[DEPTH][USE_PRESENT]) / s, u.area[DEPTH][USE_OVERWRITE] / s,
             unknown ? "stopped (descriptors not followed)" : predicted ? "on" : "off", u.dropped / s,
             (unsigned long long)u.wrong, u.lost[0] / s, u.lost[1] / s, u.lost[2] / s,
             (unsigned long long)untracked);
}

int pinguin_vk_pass_trace_line(char *out, size_t cap) {
    static const char *names[] = {"begin", "end", "pass", "endpass", "copy", "clear", "barrier", "submit", "present"};
    pthread_mutex_lock(&pass_lock);
    int more = !trace_recording && trace_shown < trace_used;
    if (more) {
        const struct trace_event *e = &trace[trace_shown];
        uint64_t from = trace[0].ns;
        size_t n = (size_t)snprintf(out, cap, "pass trace %u %.3f ms %s cb %llx a %llx b %llx x %x y %u z %x",
                                    trace_shown, (e->ns - from) / 1e6, names[e->kind], (unsigned long long)e->cb,
                                    (unsigned long long)e->a, (unsigned long long)e->b, e->x, e->y, e->z);
        // The images a pass, copy or clear names, the first time: usage, format and size.
        for (int k = 0; k < 2 && n + 80 < cap && e->kind != T_SUBMIT && e->kind != T_BARRIER; k++) {
            uint64_t handle = k ? e->b : e->a;
            int seen = 0;
            for (uint32_t i = 0; i < trace_shown && !seen; i++)
                seen = (trace[i].a == handle || trace[i].b == handle) && trace[i].kind != T_SUBMIT;
            const struct image_state *image = seen ? NULL : image_entry(handle, 0);
            if (image)
                n += (size_t)snprintf(out + n, cap - n, "; image %llx usage %x format %u %ux%u",
                                      (unsigned long long)handle, image->usage, image->format, image->width,
                                      image->height);
        }
        trace_shown++;
    }
    pthread_mutex_unlock(&pass_lock);
    return more;
}

// Pinguin's KosmicKrisp build counts draws, memory gauges, compile stages, and GPU time of its Metal 4 commits
// (tools/kosmickrisp/patches/0002, 0008, 0011); NULL in Linux PC tests.
static void (*kk_stats)(uint64_t *out);
static void (*kk_set_gpu_hook)(void (*fn)(double start, double end));
static void (*gpu_span_cb)(double start, double end);

void pinguin_vk_set_gpu_span_callback(void (*fn)(double start, double end)) {
    __atomic_store_n(&gpu_span_cb, fn, __ATOMIC_RELEASE);
    void (*setter)(void (*)(double, double)) = __atomic_load_n(&kk_set_gpu_hook, __ATOMIC_ACQUIRE);
    if (setter) setter(fn);
}

// Calls of each kind a second over the last host call report's window (pinguin_native_hostcall_window_calls), and what the
// dynamic render passes loaded and stored: what a frame asks of the GPU beside its pixels.
void pinguin_vk_call_report(char *out, size_t cap, double seconds) {
    static const struct { const char *label, *prefix; int exact; } kinds[] = {
        {"submits", "vkQueueSubmit", 0},        {"command buffers", "vkBeginCommandBuffer", 1},
        {"render passes", "vkCmdBeginRender", 0}, {"barriers", "vkCmdPipelineBarrier", 0},
        {"draws", "vkCmdDraw", 0},               {"pipeline binds", "vkCmdBindPipeline", 1},
        {"push descriptors", "vkCmdPushDescriptorSet", 0}, {"clears", "vkCmdClear", 0},
        {"copies", "vkCmdCopy", 0},              {"blits", "vkCmdBlitImage", 0},
    };
    size_t n = 0;
    out[0] = 0;
    if (seconds <= 0) return;
    n += (size_t)snprintf(out + n, cap - n, "vulkan per second:");
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]) && n + 40 < cap; k++) {
        uint64_t calls = 0;
        for (int i = 0; i < PINGUIN_VK_COUNT; i++) {
            const char *name = pinguin_vk_functions[i].name;
            if (kinds[k].exact ? strcmp(name, kinds[k].prefix) : strncmp(name, kinds[k].prefix, strlen(kinds[k].prefix)))
                continue;
            calls += pinguin_native_hostcall_window_calls(PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i);
        }
        n += (size_t)snprintf(out + n, cap - n, " %s %.0f,", kinds[k].label, (double)calls / seconds);
        if (strcmp(kinds[k].label, "copies") || !calls || n + 100 >= cap) continue;
        // Which copies: a copy into a buffer a draw already read ends zink's render pass (tools/mesa/patches/0017).
        uint64_t by[4] = {0};  // buffer to buffer, buffer to image, image to image, image to buffer
        for (int i = 0; i < PINGUIN_VK_COUNT; i++) {
            const char *name = pinguin_vk_functions[i].name;
            if (strncmp(name, "vkCmdCopy", 9)) continue;
            int kind = strstr(name, "BufferToImage") ? 1 : strstr(name, "ImageToBuffer") ? 3 :
                       !strncmp(name, "vkCmdCopyImage", 14) ? 2 : !strncmp(name, "vkCmdCopyBuffer", 15) ? 0 : -1;
            if (kind >= 0) by[kind] += pinguin_native_hostcall_window_calls(PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i);
        }
        n--;  // the comma
        n += (size_t)snprintf(out + n, cap - n, " (buffer %.0f, buffer to image %.0f, image %.0f, image to buffer %.0f),",
                              (double)by[0] / seconds, (double)by[1] / seconds, (double)by[2] / seconds,
                              (double)by[3] / seconds);
    }
    uint64_t full = atomic_exchange(&r8_full, 0), partial = atomic_exchange(&r8_partial, 0);
    uint64_t alpha = atomic_exchange(&r8_alpha_views, 0), reads = atomic_exchange(&r8_read_barriers, 0);
    if ((full || partial || alpha || reads) && n + 160 < cap)
        n += (size_t)snprintf(out + n, cap - n, " R8 totals: %llu full, %llu partial, %llu red-to-alpha views, "
                                                "%llu shader read barriers,",
                              (unsigned long long)full, (unsigned long long)partial, (unsigned long long)alpha,
                              (unsigned long long)reads);
    uint64_t again[BETWEEN_KINDS + 1], again_all = 0;
    for (int k = 0; k <= BETWEEN_KINDS; k++) again_all += again[k] = atomic_exchange(&restarts[k], 0);
    uint64_t same_size = atomic_exchange(&blits_same_size, 0), scaled = atomic_exchange(&blits_scaled, 0);
    if ((again_all || same_size || scaled) && n + 330 < cap) {
        double s = seconds;
        n += (size_t)snprintf(out + n, cap - n, " passes started again on what the one before stored %.0f (after a new "
                                                "command buffer %.0f, a query copy %.0f, a query reset %.0f, a blit %.0f, a "
                                                "copy %.0f, a clear %.0f, compute %.0f, barriers only %.0f, nothing %.0f), "
                                                "blits keeping their size %.0f, scaled %.0f,",
                              again_all / s, again[BETWEEN_NEW_CB] / s, again[BETWEEN_QUERY_COPY] / s,
                              again[BETWEEN_QUERY_RESET] / s, again[BETWEEN_BLIT] / s, again[BETWEEN_COPY] / s,
                              again[BETWEEN_CLEAR] / s, again[BETWEEN_COMPUTE] / s, again[BETWEEN_BARRIER] / s,
                              again[BETWEEN_KINDS] / s, same_size / s, scaled / s);
    }
    uint64_t count = atomic_exchange(&passes.passes, 0), pixels = atomic_exchange(&passes.pixels, 0);
    uint64_t color_loads = atomic_exchange(&passes.color_loads, 0), color_clears = atomic_exchange(&passes.color_clears, 0);
    uint64_t color_stores = atomic_exchange(&passes.color_stores, 0), depth_loads = atomic_exchange(&passes.depth_loads, 0);
    uint64_t depth_stores = atomic_exchange(&passes.depth_stores, 0), depth_clears = atomic_exchange(&passes.depth_clears, 0);
    if (count && n + 220 < cap)
        n += (size_t)snprintf(out + n, cap - n, " dynamic passes %.0f of %.2f Mpx each, Mpx/s: colour loaded %.0f, cleared "
                                                "%.0f, stored %.0f, depth loaded %.0f, cleared %.0f, stored %.0f,",
                              (double)count / seconds, (double)pixels / (double)count / 1e6, color_loads / 1e6 / seconds,
                              color_clears / 1e6 / seconds, color_stores / 1e6 / seconds, depth_loads / 1e6 / seconds,
                              depth_clears / 1e6 / seconds, depth_stores / 1e6 / seconds);
    void (*stats)(uint64_t *) = __atomic_load_n(&kk_stats, __ATOMIC_ACQUIRE);
    if (stats && n + 420 < cap) {
        // The order of enum kk_pinguin_stat (patches 0002, 0008, 0017 and 0024).
        uint64_t c[32] = {0};
        stats(c);
        double s = seconds;
        n += (size_t)snprintf(out + n, cap - n, " kosmickrisp: draws %.0f, unrolled fan %.0f index %.0f robust %.0f "
                                                "restart %.0f flat %.0f, vertex as compute %.0f, render pass breaks %.0f, "
                                                "render encoders %.0f, commits %.0f, GPU busy %.1f ms, re-recorded %.0f,",
                              c[0] / s, c[1] / s, c[2] / s, c[3] / s, c[4] / s, c[5] / s, c[6] / s, c[7] / s, c[8] / s,
                              c[9] / s, c[10] / 1e6 / s, c[11] / s);
        uint64_t known = c[23] + c[25] + c[26] + c[27];
        uint64_t other = c[21] > known ? c[21] - known : 0;
        if (n + 160 < cap)
            n += (size_t)snprintf(out + n, cap - n,
                                  " kk mem: mtl %.0f MB | bo %.0f MB (%llu), dev %.0f MB (%llu), cmd %.0f MB, "
                                  "desc %.0f MB, heap %.0f MB, other %.0f MB, allocs %llu,",
                                  c[20] / 1048576.0, c[21] / 1048576.0, (unsigned long long)c[22], c[23] / 1048576.0,
                                  (unsigned long long)c[24], c[25] / 1048576.0, c[26] / 1048576.0, c[27] / 1048576.0,
                                  other / 1048576.0, (unsigned long long)c[28]);
        if ((c[12] || c[13] || c[14] || c[16] || c[17] || c[18]) && n + 180 < cap)
            n += (size_t)snprintf(out + n, cap - n,
                                  " kk compile: %llu (%llu vkcache, %llu archive, %llu library cache), nir %.0f ms, "
                                  "mtllib %.0f ms, pso %.0f ms,",
                                  (unsigned long long)c[12], (unsigned long long)c[13], (unsigned long long)c[14],
                                  (unsigned long long)c[18], c[15] / 1e6, c[16] / 1e6, c[17] / 1e6);
        // Patch 0017: draws skipped while their pipeline compiles, and pipelines still compiling; 0024: since the
        // device was made, the draws skipped and the time their pipelines took.
        if ((c[19] || c[29]) && n + 80 < cap)
            n += (size_t)snprintf(out + n, cap - n, " draws skipped %llu, pipelines compiling %llu,",
                                  (unsigned long long)c[19], (unsigned long long)c[29]);
        if (c[30] && n + 120 < cap)
            n += (size_t)snprintf(out + n, cap - n, " since the start %llu draws skipped while their pipelines took "
                                                    "%.1f s in all,", (unsigned long long)c[30], c[31] / 1e9);
    }
    if (out[n - 1] == ',') out[n - 1] = 0;
}

void pinguin_vk_split_report(char *out, size_t cap, double seconds) {
    static const char *const kinds[] = {"memory", "buffer", "image", "own image", "execution"};
    uint64_t by[SPLIT_KINDS], all = 0, counts[4], after_write = atomic_exchange(&splits_after_write, 0);
    uint64_t read_after[5], written_after[5];  // by WROTE_ bits (none, depth, stencil alone, both), [4] not known
    for (int k = 0; k < 5; k++) {
        read_after[k] = atomic_exchange(&splits_read_after[k], 0);
        written_after[k] = atomic_exchange(&splits_written_after[k], 0);
    }
    struct barrier_sig top[4];
    int found = 0;
    for (int k = 0; k < SPLIT_KINDS; k++) all += by[k] = atomic_exchange(&splits[k], 0);
    pthread_mutex_lock(&pass_lock);
    for (; found < 4; found++) {
        int best = -1;
        for (int i = 0; i < 16; i++)
            if (split_barriers[i].count && (best < 0 || split_barriers[i].count > split_barriers[best].count)) best = i;
        if (best < 0) break;
        memcpy(&top[found], &split_barriers[best].sig, sizeof(top[found]));
        counts[found] = split_barriers[best].count;
        split_barriers[best].count = 0;
    }
    memset(split_barriers, 0, sizeof(split_barriers));
    pthread_mutex_unlock(&pass_lock);
    out[0] = 0;
    if (!all || seconds <= 0 || !cap) return;
    double s = seconds;
    size_t n = (size_t)snprintf(out, cap, "vulkan passes started again after barriers only, per second: %.0f; by the "
                                          "first barrier on the pass's command buffer after it ended: none %.0f, a "
                                          "layout change %.0f, on an attachment of the pass %.0f, for shaders %.0f, "
                                          "for attachments %.0f, for vertex input %.0f, for a transfer %.0f, other "
                                          "%.0f; of them after a write %.0f; depth made readable after a pass "
                                          "that wrote depth %.0f, stencil alone %.0f, both %.0f, none %.0f (not "
                                          "known %.0f); depth written after a read, the pass then writing depth "
                                          "%.0f, stencil alone %.0f, both %.0f, none %.0f (not known %.0f)",
                                all / s, by[SPLIT_ELSEWHERE] / s, by[SPLIT_LAYOUT] / s, by[SPLIT_OWN] / s,
                                by[SPLIT_SHADERS] / s, by[SPLIT_ATTACHMENTS] / s, by[SPLIT_VERTEX] / s,
                                by[SPLIT_TRANSFER] / s, by[SPLIT_OTHER] / s, after_write / s,
                                read_after[WROTE_DEPTH] / s, read_after[WROTE_STENCIL] / s,
                                read_after[WROTE_DEPTH | WROTE_STENCIL] / s, read_after[0] / s, read_after[4] / s,
                                written_after[WROTE_DEPTH] / s, written_after[WROTE_STENCIL] / s,
                                written_after[WROTE_DEPTH | WROTE_STENCIL] / s, written_after[0] / s,
                                written_after[4] / s);
    for (int i = 0; i < found && n + 200 < cap; i++) {  // an entry takes at most 180
        const struct barrier_sig *b = &top[i];
        n += (size_t)snprintf(out + n, cap - n, "%s %s%s 0x%llx/0x%llx>0x%llx/0x%llx",
                              i ? "," : "; most often (stage/access before>after):", b->elsewhere ? "elsewhere " : "",
                              kinds[b->kind],
                              (unsigned long long)b->src_stage,
                              (unsigned long long)b->src_access, (unsigned long long)b->dst_stage,
                              (unsigned long long)b->dst_access);
        if (b->kind == BARRIER_IMAGE || b->kind == BARRIER_OWN_IMAGE)
            n += (size_t)snprintf(out + n, cap - n, " layout %u>%u", b->old_layout, b->new_layout);
        n += (size_t)snprintf(out + n, cap - n, " %.0f", counts[i] / s);
    }
}

struct device_create {
    uint32_t sType;
    const void *next;
    uint32_t flags, queue_count;
    const void *queues;
    uint32_t layer_count;
    const char *const *layers;
    uint32_t ext_count;
    const char *const *exts;
    const void *features;
};
_Static_assert(sizeof(struct device_create) == 72, "VkDeviceCreateInfo");

static bool physical_has_ext(void *physical, const char *want) {
    if (!enum_device_exts) return false;
    uint32_t n = 0;
    if (enum_device_exts(physical, NULL, &n, NULL) < 0 || !n) return false;
    struct { char name[256]; uint32_t spec; } *props = calloc(n, 260);
    if (!props) return false;
    bool found = false;
    if (enum_device_exts(physical, NULL, &n, props) >= 0) {
        for (uint32_t i = 0; i < n && !found; i++) found = !strcmp(props[i].name, want);
    }
    free(props);
    return found;
}

// Once a process: which compressed texture formats the GPU takes, and its largest device-local heap. Without BC (the
// DXT formats of PC games) Mesa keeps a copy of each such texture in the program's memory and gives the GPU it unpacked.
static void tell_texture_formats(void *physical) {
    static bool told;
    if (told || !last_instance || !instance_proc) return;
    told = true;
    void (*features)(void *, uint32_t *) = (void (*)(void *, uint32_t *))instance_proc(last_instance, "vkGetPhysicalDeviceFeatures");
    void (*memory)(void *, void *) = (void (*)(void *, void *))instance_proc(last_instance, "vkGetPhysicalDeviceMemoryProperties");
    uint32_t f[55] = {0};  // VkPhysicalDeviceFeatures: textureCompressionETC2, _ASTC_LDR and _BC are 20, 21 and 22
    // VkPhysicalDeviceMemoryProperties: 32 types of 8 bytes, the heap count at 260, 16 heaps of 16 bytes from 264.
    struct { uint32_t types, type[64], heaps; struct { uint64_t size; uint32_t flags, padding; } heap[16]; } m;
    _Static_assert(sizeof(m) == 520, "VkPhysicalDeviceMemoryProperties");
    memset(&m, 0, sizeof(m));
    if (features) features(physical, f);
    if (memory) memory(physical, &m);
    uint64_t local = 0;
    for (uint32_t i = 0; i < m.heaps && i < 16; i++)
        if ((m.heap[i].flags & 1) && m.heap[i].size > local) local = m.heap[i].size;  // VK_MEMORY_HEAP_DEVICE_LOCAL_BIT
    fprintf(stderr, "vulkan: GPU takes BC textures %s, ETC2 %s, ASTC %s; device-local heap %llu MB\n",
            f[22] && !hide_bc() ? "yes" : "no", f[20] ? "yes" : "no", f[21] || astc_blocks() ? "yes" : "no",
            (unsigned long long)(local >> 20));
}

static int host_create_device(void *physical, const void *info, const void *allocator, void **device) {
    const struct device_create *orig = info;
    struct device_create copy;
    // PINGUIN_TEST_VK_ASTC_BLOCKS: the driver has no ASTC feature to turn on. Test only: the caller's structures are
    // changed where they are (VkPhysicalDeviceFeatures, alone or in a VkPhysicalDeviceFeatures2 of the chain).
    if (astc_blocks() && info) {
        const char *c = info;
        uint32_t *features = *(uint32_t **)(c + 64);  // pEnabledFeatures
        if (features) features[21] = 0;
        for (char *next = *(char **)(c + 8); next; next = *(char **)(next + 8))
            if (*(uint32_t *)next == 1000059000) ((uint32_t *)(next + 16))[21] = 0;  // VkPhysicalDeviceFeatures2
    }
    const char **exts = NULL;
    const void *use_info = info;
    const char *metal_ext = NULL;
    if (!image_texture && orig) {
        if (physical_has_ext(physical, "VK_EXT_metal_objects")) metal_ext = "VK_EXT_metal_objects";
        else if (physical_has_ext(physical, "VK_EXT_external_memory_metal")) metal_ext = "VK_EXT_external_memory_metal";
    }
    if (metal_ext) {
        bool already = false;
        for (uint32_t i = 0; i < orig->ext_count; i++)
            if (!strcmp(orig->exts[i], metal_ext)) already = true;
        if (!already) {
            exts = calloc(orig->ext_count + 1, sizeof(*exts));
            if (exts) {
                for (uint32_t i = 0; i < orig->ext_count; i++) exts[i] = orig->exts[i];
                exts[orig->ext_count] = metal_ext;
                copy = *orig;
                copy.ext_count = orig->ext_count + 1;
                copy.exts = exts;
                use_info = &copy;
            }
        }
    }
    int result = create_device(physical, use_info, allocator, device);
    if (!result) dump_physical = physical;
    if (!result && device && *device && instance_is_gl)
        atomic_store_explicit(&gl_devices[atomic_fetch_add(&gl_devices_made, 1) % 8], *device, memory_order_relaxed);
    free(exts);
    if (!result) tell_texture_formats(physical);
    if (!result && device && *device && device_proc) {
        for (int i = 0; i < PINGUIN_VK_COUNT; i++) {
            pinguin_native_hostcall *call = &table[PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i];
            if (!call->fn && !pinguin_vk_functions[i].refused && !pinguin_vk_functions[i].guest)
                call->fn = gated(pinguin_vk_functions[i].name, device_proc(*device, pinguin_vk_functions[i].name));
        }
        if (!image_texture) {
            void *exp = device_proc(*device, "vkExportMetalObjectsEXT");
            if (exp) export_metal_objects = (void (*)(void *, void *))exp;
            void *gmh = device_proc(*device, "vkGetMemoryMetalHandleEXT");
            if (gmh) get_memory_metal_handle = (int (*)(void *, const void *, void **))gmh;
            if (exp || gmh) __atomic_store_n(&export_device, *device, __ATOMIC_RELEASE);
        }
    }
    return result;
}

// A Linux loader exports only the core and window system functions: the rest come from its GetInstanceProcAddr once
// there is an instance. A Vulkan ICD (KosmicKrisp) exports only vk_icdGetInstanceProcAddr. MoltenVK, linked directly,
// exports what it implements.
static int host_create_instance(const void *info, const void *allocator, void **instance) {
    // VkInstanceCreateInfo: pApplicationInfo at 24; VkApplicationInfo: pEngineName at 32.
    const uint8_t *app = info ? *(const uint8_t *const *)((const uint8_t *)info + 24) : NULL;
    const char *engine = app ? *(const char *const *)(app + 32) : NULL;
    instance_is_gl = engine && !strcmp(engine, "mesa zink");
    int result = create_instance(info, allocator, instance);
    if (!result && instance && *instance) last_instance = *instance;
    if (!result && instance && *instance && instance_proc) {
        if (!device_proc) device_proc = (void *(*)(void *, const char *))instance_proc(*instance, "vkGetDeviceProcAddr");
        if (!enum_device_exts)
            enum_device_exts = (int (*)(void *, const char *, uint32_t *, void *))instance_proc(
                *instance, "vkEnumerateDeviceExtensionProperties");
        for (int i = 0; i < PINGUIN_VK_COUNT; i++) {
            pinguin_native_hostcall *call = &table[PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i];
            if (!call->fn && !pinguin_vk_functions[i].refused && !pinguin_vk_functions[i].guest)
                call->fn = gated(pinguin_vk_functions[i].name, instance_proc(*instance, pinguin_vk_functions[i].name));
        }
    }
    return result;
}

const char *pinguin_vk_host_call_name(size_t index) {
    if (index < PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS || index >= TABLE_SIZE) return NULL;
    return pinguin_vk_functions[index - PINGUIN_VK_FIRST - PINGUIN_VK_HELPERS].name;
}

const pinguin_native_hostcall *pinguin_vk_host_table(void *vulkan, const pinguin_native_hostcall *gl, size_t gl_count,
                                           size_t *count) {
    pthread_mutex_lock(&pass_lock);
    for (size_t i = 0; i < (1u << IMAGE_BITS); i++) release_cached_texture(&images[i]);
    memset(images, 0, sizeof(images));
    memset(views, 0, sizeof(views));
    pthread_mutex_unlock(&pass_lock);
    memset(table, 0, sizeof(table));
    memset(fast, 0, sizeof(fast));
    image_texture = NULL;
    last_instance = NULL;
    for (int i = 0; i < 8; i++) atomic_store_explicit(&gl_devices[i], NULL, memory_order_relaxed);
    instance_proc = NULL;
    device_proc = NULL;
    create_instance = NULL;
    create_device = NULL;
    enum_device_exts = NULL;
    export_metal_objects = NULL;
    get_memory_metal_handle = NULL;
    __atomic_store_n(&export_device, NULL, __ATOMIC_RELEASE);
    if (gl && gl_count <= PINGUIN_VK_FIRST) memcpy(table, gl, gl_count * sizeof(*gl));
    table[PINGUIN_VK_FIRST] = (pinguin_native_hostcall){(const void *)host_has, "uu"};
    table[PINGUIN_VK_FIRST + 1] = (pinguin_native_hostcall){(const void *)host_device_has, "upu"};
    table[PINGUIN_VK_FIRST + 2] = (pinguin_native_hostcall){(const void *)host_present, "upuu"};
    table[PINGUIN_VK_FIRST + 3] = (pinguin_native_hostcall){(const void *)host_frame_depth, "uppuu"};
    table[PINGUIN_VK_FIRST + 4] = (pinguin_native_hostcall){(const void *)host_present_depth, "upu"};
    int (*negotiate)(uint32_t *) = (int (*)(uint32_t *))dlsym(vulkan, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) {
        uint32_t ver = 5;
        negotiate(&ver);
    }
    // Our KosmicKrisp (tools/kosmickrisp/patches/0007) gives the image's own MTLTexture directly. A texture made on
    // the image's heap slice (image_heap_texture) stays as fallback for other Metal-exporting drivers.
    image_texture = (void (*)(void *, void **))dlsym(vulkan, "kk_pinguin_image_texture");
    __atomic_store_n(&kk_stats, (void (*)(uint64_t *))dlsym(vulkan, "kk_pinguin_stats"), __ATOMIC_RELEASE);
    __atomic_store_n(&kk_peek, (uint64_t (*)(uint32_t))dlsym(vulkan, "kk_pinguin_peek"), __ATOMIC_RELEASE);
    void (*setter)(void (*)(double, double)) = (void (*)(void (*)(double, double)))dlsym(vulkan, "kk_pinguin_set_gpu_hook");
    __atomic_store_n(&kk_set_gpu_hook, setter, __ATOMIC_RELEASE);
    void (*cb)(double, double) = __atomic_load_n(&gpu_span_cb, __ATOMIC_ACQUIRE);
    if (setter && cb) setter(cb);
    instance_proc = (void *(*)(void *, const char *))dlsym(vulkan, "vkGetInstanceProcAddr");
    if (!instance_proc) instance_proc = (void *(*)(void *, const char *))dlsym(vulkan, "vk_icdGetInstanceProcAddr");
    device_proc = (void *(*)(void *, const char *))dlsym(vulkan, "vkGetDeviceProcAddr");
    enum_device_exts = (int (*)(void *, const char *, uint32_t *, void *))dlsym(vulkan, "vkEnumerateDeviceExtensionProperties");
    for (int i = 0; i < PINGUIN_VK_COUNT; i++) {
        void *fn = pinguin_vk_functions[i].refused ? NULL : dlsym(vulkan, pinguin_vk_functions[i].name);
        if (!fn && !pinguin_vk_functions[i].refused && !pinguin_vk_functions[i].guest && instance_proc)
            fn = instance_proc(NULL, pinguin_vk_functions[i].name);
        if (fn && !strcmp(pinguin_vk_functions[i].name, "vkCreateInstance")) {
            create_instance = (int (*)(const void *, const void *, void **))fn;
            fn = (void *)host_create_instance;
        }
        table[PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i] =
            (pinguin_native_hostcall){gated(pinguin_vk_functions[i].name, fn), pinguin_vk_functions[i].sig};
        const char *name = pinguin_vk_functions[i].name;
        fast[PINGUIN_VK_FIRST + PINGUIN_VK_HELPERS + i] = !strncmp(name, "vkCmd", 5) || !strncmp(name, "vkUpdateDescriptorSet", 21);
    }
    *count = TABLE_SIZE;
    track_lifetimes();
    return table;
}
