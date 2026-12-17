// The guest's libvulkan.so.1. There is no loader and no driver below it: calls go to the host's Vulkan
// (vk/host_vk.c). vk/generated/vk_stubs.S has every entry point except the ones here and the window system's
// (vk/guest_wsi.c).
#define _GNU_SOURCE
#include "generated/vk_functions.h"
#include "guest_wsi.h"
#include "merge_inputs.h"
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST(name) extern HIDDEN __typeof__(name) hostcall_##name
HOST(vkCreateInstance);
HOST(vkCreateDevice);
HOST(vkDestroyDevice);
HOST(vkGetDeviceQueue);
HOST(vkGetDeviceQueue2);
HOST(vkEnumerateInstanceExtensionProperties);
HOST(vkEnumerateDeviceExtensionProperties);
HOST(vkQueueSubmit);
HOST(vkQueueSubmit2);
HOST(vkQueueSubmit2KHR);
HOST(vkQueueBindSparse);
HOST(vkCmdBindPipeline);
HOST(vkGetPhysicalDeviceFeatures);
HOST(vkGetPhysicalDeviceFeatures2);
HOST(vkGetPhysicalDeviceFeatures2KHR);
HOST(vkCreateShaderModule);

extern HIDDEN uint32_t hostcall_vk_has(uint32_t position);
extern HIDDEN uint32_t hostcall_vk_device_has(VkDevice device, uint32_t position);
extern HIDDEN void (*const hostcall_vk_entries[PINGUIN_VK_COUNT])(void);

// PINGUIN_VK_TRACE=1 logs what programs ask for and which of it is not there, and how creating an instance and a device
// went: a program that calls a function it did not get crashes without naming it.
static int tracing(void) {
    static int on = -1;
    if (on < 0) on = getenv("PINGUIN_VK_TRACE") != NULL;
    return on;
}

// Set once zink (Mesa's OpenGL on Vulkan) has made an instance: it names itself as the engine.
static int zink;
static int zink_descriptor_pools;  // zink is not offered push descriptors (vkCreateInstance)

static int is_kosmickrisp(void) {
    static int kk = -1;
    if (kk < 0) {
        const char *driver = getenv("PINGUIN_VK_DRIVER");
        kk = driver && !strcmp(driver, "kosmickrisp");
    }
    return kk;
}

// The instance extensions the guest implements, which the host never sees (vk/guest_wsi.c, vk/guest_debug.c). The
// host does get VK_KHR_surface and VK_KHR_swapchain: it knows the image layout presented images are left in.
static const VkExtensionProperties guest_extensions[] = {{"VK_KHR_xcb_surface", 6}, {"VK_KHR_xlib_surface", 6},
                                                         {"VK_EXT_debug_report", 10}, {"VK_EXT_debug_utils", 2}};
#define GUEST_EXTENSIONS (sizeof(guest_extensions) / sizeof(guest_extensions[0]))

static int guest_extension(const char *name) {
    for (size_t i = 0; i < GUEST_EXTENSIONS; i++)
        if (!strcmp(name, guest_extensions[i].extensionName)) return 1;
    return 0;
}

// An extension of this library's header. A host built on a newer one offers extensions whose commands this library
// has no entry points for: Mesa 26.2's lavapipe offers VK_KHR_device_address_commands, and its zink enables it and then
// calls a command it could not load. VK_KHR_portability_subset is in vulkan_beta.h and has no commands; MoltenVK and
// KosmicKrisp expect programs to enable it.
static int known_extension(const char *name) {
    if (!strcmp(name, "VK_KHR_portability_subset")) return 1;
    int low = 0, high = PINGUIN_VK_EXTENSION_COUNT - 1;
    while (low <= high) {
        int middle = (low + high) / 2, order = strcmp(name, pinguin_vk_extensions[middle]);
        if (!order) return 1;
        if (order < 0) high = middle - 1;
        else low = middle + 1;
    }
    return 0;
}

// Not offered: the rest of the window system extensions, anything that would have the host call functions in the
// guest, and what this library's header does not know. VK_KHR_swapchain_mutable_format only adds a creation flag,
// which vk/guest_wsi.c gives its images: without it zink drew an sRGB framebuffer as if it were linear.
static int hidden_extension(const char *name) {
    if (!strcmp(name, "VK_KHR_surface") || !strcmp(name, "VK_KHR_swapchain") ||
        !strcmp(name, "VK_KHR_swapchain_mutable_format") || guest_extension(name)) return 0;
    if (!known_extension(name)) return 1;
    static const char *const parts[] = {"surface", "swapchain", "display", "incremental_present", "present_id",
                                        "present_wait", "debug_marker", "device_memory_report"};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if (strstr(name, parts[i])) return 1;
    return 0;
}

