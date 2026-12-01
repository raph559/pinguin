// The window system of the guest's Vulkan. The host has no X windows, so surfaces and swapchains are made here: a
// swapchain's images are ordinary images, and presenting copies one into memory and puts it into the X window, as the
// guest's libEGL does (gl/guest_egl.c). A window that fills the X screen is shown by the host app instead, straight
// from the image on the GPU (mdh_vk_present, md_native_set_presenter). Not handled yet: window resizes and Wayland.
#define _GNU_SOURCE
#include "guest_wsi.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- the few XCB calls used, resolved at run time so programs without windows do not need libxcb ----

typedef struct xcb_connection_t xcb_connection_t;
typedef struct { unsigned int sequence; } xcb_cookie;
typedef struct {
    uint8_t response_type, depth;
    uint16_t sequence;
    uint32_t length, root;
    int16_t x, y;
    uint16_t width, height, border_width;
    uint8_t pad[2];
} xcb_geometry;

static struct {
    xcb_cookie (*get_geometry)(xcb_connection_t *, uint32_t);
    xcb_geometry *(*get_geometry_reply)(xcb_connection_t *, xcb_cookie, void **);
    uint32_t (*generate_id)(xcb_connection_t *);
    xcb_cookie (*create_gc)(xcb_connection_t *, uint32_t, uint32_t, uint32_t, const void *);
    xcb_cookie (*free_gc)(xcb_connection_t *, uint32_t);
    xcb_cookie (*put_image)(xcb_connection_t *, uint8_t, uint32_t, uint32_t, uint16_t, uint16_t, int16_t, int16_t,
                            uint8_t, uint8_t, uint32_t, const uint8_t *);
    uint32_t (*maximum_request_length)(xcb_connection_t *);
    int (*flush)(xcb_connection_t *);
    int (*has_error)(xcb_connection_t *);
} X;
static pthread_once_t x_once = PTHREAD_ONCE_INIT;
static int x_ready;

static void load_xcb(void) {
    void *lib = dlopen("libxcb.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) return;
    X.get_geometry = dlsym(lib, "xcb_get_geometry");
    X.get_geometry_reply = dlsym(lib, "xcb_get_geometry_reply");
    X.generate_id = dlsym(lib, "xcb_generate_id");
    X.create_gc = dlsym(lib, "xcb_create_gc");
    X.free_gc = dlsym(lib, "xcb_free_gc");
    X.put_image = dlsym(lib, "xcb_put_image");
    X.maximum_request_length = dlsym(lib, "xcb_get_maximum_request_length");
    X.flush = dlsym(lib, "xcb_flush");
    X.has_error = dlsym(lib, "xcb_connection_has_error");
    x_ready = X.get_geometry && X.get_geometry_reply && X.generate_id && X.create_gc && X.free_gc && X.put_image &&
              X.maximum_request_length && X.flush && X.has_error;
}

static int have_xcb(void) {
    pthread_once(&x_once, load_xcb);
    return x_ready;
}

// ---- devices and queues ----

enum { MAX_DEVICES = 8, MAX_QUEUES = 64, MIN_IMAGES = 2, MAX_IMAGES = 8, MAX_POOLS = 4 };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct device { VkDevice handle; VkPhysicalDevice physical; VkQueue queue; } devices[MAX_DEVICES];
static struct queue { VkQueue handle; VkDevice device; uint32_t family; } queues[MAX_QUEUES];

static struct device find_device(VkDevice handle) {
    struct device found = {0};
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].handle == handle) found = devices[i];
    pthread_mutex_unlock(&lock);
    return found;
}

static struct queue find_queue(VkQueue handle) {
    struct queue found = {0};
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_QUEUES; i++)
        if (queues[i].handle == handle) found = queues[i];
    pthread_mutex_unlock(&lock);
    return found;
}

