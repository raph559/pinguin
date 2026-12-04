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
#include <time.h>

#define TABLE_SIZE (MD_VK_FIRST + MD_VK_HELPERS + MD_VK_COUNT)

static md_native_hostcall table[TABLE_SIZE];
// Calls that record commands or update descriptors: short, never blocking, never calling back into the guest. Guest
// code makes them without leaving translated code (md_native_set_fast_hostcalls): zink records thousands a frame.
static uint8_t fast[TABLE_SIZE];

const uint8_t *md_vk_fast_hostcalls(void) { return fast; }
static void *(*instance_proc)(void *instance, const char *name);
static int (*create_instance)(const void *info, const void *allocator, void **instance);

static uint32_t host_has(uint32_t position) {
    return position < MD_VK_COUNT && table[MD_VK_FIRST + MD_VK_HELPERS + position].fn != NULL;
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
};

struct owned_queue {
    struct owned_queue *next;
    void *handle;
    bool pending;
};

enum { CHILD_BUCKETS = 64 };
struct owned_device {
    struct owned_device *next;
    void *handle;
    destroy_root destroy;
    wait_device idle;
    bool incomplete, unknown_queue_pending;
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
    struct owned_child **link = &device->objects[((id >> 4) ^ (id >> 17) ^ type) % CHILD_BUCKETS];
    while (*link && ((*link)->handle != handle || (*link)->type != type)) link = &(*link)->next;
    return link;
}