// Answers both the counting and the filling call from the host's list without the hidden extensions, and for the
// instance with the guest's own extensions. zink is not offered host image copies (see adjust_features).
static VkResult list_extensions(VkPhysicalDevice device, const char *layer, uint32_t *count,
                                VkExtensionProperties *out) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    uint32_t total = 0;
    VkResult result = device ? hostcall_vkEnumerateDeviceExtensionProperties(device, NULL, &total, NULL)
                             : hostcall_vkEnumerateInstanceExtensionProperties(NULL, &total, NULL);
    if (result < 0) return result;
    uint32_t extra = device ? 0 : GUEST_EXTENSIONS;
    VkExtensionProperties *all = calloc(total + extra + 1, sizeof(*all));
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = device ? hostcall_vkEnumerateDeviceExtensionProperties(device, NULL, &total, all)
                    : hostcall_vkEnumerateInstanceExtensionProperties(NULL, &total, all);
    uint32_t kept = 0, written = 0;
    for (uint32_t i = 0; result >= 0 && i < total + extra; i++) {
        // A Linux loader as host offers some of the guest's extensions as well: only the guest's own count.
        const VkExtensionProperties *one = i < total ? &all[i] : &guest_extensions[i - total];
        if (i < total && (hidden_extension(one->extensionName) || guest_extension(one->extensionName))) continue;
        if (device && zink && !strcmp(one->extensionName, "VK_EXT_host_image_copy")) continue;
        if (device && zink && is_kosmickrisp() &&
            (!strcmp(one->extensionName, "VK_EXT_attachment_feedback_loop_layout") ||
             !strcmp(one->extensionName, "VK_EXT_attachment_feedback_loop_dynamic_state")))
            continue;
        // KosmicKrisp has no descriptor buffers: zink fills descriptor sets with templates there, which the host's
        // depth store prediction follows. PINGUIN_VK_NO_DESCRIPTOR_BUFFER=1 hides them from zink as the phone does;
        // not yet the default here: glbuf32 "ir" then draws one cell wrong in pc mode (Matrix 50062561071 and
        // 50065677020).
        if (device && zink && getenv("PINGUIN_VK_NO_DESCRIPTOR_BUFFER") &&
            !strcmp(one->extensionName, "VK_EXT_descriptor_buffer"))
            continue;
        if (device && zink_descriptor_pools && !strcmp(one->extensionName, "VK_KHR_push_descriptor")) continue;
        if (out && written < *count) out[written++] = *one;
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

// What Xlib reports of a refused request (XErrorEvent).
struct x_error {
    int type;
    void *display;
    unsigned long resource, serial;
    unsigned char error_code, request_code, minor_code;
};
typedef int (*x_handler)(void *display, struct x_error *error);

static int carry_on(void *display, struct x_error *error) {
    fprintf(stderr, "vulkan: the X server refused request %u.%u (error %u): the program is told and carries on\n",
            error->request_code, error->minor_code, error->error_code);
    return 0;
}

static int is_fex_gl_bridge(struct dl_phdr_info *info, size_t size, void *unused) {
    return strstr(info->dlpi_name, "libGL-host.so") != NULL;
}

// FEX's OpenGL bridge talks to the X server over a connection of its own, in this process, and the x86 program's error
// handler never hears what goes wrong there: Xlib's own handler would end the program. Any program that asks for a
// newer OpenGL than there is, meaning to carry on when refused, would die. PINGUIN_VK_CARRY_ON=1 does the same without the
// bridge, to check it.
static void keep_bridged_programs_alive(void) {
    if (!getenv("PINGUIN_VK_CARRY_ON") && !dl_iterate_phdr(is_fex_gl_bridge, NULL)) return;
    void *x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_NOLOAD);
    x_handler (*set)(x_handler) = x11 ? (x_handler (*)(x_handler))dlsym(x11, "XSetErrorHandler") : NULL;
    if (!set) return;
    // Setting none puts Xlib's own back and returns what was there: twice tells whether that already was Xlib's own.
    x_handler current = set(NULL), plain = set(NULL);
    set(current && current != plain ? current : carry_on);
}