void mdh_wsi_queue(VkQueue handle, VkDevice device, uint32_t family) {
    if (!handle) return;
    pthread_mutex_lock(&lock);
    int slot = -1;
    for (int i = 0; i < MAX_QUEUES; i++) {
        if (queues[i].handle == handle) { slot = i; break; }
        if (slot < 0 && !queues[i].handle) slot = i;
    }
    if (slot >= 0) queues[slot] = (struct queue){handle, device, family};
    pthread_mutex_unlock(&lock);
}

void mdh_wsi_device_created(VkDevice handle, VkPhysicalDevice physical, uint32_t family) {
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(handle, family, 0, &queue);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].handle) continue;
        devices[i] = (struct device){handle, physical, queue};
        break;
    }
    pthread_mutex_unlock(&lock);
}

void mdh_wsi_device_destroyed(VkDevice handle) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_DEVICES; i++)
        if (devices[i].handle == handle) devices[i] = (struct device){0};
    for (int i = 0; i < MAX_QUEUES; i++)
        if (queues[i].device == handle) queues[i] = (struct queue){0};
    pthread_mutex_unlock(&lock);
}

// ---- surfaces ----

struct surface {
    xcb_connection_t *connection;
    uint32_t window, gc;
};

static VkResult new_surface(xcb_connection_t *connection, uint32_t window, VkSurfaceKHR *out) {
    if (!connection || !have_xcb()) return VK_ERROR_INITIALIZATION_FAILED;
    struct surface *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->connection = connection;
    s->window = window;
    *out = (VkSurfaceKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

static struct surface *surface_of(VkSurfaceKHR handle) { return (struct surface *)(uintptr_t)handle; }

uint32_t mdh_vk_present(VkImage image, uint32_t width, uint32_t height);

// Whether the window is as large as its screen: then the host app shows its frames itself.
static int fills_screen(const struct surface *s, uint32_t width, uint32_t height) {
    xcb_geometry *g = X.get_geometry_reply(s->connection, X.get_geometry(s->connection, s->window), NULL);
    if (!g) return 0;
    uint32_t root = g->root;
    free(g);
    g = X.get_geometry_reply(s->connection, X.get_geometry(s->connection, root), NULL);
    if (!g) return 0;
    int fills = g->width == width && g->height == height;
    free(g);
    return fills;
}

static int window_size(const struct surface *s, uint32_t *width, uint32_t *height, uint8_t *depth) {
    xcb_geometry *g = X.get_geometry_reply(s->connection, X.get_geometry(s->connection, s->window), NULL);
    if (!g) return 0;
    *width = g->width;
    *height = g->height;
    if (depth) *depth = g->depth;
    free(g);
    return 1;
}

// The XCB and Xlib create infos, from vulkan_xcb.h and vulkan_xlib.h.
struct xcb_surface_info { VkStructureType type; const void *next; VkFlags flags; xcb_connection_t *connection; uint32_t window; };
struct xlib_surface_info { VkStructureType type; const void *next; VkFlags flags; void *display; unsigned long window; };

// vulkan_core.h does not declare these: they are vulkan_xcb.h's and vulkan_xlib.h's.
VkResult vkCreateXcbSurfaceKHR(VkInstance instance, const struct xcb_surface_info *info,
                               const VkAllocationCallbacks *allocator, VkSurfaceKHR *out) {
    return new_surface(info->connection, info->window, out);
}

VkResult vkCreateXlibSurfaceKHR(VkInstance instance, const struct xlib_surface_info *info,
                                const VkAllocationCallbacks *allocator, VkSurfaceKHR *out) {
    void *lib = dlopen("libX11-xcb.so.1", RTLD_NOW | RTLD_GLOBAL);
    xcb_connection_t *(*connection)(void *) =
        lib ? (xcb_connection_t * (*)(void *))dlsym(lib, "XGetXCBConnection") : NULL;
    return new_surface(connection ? connection(info->display) : NULL, (uint32_t)info->window, out);
}

VkBool32 vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice physical, uint32_t family,
                                                      xcb_connection_t *connection, uint32_t visual) {
    return VK_TRUE;
}

VkBool32 vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice physical, uint32_t family, void *display,
                                                       unsigned long visual) {
    return VK_TRUE;
}

