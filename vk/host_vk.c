// Host side of the Vulkan forwarding: the hostcall table for vk/generated/vk_functions.h. Guest pointers are host
// pointers, so structures, handles and mapped memory pass through unchanged.
#include "host_vk.h"
#include "generated/vk_functions.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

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

// A device has only the functions of what it enabled. A Linux loader's entry point for one it lacks jumps to nothing,
// and zink tells two names of a function apart by which of them is there.
static uint32_t host_device_has(void *device, uint32_t position) {
    return position < MD_VK_COUNT && device_proc && device_proc(device, md_vk_functions[position].name) != NULL;
}

// Queue submissions wait here while the host app is paused (mdnative.h).
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t opened = PTHREAD_COND_INITIALIZER;
static int paused;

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

// The guest's frame in `image`, rendered already: 1 when shown (or dropped while paused), 0 when it must go through X.
static uint32_t host_present(void *image, uint32_t width, uint32_t height) {
    md_native_present_fn present = __atomic_load_n(&presenter, __ATOMIC_ACQUIRE);
    if (!present) return 0;
    if (__atomic_load_n(&paused, __ATOMIC_ACQUIRE)) return 1;  // no graphics work in the background
#ifdef __APPLE__
    if (!image_texture) return 0;  // a presenter there takes Metal textures only
#endif
    void *texture = image;  // without MoltenVK (the PC's tests), the image itself
    if (image_texture) image_texture(image, &texture);
    return texture && present(texture, width, height, __atomic_load_n(&presenter_context, __ATOMIC_ACQUIRE)) ? 1 : 0;
}

typedef int (*submit_function)(void *queue, uint32_t count, const void *infos, uint64_t fence);
static submit_function submit, submit2, submit2_khr;

static int host_submit(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    pass_gate();
    return submit(queue, count, infos, fence);
}

static int host_submit2(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    pass_gate();
    return submit2(queue, count, infos, fence);
}

static int host_submit2_khr(void *queue, uint32_t count, const void *infos, uint64_t fence) {
    pass_gate();
    return submit2_khr(queue, count, infos, fence);
}

// `function` itself, or for a queue submission the one that waits at the gate before calling it.
static void *gated(const char *name, void *function) {
    if (!function) return NULL;
    if (!strcmp(name, "vkQueueSubmit")) return submit = (submit_function)function, (void *)host_submit;
    if (!strcmp(name, "vkQueueSubmit2")) return submit2 = (submit_function)function, (void *)host_submit2;
    if (!strcmp(name, "vkQueueSubmit2KHR")) return submit2_khr = (submit_function)function, (void *)host_submit2_khr;
    return function;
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
    return table;
}