VkResult vkCreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator,
                          VkInstance *instance) {
    if (info->enabledLayerCount) return VK_ERROR_LAYER_NOT_PRESENT;
    const char **names = calloc(info->enabledExtensionCount + 1, sizeof(*names));
    if (!names) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkInstanceCreateInfo host = *info;
    host.enabledExtensionCount = 0;
    host.ppEnabledExtensionNames = names;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
        const char *name = info->ppEnabledExtensionNames[i];
        if (hidden_extension(name)) {
            free(names);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        if (!guest_extension(name)) names[host.enabledExtensionCount++] = name;
    }
    // Debug callbacks chained into the create info are guest functions too: unlinked while the host reads it.
    struct { VkBaseInStructure *previous; const VkBaseInStructure *removed; } unlinked[8];
    int removed = 0;
    for (VkBaseInStructure *at = (VkBaseInStructure *)&host; at->pNext && removed < 8;) {
        const VkBaseInStructure *next = at->pNext;
        if (next->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT ||
            next->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT) {
            unlinked[removed].previous = at;
            unlinked[removed++].removed = next;
            at->pNext = next->pNext;
        } else {
            at = (VkBaseInStructure *)next;
        }
    }
    if (info->pApplicationInfo && info->pApplicationInfo->pEngineName &&
        !strcmp(info->pApplicationInfo->pEngineName, "mesa zink")) {
        zink = 1;
        // Without push descriptors zink keeps its descriptor sets in pools and updates them with templates. MoltenVK's
        // vkCmdPushDescriptorSetWithTemplateKHR cost about 1.9 us a call on an iPhone 16 Pro, its
        // vkUpdateDescriptorSetWithTemplate 0.1 us; on KosmicKrisp each push also forces a 2.2 KiB root-table upload
        // (~224 MB/s at 100k draws/s). Use descriptor pools by default on both drivers unless PINGUIN_ZINK_PUSH_DESCRIPTORS=1.
        zink_descriptor_pools = getenv("PINGUIN_ZINK_PUSH_DESCRIPTORS") == NULL;
        fprintf(stderr, "vulkan: zink (%s) using %s\n", is_kosmickrisp() ? "kosmickrisp" : "host",
                zink_descriptor_pools ? "descriptor pools" : "push descriptors");
        keep_bridged_programs_alive();
    }
    VkResult result = hostcall_vkCreateInstance(&host, NULL, instance);
    while (removed--) unlinked[removed].previous->pNext = unlinked[removed].removed;
    if (tracing()) fprintf(stderr, "vulkan: vkCreateInstance, %u extensions -> %d\n", host.enabledExtensionCount, result);
    free(names);
    return result;
}

// What zink is not offered of the host's driver. On MoltenVK, robustBufferAccess2 and mesh-based geometry shaders fail
// to compile for zink, and host image copies fail on depth buffers. On KosmicKrisp, robustBufferAccess2 adds per-access
// bounds checks and index-unroll compute passes, while hostImageCopy and attachment_feedback_loop_layout make zink set
// usage bits that disable Apple GPU lossless texture/framebuffer compression (kk_image_layout_can_optimize).
static void adjust_features(VkPhysicalDeviceFeatures *features, void *chain) {
    if (!zink) return;
    if (!is_kosmickrisp() && !getenv("PINGUIN_VK_GEOMETRY")) features->geometryShader = VK_FALSE;
    for (VkBaseOutStructure *at = chain; at; at = at->pNext) {
        if (at->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
            ((VkPhysicalDeviceRobustness2FeaturesEXT *)at)->robustBufferAccess2 = VK_FALSE;
        if (at->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES)
            ((VkPhysicalDeviceHostImageCopyFeatures *)at)->hostImageCopy = VK_FALSE;
        if (at->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES) {
            VkPhysicalDeviceVulkan14Features *v14 = (VkPhysicalDeviceVulkan14Features *)at;
            v14->hostImageCopy = VK_FALSE;
            if (zink_descriptor_pools) v14->pushDescriptor = VK_FALSE;
        }
    }
}

void vkGetPhysicalDeviceFeatures(VkPhysicalDevice physical, VkPhysicalDeviceFeatures *features) {
    hostcall_vkGetPhysicalDeviceFeatures(physical, features);
    adjust_features(features, NULL);
}

void vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physical, VkPhysicalDeviceFeatures2 *features) {
    hostcall_vkGetPhysicalDeviceFeatures2(physical, features);
    adjust_features(&features->features, features->pNext);
}

void vkGetPhysicalDeviceFeatures2KHR(VkPhysicalDevice physical, VkPhysicalDeviceFeatures2 *features) {
    hostcall_vkGetPhysicalDeviceFeatures2KHR(physical, features);
    adjust_features(&features->features, features->pNext);
}

VkResult vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                        const VkAllocationCallbacks *allocator, VkDevice *device) {
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
        if (hidden_extension(info->ppEnabledExtensionNames[i])) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult result = hostcall_vkCreateDevice(physical, info, NULL, device);
    if (tracing()) fprintf(stderr, "vulkan: vkCreateDevice -> %d\n", result);
    if (!result && info->queueCreateInfoCount)
        hostcall_wsi_device_created(*device, physical, info->pQueueCreateInfos[0].queueFamilyIndex);
    return result;
}

void vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *allocator) {
    if (!device) return;
    hostcall_wsi_device_destroyed(device);
    hostcall_vkDestroyDevice(device, NULL);
}

void vkGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
    hostcall_vkGetDeviceQueue(device, family, index, queue);
    hostcall_wsi_queue(*queue, device, family);
}

void vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *queue) {
    hostcall_vkGetDeviceQueue2(device, info, queue);
    hostcall_wsi_queue(*queue, device, info->queueFamilyIndex);
}

// One submission at a time: the window system submits inside vkAcquireNextImageKHR, which needs no lock on the queue,
// so a program may call it while another of its threads uses that queue (zink does).
static pthread_mutex_t submit_lock = PTHREAD_MUTEX_INITIALIZER;

static VkResult submitted(VkResult result) {
    pthread_mutex_unlock(&submit_lock);
    return result;
}

VkResult vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    pthread_mutex_lock(&submit_lock);
    return submitted(hostcall_vkQueueSubmit(queue, count, submits, fence));
}

VkResult vkQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    pthread_mutex_lock(&submit_lock);
    return submitted(hostcall_vkQueueSubmit2(queue, count, submits, fence));
}

VkResult vkQueueSubmit2KHR(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    pthread_mutex_lock(&submit_lock);
    return submitted(hostcall_vkQueueSubmit2KHR(queue, count, submits, fence));
}

VkResult vkQueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo *binds, VkFence fence) {
    pthread_mutex_lock(&submit_lock);
    return submitted(hostcall_vkQueueBindSparse(queue, count, binds, fence));
}

// zink splits a varying a fragment shader reads in part, and MoltenVK then makes Metal refuse the shader
// (vk/merge_inputs.c).
VkResult vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *info,
                              const VkAllocationCallbacks *allocator, VkShaderModule *module) {
    size_t words = 0;
    int merge = zink && (!is_kosmickrisp() || getenv("PINGUIN_VK_MERGE_INPUTS") != NULL);
    uint32_t *merged = merge ? pinguin_spirv_merge_inputs(info->pCode, info->codeSize / 4, &words) : NULL;
    VkShaderModuleCreateInfo host = *info;
    if (merged) {
        host.pCode = merged;
        host.codeSize = words * 4;
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "vulkan: merging shader inputs that share a location\n");
    }
    VkResult result = hostcall_vkCreateShaderModule(device, &host, NULL, module);
    free(merged);
    return result;
}

// A pipeline that was never created would fault inside the host's driver, which takes the whole app with it: the
// program ends instead, as it would on a driver of its own.
void vkCmdBindPipeline(VkCommandBuffer commands, VkPipelineBindPoint point, VkPipeline pipeline) {
    if (!pipeline) {
        fprintf(stderr, "vulkan: a pipeline that was never created was bound (did creating it fail?): stopping\n");
        abort();
    }
    hostcall_vkCmdBindPipeline(commands, point, pipeline);
}

// Loader functions implemented directly in this library even when the host is a raw Vulkan ICD (KosmicKrisp) that
// does not export layer queries or vkGetInstanceProcAddr itself.
static int guest_loader_function(const char *name) {
    return !strcmp(name, "vkGetInstanceProcAddr") || !strcmp(name, "vkGetDeviceProcAddr") ||
           !strcmp(name, "vkEnumerateInstanceLayerProperties") || !strcmp(name, "vkEnumerateDeviceLayerProperties");
}

// This library's own entry point for a function the host has, or that the guest implements; NULL otherwise. With a
// device, only what that device has.
static PFN_vkVoidFunction find(VkDevice device, const char *name) {
    int low = 0, high = PINGUIN_VK_COUNT - 1;
    while (low <= high) {
        int middle = (low + high) / 2;
        int order = strcmp(name, pinguin_vk_functions[middle].name);
        if (!order) {
            int there = pinguin_vk_functions[middle].guest || guest_loader_function(name) ||
                        (device ? hostcall_vk_device_has(device, middle) : hostcall_vk_has(middle));
            return there ? (PFN_vkVoidFunction)hostcall_vk_entries[middle] : NULL;
        }
        if (order < 0) high = middle - 1;
        else low = middle + 1;
    }
    return hostcall_wsi_lookup(name);
}

static PFN_vkVoidFunction lookup(VkDevice device, const char *name) {
    PFN_vkVoidFunction found = find(device, name);
    if (tracing()) fprintf(stderr, "vulkan: asked for %s%s\n", name, found ? "" : ": none");
    return found;
}

PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char *name) {
    return lookup(VK_NULL_HANDLE, name);
}

PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char *name) {
    return lookup(device, name);
}