PFN_vkVoidFunction mdh_wsi_lookup(const char *name) {
    if (!strcmp(name, "vkCreateXcbSurfaceKHR")) return (PFN_vkVoidFunction)vkCreateXcbSurfaceKHR;
    if (!strcmp(name, "vkCreateXlibSurfaceKHR")) return (PFN_vkVoidFunction)vkCreateXlibSurfaceKHR;
    if (!strcmp(name, "vkGetPhysicalDeviceXcbPresentationSupportKHR"))
        return (PFN_vkVoidFunction)vkGetPhysicalDeviceXcbPresentationSupportKHR;
    if (!strcmp(name, "vkGetPhysicalDeviceXlibPresentationSupportKHR"))
        return (PFN_vkVoidFunction)vkGetPhysicalDeviceXlibPresentationSupportKHR;
    return NULL;
}

void vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR handle, const VkAllocationCallbacks *allocator) {
    struct surface *s = surface_of(handle);
    if (!s) return;
    if (s->gc && !X.has_error(s->connection)) X.free_gc(s->connection, s->gc);
    free(s);
}

VkResult vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physical, uint32_t family, VkSurfaceKHR surface,
                                              VkBool32 *supported) {
    *supported = VK_TRUE;
    return VK_SUCCESS;
}

VkResult vkGetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physical, VkSurfaceKHR surface,
                                                   VkSurfaceCapabilitiesKHR *out) {
    VkExtent2D size;
    if (!window_size(surface_of(surface), &size.width, &size.height, NULL)) return VK_ERROR_SURFACE_LOST_KHR;
    *out = (VkSurfaceCapabilitiesKHR){
        .minImageCount = MIN_IMAGES, .maxImageCount = MAX_IMAGES, .currentExtent = size, .minImageExtent = size,
        .maxImageExtent = size, .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    return VK_SUCCESS;
}

// The counting and filling calls of a list with one element.
#define ONE(count, out, value)                  \
    do {                                        \
        if (!(out)) { *(count) = 1; return VK_SUCCESS; } \
        if (!*(count)) return VK_INCOMPLETE;    \
        *(count) = 1;                           \
        (out)[0] = (value);                     \
        return VK_SUCCESS;                      \
    } while (0)

// One format: its bytes go into the X image as they are.
VkResult vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical, VkSurfaceKHR surface, uint32_t *count,
                                              VkSurfaceFormatKHR *out) {
    ONE(count, out, ((VkSurfaceFormatKHR){VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}));
}

VkResult vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physical, VkSurfaceKHR surface, uint32_t *count,
                                                   VkPresentModeKHR *out) {
    ONE(count, out, VK_PRESENT_MODE_FIFO_KHR);
}

VkResult vkGetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice physical, VkSurfaceKHR surface, uint32_t *count,
                                                 VkRect2D *out) {
    VkRect2D whole = {0};
    if (!window_size(surface_of(surface), &whole.extent.width, &whole.extent.height, NULL))
        return VK_ERROR_SURFACE_LOST_KHR;
    ONE(count, out, whole);
}