static void discard_device(struct owned_device *device) {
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

static void observe_before(const void *key, size_t index, const uint64_t args[8]) {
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
            if (object) { *child = object->next; free(object); }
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
    device->destroy = (destroy_root)device_proc(handle, "vkDestroyDevice");
    device->idle = (wait_device)device_proc(handle, "vkDeviceWaitIdle");
    device->next = owner->devices;
    owner->devices = device;
}

static bool uses_guest_pointer(uint64_t info) {
    // VkImportMemoryHostPointerInfoEXT may point to a mapping that disappears when the guest exits.
    struct vk_header { uint32_t type; const struct vk_header *next; };
    const struct vk_header *entry = (const struct vk_header *)(uintptr_t)info;
    for (; entry; entry = entry->next) if (entry->type == 1000178000) return true;
    return false;
}

static void note_children(struct owned_device *device, struct life_call call, const uint64_t args[8], int32_t result) {
    unsigned type = call.type;
    const struct object_lifetime *life = &lifetimes[type];
    const struct creation_call *create = call.create;
    if (create->count < 0 && result != 0) return;
    // A deferred command may fill results later. Its device cannot be reaped by the normal queue drain.
    if (result == 1000268002 || (!strcmp(life->destroy, "vkFreeMemory") && uses_guest_pointer(args[1]))) {
        device->incomplete = true;
        return;
    }
    // Batched pipeline and shader calls may leave valid handles even when the overall result is an error.
    uint32_t count = create->count < 0 ? 1 : (uint32_t)args[create->count];
    destroy_child destroy = device->destroyers[type];
    if (!destroy) {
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
        else if (call.action == GET_QUEUE || call.action == GET_QUEUE2)
            note_queue(device, read_handle(args[call.action == GET_QUEUE ? 3 : 2], 0));
        else if (call.action == UNTRACKED_DEVICE) device->incomplete = true;
        else if (call.action == DEVICE_IDLE && idle) {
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

static void observe_ended(const void *key) {
    pthread_mutex_lock(&lifetime);
    struct vk_owner **link = owner_link(key);
    struct vk_owner *owner = *link;
    if (owner) *link = owner->next;
    pthread_mutex_unlock(&lifetime);
    if (!owner) return;
    owner->pid = md_native_hostcall_owner_pid(key);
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
    for (size_t i = 0; i < MD_VK_COUNT; i++) {
        if (strcmp(md_vk_functions[i].name, name)) continue;
        size_t index = MD_VK_FIRST + MD_VK_HELPERS + i;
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
    static const md_native_hostcall_lifecycle hooks = {
        .tracked = life_tracked, .count = TABLE_SIZE, .before = observe_before, .complete = observe_complete, .ended = observe_ended,
    };
    if (life_valid && instance_proc && device_proc) md_native_set_hostcall_lifecycle(&hooks);
}

// A device has only the functions of what it enabled. A Linux loader's entry point for one it lacks jumps to nothing,
// and zink tells two names of a function apart by which of them is there.
static uint32_t host_device_has(void *device, uint32_t position) {
    return position < MD_VK_COUNT && device_proc && device_proc(device, md_vk_functions[position].name) != NULL;
}

// Queue submissions wait here while the host app is paused (mdnative.h).
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t opened = PTHREAD_COND_INITIALIZER;
static int paused;
extern void (*md_on_pause)(int paused);
extern int md_native_is_paused(void);

void md_native_set_gpu_paused(int pause) {
    pthread_mutex_lock(&gate);
    paused = pause;
    if (!pause) pthread_cond_broadcast(&opened);
    pthread_mutex_unlock(&gate);
}

static void pass_gate(void) {
    pthread_mutex_lock(&gate);
    while (paused) pthread_cond_wait(&opened, &gate);
    pthread_mutex_unlock(&gate);
}

// Frames shown without the X server (md_native_set_presenter): MoltenVK gives the Metal texture behind an image.
static md_native_present_fn presenter;
static void *presenter_context;
static void (*image_texture)(void *image, void **texture);

void md_native_set_presenter(md_native_present_fn present, void *context) {
    __atomic_store_n(&presenter_context, context, __ATOMIC_RELEASE);
    __atomic_store_n(&presenter, present, __ATOMIC_RELEASE);
}

// The rate shown frames are to be paced to from now on (md_native_set_pace), 0 when the guest keeps its own.
static uint32_t pace_hz;

void md_native_set_pace(unsigned hz) {
    __atomic_store_n(&pace_hz, hz >= 10 && hz <= 240 ? hz : 0, __ATOMIC_RELAXED);
}

static void note_present(uint64_t image, uint32_t width, uint32_t height);
static void trace_submit(void *queue, uint32_t count, const void *infos, int version2);
extern unsigned md_native_x11_resize_generation(void);
static unsigned last_resize_gen;

// The guest's frame in `image`, rendered already: 1 when shown (or dropped while paused), 0 when it must go through X.
// Shown while a rate is set (md_native_set_pace), that rate instead of 1: the guest paces its frames to it.
// Bit 31 (0x80000000) notifies guest_wsi that md_native_x11_resize ran, so it checks window geometry right away.
static uint32_t host_present(void *image, uint32_t width, uint32_t height) {
    md_native_present_fn present = __atomic_load_n(&presenter, __ATOMIC_ACQUIRE);
    if (!present) return 0;
    if (__atomic_load_n(&paused, __ATOMIC_ACQUIRE)) return 1;  // no graphics work in the background
#ifdef __APPLE__
    if (!image_texture) return 0;  // a presenter there takes Metal textures only
#endif
    note_present((uint64_t)image, width, height);
    void *texture = image;  // without MoltenVK (the PC's tests), the image itself
    if (image_texture) image_texture(image, &texture);
    if (!texture || !present(texture, width, height, __atomic_load_n(&presenter_context, __ATOMIC_ACQUIRE))) return 0;
    uint32_t hz = __atomic_load_n(&pace_hz, __ATOMIC_RELAXED);
    uint32_t ret = hz ? hz : 1;
    unsigned rgen = md_native_x11_resize_generation();
    if (rgen != __atomic_load_n(&last_resize_gen, __ATOMIC_RELAXED)) {
        __atomic_store_n(&last_resize_gen, rgen, __ATOMIC_RELAXED);
        ret |= 0x80000000u;
    }
    return ret;
}

typedef int (*submit_function)(void *queue, uint32_t count, const void *infos, uint64_t fence);
static submit_function submit, submit2, submit2_khr;

static int host_submit(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    pass_gate();
    trace_submit(queue, count, infos, 0);
    return submit(queue, count, infos, fence);
}

static int host_submit2(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    pass_gate();
    trace_submit(queue, count, infos, 1);
    return submit2(queue, count, infos, fence);
}

static int host_submit2_khr(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    pass_gate();
    trace_submit(queue, count, infos, 1);
    return submit2_khr(queue, count, infos, fence);
}

// What dynamic render passes ask of the GPU (md_vk_call_report): on a tiled GPU (Apple's) an attachment loaded is read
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

// ---- What happens to what a pass stores (md_vk_store_report) ----
// A stored attachment is written from the GPU's tiles back to memory. Its next use says whether that was needed: a
// pass that loads it, a read (a copy from it, a barrier making it readable, presenting it), or else a pass, clear or
// discarding barrier that overwrites it all. Images are known by the views passes name; a handle MoltenVK reuses is
// simply taken over. Everything here runs under pass_lock: a few thousand calls a second at most.
enum use_kind { USE_LOAD, USE_READ, USE_PRESENT, USE_OVERWRITE, USE_KINDS };
enum attachment_kind { COLOUR, DEPTH };

static pthread_mutex_t pass_lock = PTHREAD_MUTEX_INITIALIZER;

#define VIEW_BITS 15
static struct { uint64_t view, image; } views[1u << VIEW_BITS];
#define IMAGE_BITS 14
struct image_state {
    uint64_t image, area;
    uint32_t usage, format, width, height;
    uint8_t pending;  // 0, or 1 + COLOUR/DEPTH: stored by a pass and not used since
    uint8_t dropped;  // that store was made DONT_CARE by the prediction
    int16_t key;      // the prediction slot of the pass that stored it, or -1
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

static void remember_view(uint64_t view, uint64_t image) {
    uint32_t mask = (1u << VIEW_BITS) - 1, i = slot_of(view, VIEW_BITS);
    for (int n = 0; n < 64; n++, i = (i + 1) & mask) {
        if (views[i].view == view || !views[i].view) {
            views[i].view = view, views[i].image = image;
            return;
        }
    }
    untracked++;
}

static uint64_t image_of_view(uint64_t view) {
    uint32_t mask = (1u << VIEW_BITS) - 1, i = slot_of(view, VIEW_BITS);
    for (int n = 0; view && n < 64 && views[i].view; n++, i = (i + 1) & mask)
        if (views[i].view == view) return views[i].image;
    return 0;
}

// The depth store prediction (a bench option, md_vk_set_pass_options): a pass, known by its depth image, its depth
// load and its first colour image, whose stored depth has been overwritten unused PREDICT_AFTER times running stores
// it no more. The first time its depth is used after all, the pass never predicts again; the frame drawn then had a
// wrong depth buffer. It only measures what dropping the stores would save: it is on every other 10 s store report
// window (predict_active), so one session compares the GPU's time with and without, heat alike.
#define KEY_SLOTS 256
#define PREDICT_AFTER 16
#define BANNED (-1)
static struct { uint64_t depth, colour; uint32_t load; int32_t overwritten; } keys[KEY_SLOTS];
static int predict_depth, predict_active;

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

static struct { uint64_t area[2][USE_KINDS], dropped, wrong; } store_uses;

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

// ---- A trace of the commands around passes (md_vk_pass_trace_line) ----
// Armed by md_vk_set_pass_options, it records TRACE_EVENTS events from the 7th and the 11th store report on (about 70
// and 110 s into a session: Minecraft's world), and md_vk_pass_trace_line hands them out a line at a time.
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
    }
    return image;
}

// A load or store op in two bits: LOAD/STORE 0, CLEAR/DONT_CARE 1, DONT_CARE 2, NONE 3.
static uint32_t op(uint32_t value) { return value > 2 ? 3 : value; }

static const struct rendering_info *track_rendering(void *command_buffer, const struct rendering_info *info,
                                                    struct rendering_info *copy, struct rendering_attachment *depth,
                                                    struct rendering_attachment *stencil) {
    count_rendering(info);
    if (!info) return info;
    pthread_mutex_lock(&pass_lock);
    uint64_t colour0 = 0, depth_image = 0;
    uint32_t ops = 0;
    for (uint32_t i = 0; info->color && i < info->colors; i++) {
        if (!info->color[i].view) continue;
        struct image_state *image = attach(info, &info->color[i], COLOUR);
        if (!colour0) {
            colour0 = image ? image->image : 0;
            ops = op(info->color[i].load) | op(info->color[i].store) << 2;
        }
    }
    const struct rendering_info *out = info;
    if (info->depth && info->depth->view) {
        struct image_state *image = attach(info, info->depth, DEPTH);
        ops |= (op(info->depth->load) | op(info->depth->store) << 2) << 4;
        if (image) {
            depth_image = image->image;
            int key = key_of(image->image, colour0, info->depth->load);
            image->key = (int16_t)key;
            int shared_stencil = !info->stencil || !info->stencil->view || info->stencil->view == info->depth->view;
            if (predict_active && key >= 0 && image->pending && shared_stencil &&
                keys[key].overwritten >= PREDICT_AFTER) {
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
    trace_add(T_PASS, (uint64_t)command_buffer, colour0, depth_image, ops, info->width, info->height | info->colors << 16);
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
    settle(image_entry(image, 0), use);
    trace_add(kind, (uint64_t)command_buffer, image, other, detail, 0, 0);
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
    if (entry && entry->pending) {
        if (old_layout == 0) settle(entry, USE_OVERWRITE);  // from VK_IMAGE_LAYOUT_UNDEFINED: contents discarded
        else if (dst_access & READ_ACCESS) settle(entry, USE_READ);
    }
    if (entry) trace_add(T_BARRIER, (uint64_t)command_buffer, image, dst_access, old_layout, new_layout, 0);
    pthread_mutex_unlock(&pass_lock);
}

typedef void (*barrier_function)(void *, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint32_t, const void *,
                                 uint32_t, const struct image_barrier *);
typedef void (*barrier2_function)(void *, const struct dependency_info *);
static barrier_function pipeline_barrier;
static barrier2_function pipeline_barrier2, pipeline_barrier2_khr;

static void host_pipeline_barrier(void *cb, uint32_t src, uint32_t dst, uint32_t flags, uint32_t memory_count,
                                  const void *memory, uint32_t buffer_count, const void *buffers, uint32_t image_count,
                                  const struct image_barrier *barriers) {
    for (uint32_t i = 0; barriers && i < image_count; i++)
        barrier_use(cb, barriers[i].image, barriers[i].old_layout, barriers[i].new_layout, barriers[i].dst_access);
    pipeline_barrier(cb, src, dst, flags, memory_count, memory, buffer_count, buffers, image_count, barriers);
}

static void barriers2(void *cb, const struct dependency_info *info) {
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
    copy_image(cb, src, sl, dst, dl, n, r);
}

static void host_resolve_image(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t dl, uint32_t n,
                               const void *r) {
    image_use(cb, src, USE_READ, T_COPY, dst, 4);
    resolve_image(cb, src, sl, dst, dl, n, r);
}

static void host_blit_image(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t dl, uint32_t n, const void *r,
                            uint32_t filter) {
    image_use(cb, src, USE_READ, T_COPY, dst, 3);
    blit_image(cb, src, sl, dst, dl, n, r, filter);
}

static void host_copy_image_to_buffer(void *cb, uint64_t src, uint32_t sl, uint64_t dst, uint32_t n, const void *r) {
    image_use(cb, src, USE_READ, T_COPY, dst, 1);
    copy_image_to_buffer(cb, src, sl, dst, n, r);
}

static void host_copy_buffer_to_image(void *cb, uint64_t src, uint64_t dst, uint32_t dl, uint32_t n, const void *r) {
    pthread_mutex_lock(&pass_lock);
    if (image_entry(dst, 0)) trace_add(T_COPY, (uint64_t)cb, src, dst, 2, 0, 0);
    pthread_mutex_unlock(&pass_lock);
    copy_buffer_to_image(cb, src, dst, dl, n, r);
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
    blit_image2(cb, info);
}

static void host_copy_image_to_buffer2(void *cb, const void *info) {
    const struct copy_info2 *c = info;
    if (c) image_use(cb, c->src, USE_READ, T_COPY, c->dst, 1);
    copy_image_to_buffer2(cb, info);
}

// Images and views: what a pass's views name. VkImageCreateInfo and VkImageViewCreateInfo, as far as needed.
struct image_create {
    uint32_t sType;
    const void *next;
    uint32_t flags, type, format, width, height, depth, levels, layers, samples, tiling, usage;
};
struct view_create {
    uint32_t sType;
    const void *next;
    uint32_t flags;
    uint64_t image;
};
_Static_assert(sizeof(struct rendering_info) == 72 && sizeof(struct rendering_attachment) == 72, "VkRenderingInfo");
typedef int (*create_function)(void *device, const void *info, const void *allocator, uint64_t *out);
static create_function create_image, create_image_view;

static int host_create_image(void *device, const void *info, const void *allocator, uint64_t *out) {
    int result = create_image(device, info, allocator, out);
    const struct image_create *c = info;
    if (result || !c || !out) return result;
    pthread_mutex_lock(&pass_lock);
    struct image_state *image = image_entry(*out, 1);
    if (image) {
        *image = (struct image_state){.image = *out, .key = -1};
        image->usage = c->usage, image->format = c->format, image->width = c->width, image->height = c->height;
    }
    pthread_mutex_unlock(&pass_lock);
    return result;
}

static int host_create_image_view(void *device, const void *info, const void *allocator, uint64_t *out) {
    int result = create_image_view(device, info, allocator, out);
    const struct view_create *c = info;
    if (result || !c || !out) return result;
    pthread_mutex_lock(&pass_lock);
    remember_view(*out, c->image);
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
    return begin_command_buffer(cb, info);
}

static int host_end_command_buffer(void *cb) {
    trace_only(T_END_CB, cb);
    return end_command_buffer(cb);
}

static void host_end_rendering(void *cb) {
    trace_only(T_END_PASS, cb);
    end_rendering(cb);
}

static void host_end_rendering_khr(void *cb) {
    trace_only(T_END_PASS, cb);
    end_rendering_khr(cb);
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

// `function` itself, or for a queue submission the one that waits at the gate before calling it, or for the start of
// a dynamic render pass, a barrier, a copy, a clear or an image or view creation the one that follows stores.
static void *gated(const char *name, void *function) {
    if (!function) return NULL;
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
    WRAP("vkCmdCopyImageToBuffer", copy_image_to_buffer, image_buffer_function, host_copy_image_to_buffer);
    WRAP("vkCmdCopyBufferToImage", copy_buffer_to_image, buffer_image_function, host_copy_buffer_to_image);
    WRAP("vkCmdClearColorImage", clear_colour_image, clear_function, host_clear_colour_image);
    WRAP("vkCmdClearDepthStencilImage", clear_depth_image, clear_function, host_clear_depth_image);
    WRAP("vkCmdCopyImage2", copy_image2, info2_function, host_copy_image2);
    WRAP("vkCmdBlitImage2", blit_image2, info2_function, host_blit_image2);
    WRAP("vkCmdCopyImageToBuffer2", copy_image_to_buffer2, info2_function, host_copy_image_to_buffer2);
    WRAP("vkCreateImage", create_image, create_function, host_create_image);
    WRAP("vkCreateImageView", create_image_view, create_function, host_create_image_view);
#undef WRAP
    return function;
}

void md_vk_set_pass_options(int trace_passes, int predict_depth_stores) {
    pthread_mutex_lock(&pass_lock);
    trace_armed = trace_passes;
    trace_recording = 0;
    trace_used = trace_shown = trace_reports = 0;
    predict_depth = predict_depth_stores;
    predict_active = 0;
    memset(keys, 0, sizeof(keys));
    memset(&store_uses, 0, sizeof(store_uses));
    pthread_mutex_unlock(&pass_lock);
}

void md_vk_store_report(char *out, size_t cap, double seconds) {
    out[0] = 0;
    if (seconds <= 0) return;
    pthread_mutex_lock(&pass_lock);
    typeof(store_uses) u = store_uses;
    memset(&store_uses, 0, sizeof(store_uses));
    trace_reports++;
    int predicted = predict_active;
    if (predict_depth) predict_active = trace_reports % 2;
    if (trace_armed && (trace_reports == 7 || trace_reports == 11) && !trace_recording && trace_shown >= trace_used)
        trace_used = trace_shown = 0, trace_recording = 1;
    pthread_mutex_unlock(&pass_lock);
    double s = seconds * 1e6;
    snprintf(out, cap,
             "stores, Mpx/s, by next use: colour loaded %.0f, read %.0f, shown %.0f, overwritten %.0f; depth loaded "
             "%.0f, read %.0f, overwritten %.0f; prediction %s, predicted away %.0f, %llu wrong; %llu untracked",
             u.area[COLOUR][USE_LOAD] / s, u.area[COLOUR][USE_READ] / s, u.area[COLOUR][USE_PRESENT] / s,
             u.area[COLOUR][USE_OVERWRITE] / s, u.area[DEPTH][USE_LOAD] / s,
             (u.area[DEPTH][USE_READ] + u.area[DEPTH][USE_PRESENT]) / s, u.area[DEPTH][USE_OVERWRITE] / s,
             !predict_depth ? "unused" : predicted ? "on" : "off", u.dropped / s, (unsigned long long)u.wrong,
             (unsigned long long)untracked);
}

int md_vk_pass_trace_line(char *out, size_t cap) {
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

// Calls of each kind a second over the last host call report's window (md_native_hostcall_window_calls), and what the
// dynamic render passes loaded and stored: what a frame asks of the GPU beside its pixels.
void md_vk_call_report(char *out, size_t cap, double seconds) {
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
        for (int i = 0; i < MD_VK_COUNT; i++) {
            const char *name = md_vk_functions[i].name;
            if (kinds[k].exact ? strcmp(name, kinds[k].prefix) : strncmp(name, kinds[k].prefix, strlen(kinds[k].prefix)))
                continue;
            calls += md_native_hostcall_window_calls(MD_VK_FIRST + MD_VK_HELPERS + i);
        }
        n += (size_t)snprintf(out + n, cap - n, " %s %.0f,", kinds[k].label, (double)calls / seconds);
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
    if (out[n - 1] == ',') out[n - 1] = 0;
}

// A Linux loader exports only the core and window system functions: the rest come from its GetInstanceProcAddr once
// there is an instance. MoltenVK, linked directly, exports what it implements.
static int host_create_instance(const void *info, const void *allocator, void **instance) {
    int result = create_instance(info, allocator, instance);
    for (int i = 0; !result && instance_proc && i < MD_VK_COUNT; i++) {
        md_native_hostcall *call = &table[MD_VK_FIRST + MD_VK_HELPERS + i];
        if (!call->fn && !md_vk_functions[i].refused && !md_vk_functions[i].guest)
            call->fn = gated(md_vk_functions[i].name, instance_proc(*instance, md_vk_functions[i].name));
    }
    return result;
}

const char *md_vk_host_call_name(size_t index) {
    if (index < MD_VK_FIRST + MD_VK_HELPERS || index >= TABLE_SIZE) return NULL;
    return md_vk_functions[index - MD_VK_FIRST - MD_VK_HELPERS].name;
}

const md_native_hostcall *md_vk_host_table(void *vulkan, const md_native_hostcall *gl, size_t gl_count,
                                           size_t *count) {
    if (gl && gl_count <= MD_VK_FIRST) memcpy(table, gl, gl_count * sizeof(*gl));
    table[MD_VK_FIRST] = (md_native_hostcall){(const void *)host_has, "uu"};
    table[MD_VK_FIRST + 1] = (md_native_hostcall){(const void *)host_device_has, "upu"};
    table[MD_VK_FIRST + 2] = (md_native_hostcall){(const void *)host_present, "upuu"};
    image_texture = (void (*)(void *, void **))dlsym(vulkan, "vkGetMTLTextureMVK");
    instance_proc = (void *(*)(void *, const char *))dlsym(vulkan, "vkGetInstanceProcAddr");
    device_proc = (void *(*)(void *, const char *))dlsym(vulkan, "vkGetDeviceProcAddr");
    for (int i = 0; i < MD_VK_COUNT; i++) {
        void *fn = md_vk_functions[i].refused ? NULL : dlsym(vulkan, md_vk_functions[i].name);
        if (fn && !strcmp(md_vk_functions[i].name, "vkCreateInstance")) {
            create_instance = (int (*)(const void *, const void *, void **))fn;
            fn = (void *)host_create_instance;
        }
        table[MD_VK_FIRST + MD_VK_HELPERS + i] =
            (md_native_hostcall){gated(md_vk_functions[i].name, fn), md_vk_functions[i].sig};
        const char *name = md_vk_functions[i].name;
        fast[MD_VK_FIRST + MD_VK_HELPERS + i] = !strncmp(name, "vkCmd", 5) || !strncmp(name, "vkUpdateDescriptorSet", 21);
    }
    *count = TABLE_SIZE;
    md_on_pause = md_native_set_gpu_paused;
    if (md_native_is_paused()) md_native_set_gpu_paused(1);
    track_lifetimes();
    return table;
}