VkResult vkGetDeviceGroupPresentCapabilitiesKHR(VkDevice device, VkDeviceGroupPresentCapabilitiesKHR *out) {
    memset(out->presentMask, 0, sizeof(out->presentMask));
    out->presentMask[0] = 1;
    out->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

VkResult vkGetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface,
                                                VkDeviceGroupPresentModeFlagsKHR *modes) {
    *modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

// ---- swapchains ----

struct image {
    VkImage image;
    VkDeviceMemory memory, copy_memory;
    VkBuffer copy;
    const uint8_t *pixels;
    VkCommandBuffer commands;  // copies the image to `copy`, for queue family `family`
    uint32_t family;
    int acquired;
    VkFence rendered;  // signalled once the queue is past a present's semaphores (frames shown from the GPU)
};

struct swapchain {
    VkDevice device;
    struct surface *surface;
    uint32_t width, height, count, next;
    uint8_t depth;
    VkFence fence;
    struct { uint32_t family; VkCommandPool pool; } pools[MAX_POOLS];
    struct image images[MAX_IMAGES];
    uint64_t presented_at, report_at, reported;  // nanoseconds, and frames since the last report
    uint64_t presenting;                         // nanoseconds spent copying and sending them
    uint64_t last_frame, longest_gap, slow_frames;  // between presents: the last one's time, the longest wait, and how
                                                    // many waits passed 100 ms (freezes an average hides)
    int direct;  // frames go to the host app from the GPU (fills_screen), not through the X server
    // Once the first such frame was shown (on the program's thread), the others are shown by a thread of the
    // swapchain's own, in order, as each is rendered: the program draws the next frame meanwhile.
    int shower_running, stopping;
    pthread_t shower;
    pthread_mutex_t lock;
    pthread_cond_t queued;
    uint32_t queue[MAX_IMAGES], head, length;
};

static struct swapchain *swapchain_of(VkSwapchainKHR handle) { return (struct swapchain *)(uintptr_t)handle; }

static uint32_t memory_type(VkPhysicalDevice physical, uint32_t allowed, VkMemoryPropertyFlags needed,
                            VkMemoryPropertyFlags preferred) {
    VkPhysicalDeviceMemoryProperties memories;
    vkGetPhysicalDeviceMemoryProperties(physical, &memories);
    uint32_t found = UINT32_MAX;
    for (uint32_t i = 0; i < memories.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = memories.memoryTypes[i].propertyFlags;
        if (!(allowed & (1u << i)) || (flags & needed) != needed) continue;
        if ((flags & preferred) == preferred) return i;
        if (found == UINT32_MAX) found = i;
    }
    return found;
}

static VkResult allocate(VkDevice device, VkPhysicalDevice physical, const VkMemoryRequirements *needs,
                         VkMemoryPropertyFlags needed, VkMemoryPropertyFlags preferred, VkDeviceMemory *out) {
    uint32_t type = memory_type(physical, needs->memoryTypeBits, needed, preferred);
    if (type == UINT32_MAX) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs->size,
                                 .memoryTypeIndex = type};
    return vkAllocateMemory(device, &info, NULL, out);
}

static VkResult make_image(struct swapchain *s, VkPhysicalDevice physical, const VkSwapchainCreateInfoKHR *info,
                           struct image *out) {
    VkImageCreateInfo image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = info->imageFormat,
        .extent = {s->width, s->height, 1}, .mipLevels = 1, .arrayLayers = info->imageArrayLayers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        // Copied out (the X server's way), or read by a shader (the iOS app enlarges a frame with MetalFX).
        .usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = info->imageSharingMode,
        .queueFamilyIndexCount = info->queueFamilyIndexCount, .pQueueFamilyIndices = info->pQueueFamilyIndices};
    VkResult r = vkCreateImage(s->device, &image, NULL, &out->image);
    if (r) return r;
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(s->device, out->image, &needs);
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    r = vkCreateFence(s->device, &fence, NULL, &out->rendered);
    if (r) return r;
    r = allocate(s->device, physical, &needs, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &out->memory);
    if (!r) r = vkBindImageMemory(s->device, out->image, out->memory, 0);
    if (r) return r;
    VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                 .size = (VkDeviceSize)s->width * s->height * 4,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    r = vkCreateBuffer(s->device, &buffer, NULL, &out->copy);
    if (r) return r;
    vkGetBufferMemoryRequirements(s->device, out->copy, &needs);
    // Cached memory, since the CPU reads every pixel of it.
    r = allocate(s->device, physical, &needs,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &out->copy_memory);
    if (!r) r = vkBindBufferMemory(s->device, out->copy, out->copy_memory, 0);
    if (!r) r = vkMapMemory(s->device, out->copy_memory, 0, VK_WHOLE_SIZE, 0, (void **)&out->pixels);
    return r;
}

void vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR handle, const VkAllocationCallbacks *allocator) {
    struct swapchain *s = swapchain_of(handle);
    if (!s) return;
    if (s->shower_running) {  // it shows the frames still queued, then ends
        pthread_mutex_lock(&s->lock);
        s->stopping = 1;
        pthread_cond_signal(&s->queued);
        pthread_mutex_unlock(&s->lock);
        pthread_join(s->shower, NULL);
    }
    pthread_cond_destroy(&s->queued);
    pthread_mutex_destroy(&s->lock);
    for (uint32_t i = 0; i < s->count; i++) {
        struct image *image = &s->images[i];
        vkDestroyFence(device, image->rendered, NULL);
        vkDestroyBuffer(device, image->copy, NULL);
        vkFreeMemory(device, image->copy_memory, NULL);
        vkDestroyImage(device, image->image, NULL);
        vkFreeMemory(device, image->memory, NULL);
    }
    for (int i = 0; i < MAX_POOLS; i++)
        if (s->pools[i].pool) vkDestroyCommandPool(device, s->pools[i].pool, NULL);
    vkDestroyFence(device, s->fence, NULL);
    free(s);
}

VkResult vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                              const VkAllocationCallbacks *allocator, VkSwapchainKHR *out) {
    struct device d = find_device(device);
    if (!d.handle) return VK_ERROR_INITIALIZATION_FAILED;
    struct swapchain *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->device = device;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->queued, NULL);
    s->surface = surface_of(info->surface);
    s->width = info->imageExtent.width;
    s->height = info->imageExtent.height;
    s->count = info->minImageCount < MIN_IMAGES ? MIN_IMAGES
             : info->minImageCount > MAX_IMAGES ? MAX_IMAGES : info->minImageCount;
    uint32_t width, height;
    if (!window_size(s->surface, &width, &height, &s->depth)) {
        free(s);
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    if (!s->surface->gc) {
        s->surface->gc = X.generate_id(s->surface->connection);
        X.create_gc(s->surface->connection, s->surface->gc, s->surface->window, 0, NULL);
    }
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkResult r = vkCreateFence(device, &fence, NULL, &s->fence);
    for (uint32_t i = 0; !r && i < s->count; i++) r = make_image(s, d.physical, info, &s->images[i]);
    if (r) {
        vkDestroySwapchainKHR(device, (VkSwapchainKHR)(uintptr_t)s, NULL);
        return r;
    }
    s->direct = s->width == width && s->height == height && fills_screen(s->surface, width, height) &&
                !getenv("MD_VK_THROUGH_X");
    if (getenv("MD_VK_STATS"))
        fprintf(stderr, "vulkan: swapchain of %u images, %ux%u, depth %u%s\n", s->count, s->width, s->height, s->depth,
                s->direct ? ", shown by the app from the GPU" : "");
    *out = (VkSwapchainKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

VkResult vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR handle, uint32_t *count, VkImage *out) {
    struct swapchain *s = swapchain_of(handle);
    if (!out) { *count = s->count; return VK_SUCCESS; }
    uint32_t n = *count < s->count ? *count : s->count;
    for (uint32_t i = 0; i < n; i++) out[i] = s->images[i].image;
    *count = n;
    return n < s->count ? VK_INCOMPLETE : VK_SUCCESS;
}

// Which images are acquired: zink presents on a thread of its own while the program acquires on another.
static pthread_mutex_t images_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t image_freed = PTHREAD_COND_INITIALIZER;

// Takes a free image, waiting up to `timeout` nanoseconds for one to be presented. Returns -1 when there is none.
static int take_image(struct swapchain *s, uint64_t timeout) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    uint64_t nanoseconds = (uint64_t)until.tv_nsec + timeout % 1000000000u;
    until.tv_sec += (time_t)(timeout / 1000000000u + nanoseconds / 1000000000u);
    until.tv_nsec = (long)(nanoseconds % 1000000000u);
    int found = -1, expired = !timeout;
    pthread_mutex_lock(&images_lock);
    for (;;) {
        for (uint32_t i = 0; i < s->count && found < 0; i++) {
            uint32_t k = (s->next + i) % s->count;
            if (!s->images[k].acquired) found = (int)k;
        }
        if (found >= 0 || expired) break;
        // A timeout too long to express as a date is no timeout.
        if (timeout > UINT64_MAX / 2) pthread_cond_wait(&image_freed, &images_lock);
        else expired = pthread_cond_timedwait(&image_freed, &images_lock, &until) != 0;
    }
    if (found >= 0) {
        s->images[found].acquired = 1;
        s->next = ((uint32_t)found + 1) % s->count;
    }
    pthread_mutex_unlock(&images_lock);
    return found;
}

static void free_image(struct image *image) {
    pthread_mutex_lock(&images_lock);
    image->acquired = 0;
    pthread_cond_broadcast(&image_freed);
    pthread_mutex_unlock(&images_lock);
}

// Every image is free again as soon as it has been presented, so acquiring only picks one and has the device's queue
// signal what the app waits on.
VkResult vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR handle, uint64_t timeout, VkSemaphore semaphore,
                               VkFence fence, uint32_t *index) {
    struct swapchain *s = swapchain_of(handle);
    int k = take_image(s, timeout);
    if (k < 0) return timeout ? VK_TIMEOUT : VK_NOT_READY;
    if (semaphore || fence) {
        struct device d = find_device(device);
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .signalSemaphoreCount = 1,
                               .pSignalSemaphores = &semaphore};
        VkResult r = vkQueueSubmit(d.queue, semaphore ? 1 : 0, semaphore ? &submit : NULL, fence);
        if (r) {
            free_image(&s->images[k]);
            return r;
        }
    }
    *index = (uint32_t)k;
    return VK_SUCCESS;
}

VkResult vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *info, uint32_t *index) {
    return vkAcquireNextImageKHR(device, info->swapchain, info->timeout, info->semaphore, info->fence, index);
}

static VkCommandPool pool_for(struct swapchain *s, uint32_t family) {
    for (int i = 0; i < MAX_POOLS; i++) {
        if (s->pools[i].pool && s->pools[i].family == family) return s->pools[i].pool;
        if (s->pools[i].pool) continue;
        VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                        .queueFamilyIndex = family};
        if (vkCreateCommandPool(s->device, &info, NULL, &s->pools[i].pool)) return VK_NULL_HANDLE;
        s->pools[i].family = family;
        return s->pools[i].pool;
    }
    return VK_NULL_HANDLE;
}

// The commands copying image `image` into its buffer. The app leaves it ready to present and gets it back so.
static VkResult record(struct swapchain *s, struct image *image, uint32_t family) {
    if (image->commands && image->family == family) return VK_SUCCESS;
    VkCommandPool pool = pool_for(s, family);
    if (!pool) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                              .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                              .commandBufferCount = 1};
    VkCommandBuffer commands;
    VkResult r = vkAllocateCommandBuffers(s->device, &allocation, &commands);
    if (r) return r;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    r = vkBeginCommandBuffer(commands, &begin);
    if (r) return r;
    VkImageMemoryBarrier to_source = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image->image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                         NULL, 1, &to_source);
    VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {s->width, s->height, 1}};
    vkCmdCopyImageToBuffer(commands, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image->copy, 1, &region);
    VkImageMemoryBarrier to_present = to_source;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkBufferMemoryBarrier to_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = image->copy, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &to_host, 1,
                         &to_present);
    r = vkEndCommandBuffer(commands);
    if (r) return r;
    image->commands = commands;
    image->family = family;
    return VK_SUCCESS;
}

// A request larger than the server's limit would close the connection: rows go in strips.
static void put(struct swapchain *s, const uint8_t *pixels) {
    xcb_connection_t *c = s->surface->connection;
    uint32_t stride = s->width * 4;
    uint64_t limit = (uint64_t)X.maximum_request_length(c) * 4;
    uint32_t rows = limit > stride + 64 ? (uint32_t)((limit - 64) / stride) : 1;
    for (uint32_t y = 0; y < s->height; y += rows) {
        uint32_t n = s->height - y < rows ? s->height - y : rows;
        X.put_image(c, 2 /* ZPixmap */, s->surface->window, s->surface->gc, (uint16_t)s->width, (uint16_t)n, 0,
                    (int16_t)y, 0, s->depth, n * stride, pixels + (size_t)y * stride);
    }
    X.flush(c);
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// The screen's refresh rate: MD_DISPLAY_HZ, which the app sets (120 on iPhones with ProMotion), else 60. 0 (the app's
// bench) presents without waiting, so a program draws as fast as it can whatever the screen's rate.
#define UNPACED 0xffffffffu
static unsigned display_hz(void) {
    static unsigned hz;
    if (!hz) {
        const char *v = getenv("MD_DISPLAY_HZ");
        unsigned n = v ? (unsigned)strtoul(v, NULL, 10) : 0;
        hz = v && v[0] == '0' && !v[1] ? UNPACED : n >= 24 && n <= 240 ? n : 60;
    }
    return hz;
}

// FIFO presentation: at most one frame per refresh of the screen, so a program does not draw frames nobody sees.
// Frames are due on a fixed schedule: a late wake-up does not push the later ones back, which lowered the rate to
// about 53 a second on the iPhone. A frame a whole period late starts the schedule over.
static void pace(struct swapchain *s) {
    const uint64_t period = display_hz() == UNPACED ? 0 : 1000000000u / display_hz();
    uint64_t due = s->presented_at + period, now = now_ns();
    if (now < due) {
        struct timespec until = {(time_t)(due / 1000000000u), (long)(due % 1000000000u)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
    }
    s->presented_at = now < due + period ? due : now;
    if (!getenv("MD_VK_STATS")) return;
    now = now_ns();
    if (!s->report_at) s->report_at = now;
    if (s->last_frame) {
        uint64_t gap = now - s->last_frame;
        if (gap > s->longest_gap) s->longest_gap = gap;
        if (gap > 100000000u) s->slow_frames++;
        // Pinguin's profiler then says what the threads did over that wait (MD_SYS_STALL); elsewhere, ENOSYS.
        if (gap > 150000000u) {
            register uint64_t x0 __asm__("x0") = gap;
            register uint64_t x8 __asm__("x8") = 0x4d45;
            __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
        }
    }
    s->last_frame = now;
    s->reported++;
    uint64_t since = now - s->report_at;
    if (since < 5000000000u) return;
    fprintf(stderr, "vulkan: presented %llu frames, %.1f per second, %.1f ms each to %s; longest wait "
                    "%.0f ms, %llu over 100 ms\n",
            (unsigned long long)s->reported, (double)s->reported * 1e9 / (double)since,
            (double)__atomic_exchange_n(&s->presenting, 0, __ATOMIC_RELAXED) / (double)s->reported / 1e6,
            s->direct ? "show" : "copy and send",
            (double)s->longest_gap / 1e6,
            (unsigned long long)s->slow_frames);
    s->report_at = now;
    s->reported = 0;
    s->longest_gap = 0;
    s->slow_frames = 0;
}

// The swapchain's shower: each queued frame, once rendered, goes to the app from the GPU; then its image is free.
static void *show_frames(void *argument) {
    struct swapchain *s = argument;
    for (;;) {
        pthread_mutex_lock(&s->lock);
        while (!s->length && !s->stopping) pthread_cond_wait(&s->queued, &s->lock);
        if (!s->length) {
            pthread_mutex_unlock(&s->lock);
            return NULL;
        }
        struct image *image = &s->images[s->queue[s->head]];
        s->head = (s->head + 1) % MAX_IMAGES;
        s->length--;
        pthread_mutex_unlock(&s->lock);
        uint64_t began = now_ns();
        if (!vkWaitForFences(s->device, 1, &image->rendered, VK_TRUE, 5000000000u)) {
            vkResetFences(s->device, 1, &image->rendered);
            mdh_vk_present(image->image, s->width, s->height);
        }
        __atomic_fetch_add(&s->presenting, now_ns() - began, __ATOMIC_RELAXED);
        free_image(image);
    }
}

VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info) {
    struct queue q = find_queue(queue);
    uint32_t n = info->swapchainCount, waits = info->waitSemaphoreCount;
    if (!q.handle || !n || n > MAX_IMAGES || waits > 64) return VK_ERROR_DEVICE_LOST;
    VkCommandBuffer commands[MAX_IMAGES];
    VkPipelineStageFlags stages[64];
    for (uint32_t i = 0; i < waits; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    for (uint32_t i = 0; i < n; i++) {
        struct swapchain *s = swapchain_of(info->pSwapchains[i]);
        struct image *image = &s->images[info->pImageIndices[i]];
        VkResult r = record(s, image, q.family);
        if (r) return r;
        commands[i] = image->commands;
    }
    struct swapchain *first = swapchain_of(info->pSwapchains[0]);
    uint64_t began = now_ns();
    if (n == 1 && first->direct && first->shower_running) {
        // Rendered once the queue gets past the waits; the shower then has the app copy it on the GPU.
        struct image *image = &first->images[info->pImageIndices[0]];
        VkSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                             .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = stages};
        VkResult r = vkQueueSubmit(queue, 1, &wait, image->rendered);
        if (r) return r;
        pthread_mutex_lock(&first->lock);
        first->queue[(first->head + first->length) % MAX_IMAGES] = info->pImageIndices[0];
        first->length++;
        pthread_cond_signal(&first->queued);
        pthread_mutex_unlock(&first->lock);
        if (info->pResults) info->pResults[0] = VK_SUCCESS;
        pace(first);
        return VK_SUCCESS;
    }
    if (n == 1 && first->direct) {
        // The first frame, on this thread: rendered once the queue gets past the waits, the app then copies the image
        // on the GPU. Shown, the next ones go to the shower.
        struct image *image = &first->images[info->pImageIndices[0]];
        VkSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                             .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = stages};
        VkResult r = vkQueueSubmit(queue, 1, &wait, first->fence);
        if (!r) r = vkWaitForFences(first->device, 1, &first->fence, VK_TRUE, 5000000000u);
        if (r) return r == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : r;
        vkResetFences(first->device, 1, &first->fence);
        waits = 0;  // waited for already, should the frame go through X after all
        if (mdh_vk_present(image->image, first->width, first->height)) {
            free_image(image);
            if (info->pResults) info->pResults[0] = VK_SUCCESS;
            first->shower_running = !pthread_create(&first->shower, NULL, show_frames, first);
            first->presenting += now_ns() - began;
            pace(first);
            return VK_SUCCESS;
        }
        first->direct = 0;  // no app shows frames (the PC's tests): through the X server from now on
    }
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                           .pWaitSemaphores = waits ? info->pWaitSemaphores : NULL, .pWaitDstStageMask = stages,
                           .commandBufferCount = n, .pCommandBuffers = commands};
    VkResult r = vkQueueSubmit(queue, 1, &submit, first->fence);
    if (!r) r = vkWaitForFences(first->device, 1, &first->fence, VK_TRUE, 5000000000u);
    if (r) return r == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : r;
    vkResetFences(first->device, 1, &first->fence);
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        struct swapchain *s = swapchain_of(info->pSwapchains[i]);
        struct image *image = &s->images[info->pImageIndices[i]];
        VkResult one = VK_SUCCESS;
        if (X.has_error(s->surface->connection)) one = VK_ERROR_SURFACE_LOST_KHR;
        else put(s, image->pixels);
        free_image(image);
        if (info->pResults) info->pResults[i] = one;
        if (one) result = one;
    }
    first->presenting += now_ns() - began;
    pace(first);
    return result;
}
