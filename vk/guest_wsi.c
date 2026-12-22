// The window system of the guest's Vulkan. The host has no X windows, so surfaces and swapchains are made here: a
// swapchain's images are ordinary images, and presenting copies one into memory and puts it into the X window, as the
// guest's libEGL does (gl/guest_egl.c). A window that fills the X screen is shown by the host app instead, straight
// from the image on the GPU (hostcall_vk_present, pinguin_native_set_presenter). Window resizes return VK_ERROR_OUT_OF_DATE_KHR
// on acquire so clients recreate their swapchain; Wayland is not handled yet.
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
static struct device { VkDevice handle; VkPhysicalDevice physical; VkQueue queue; uint32_t family; } devices[MAX_DEVICES];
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

void hostcall_wsi_queue(VkQueue handle, VkDevice device, uint32_t family) {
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

void hostcall_wsi_device_created(VkDevice handle, VkPhysicalDevice physical, uint32_t family) {
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(handle, family, 0, &queue);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (devices[i].handle) continue;
        devices[i] = (struct device){handle, physical, queue, family};
        break;
    }
    pthread_mutex_unlock(&lock);
}

void hostcall_wsi_device_destroyed(VkDevice handle) {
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

// 0 when the host app will not show the frame; 1 when it showed it; 10 to 240 when it showed it and asks for frames at
// that rate from now on (pinguin_native_set_pace: the rate shown or frame generation's multiplier changed while the
// program runs); 255 when it showed it and the program keeps its own rate. Bits 8-23
// and 31 carry more (note_pace).
uint32_t hostcall_vk_present(VkImage image, uint32_t width, uint32_t height);

// For the app's frame generation (vk/host_vk.c): the depth image a frame of width x height drew most into, 1 and *out,
// or 0 (no depth wanted, or none drawn into); and the copy of it that goes with the next frame shown, or none.
struct frame_depth {
    uint64_t image;
    uint32_t format, width, height, layout, flags;
};
uint32_t hostcall_vk_frame_depth(struct frame_depth *out, VkImage shown, uint32_t width, uint32_t height);
uint32_t hostcall_vk_present_depth(VkImage image, uint32_t flags);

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

PFN_vkVoidFunction hostcall_wsi_lookup(const char *name) {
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

// Both UNORM and sRGB BGRA8: their bytes go into the X image and Metal display as they are. UNORM stays first so
// callers picking formats[0] keep the existing default; sRGB-aware engines (Unity linear, Godot, DXVK, vkd3d) pick sRGB.
VkResult vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical, VkSurfaceKHR surface, uint32_t *count,
                                              VkSurfaceFormatKHR *out) {
    static const VkSurfaceFormatKHR formats[] = {
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    };
    const uint32_t total = (uint32_t)(sizeof(formats) / sizeof(formats[0]));
    if (!out) {
        *count = total;
        return VK_SUCCESS;
    }
    uint32_t n = *count < total ? *count : total;
    for (uint32_t i = 0; i < n; i++) out[i] = formats[i];
    *count = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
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
    VkCommandPool copy_pool;
    uint32_t family;
    int acquired;
    VkFence rendered;  // signalled once the queue is past a present's semaphores (frames shown from the GPU)
    // The frame's depth, copied after it on the queue (depth_copy): the copy, the commands that make it, from what, and
    // the flags host_present_depth passes on, 0 when this frame has none. With PINGUIN_TEST_DEPTH, the copy is read
    // back too (`depth_read`) and the shower says what it holds.
    VkImage depth;
    VkDeviceMemory depth_memory, depth_read_memory;
    VkBuffer depth_read;
    VkCommandBuffer depth_commands;
    VkCommandPool depth_pool;
    struct frame_depth depth_from;
    uint32_t depth_family, depth_flags;
    // PINGUIN_VK_STATS, nanoseconds: when it was acquired, when its present was called, and when the presenting thread had
    // last left its pacing wait before that (the program reads input for its next frame from there when it presents
    // on its own thread, zink's flushsync).
    uint64_t acquired_at, queued_at, woke_at;
};

struct swapchain {
    VkDevice device;
    VkPhysicalDevice physical;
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
    uint32_t paced_hz;  // the rate the host app last asked frames to be paced to (hostcall_vk_present), 0: display_hz()
    // Nanoseconds the host app asked the schedule to move later (hostcall_vk_present: frames waited in front of the
    // screen), taken by the next pacing wait; the requests and their total since the last report.
    uint64_t delay_ns, delayed_ns;
    uint32_t delays;
    uint64_t woke_at;  // when the presenting thread last left its pacing wait
    // PINGUIN_VK_STATS sums since the last report, over `timed` frames (show_frames): the presenting thread from its wake
    // to the next present call, the GPU after that call, the app's presenter, and acquiring to the app; and the
    // nanoseconds pace() slept.
    uint64_t on_thread, after_call, in_app, from_acquire, slept, timed;
    uint32_t acquires;  // periodic window-geometry check for guest-initiated resizes
    int resize_watch;   // frames remaining to check window geometry on every acquire after a host RANDR resize
    int eager_readback;  // the previous allocation and recording behavior, for benchmark comparisons
    int present_lost;  // a present fence failed; its image and wait semaphores must not be used again
    int first_acquired, first_presented;  // PINGUIN_VK_STATS: the first acquire and present were reported
    // Once the first such frame was shown (on the program's thread), the others are shown by a thread of the
    // swapchain's own, in order, as each is rendered: the program draws the next frame meanwhile.
    int shower_running, stopping;
    struct image *first_shown;  // the frame shown on the program's thread, which the shower then keeps (keep_in_window)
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

static VkResult make_image(struct swapchain *s, const VkSwapchainCreateInfoKHR *info, struct image *out) {
    // Allow UNORM reinterpretation views on sRGB swapchains (for the iOS Metal direct presenter) and mutable swapchains.
    VkImageCreateFlags create_flags = 0;
    if ((info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ||
        info->imageFormat == VK_FORMAT_B8G8R8A8_SRGB)
        create_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    // The formats the images are viewed as: a mutable swapchain's own list, else an sRGB one's and its UNORM twin. A
    // driver that keeps lossless compression for an image viewed across that pair alone (KosmicKrisp, which gives any
    // other mutable image MTLTextureUsagePixelFormatView, turning it off) keeps it for the frames.
    static const VkFormat srgb_twins[] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM};
    VkImageFormatListCreateInfo list = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    const VkImageFormatListCreateInfo *given = NULL;
    for (const VkBaseInStructure *at = info->pNext; at; at = at->pNext)
        if (at->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
            given = (const VkImageFormatListCreateInfo *)at;
    if (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) {
        if (given) list.viewFormatCount = given->viewFormatCount, list.pViewFormats = given->pViewFormats;
    } else if (info->imageFormat == VK_FORMAT_B8G8R8A8_SRGB) {
        list.viewFormatCount = 2, list.pViewFormats = srgb_twins;
    }
    VkImageCreateInfo image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = list.viewFormatCount ? &list : NULL,
        .flags = create_flags,
        .imageType = VK_IMAGE_TYPE_2D, .format = info->imageFormat,
        .extent = {s->width, s->height, 1}, .mipLevels = 1, .arrayLayers = info->imageArrayLayers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        // Copied out (the X server's way), or read by a shader (the iOS app enlarges a frame with MetalFX).
        .usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = info->imageSharingMode,
        .queueFamilyIndexCount = info->queueFamilyIndexCount, .pQueueFamilyIndices = info->pQueueFamilyIndices};
    VkImage handle;
    VkResult r = vkCreateImage(s->device, &image, NULL, &handle);
    if (r) return r;
    out->image = handle;
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(s->device, out->image, &needs);
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence rendered;
    r = vkCreateFence(s->device, &fence, NULL, &rendered);
    if (r) return r;
    out->rendered = rendered;
    VkDeviceMemory memory;
    r = allocate(s->device, s->physical, &needs, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &memory);
    if (r) return r;
    out->memory = memory;
    return vkBindImageMemory(s->device, out->image, out->memory, 0);
}

static void destroy_depth(VkDevice device, struct image *image) {
    if (image->depth_commands) vkFreeCommandBuffers(device, image->depth_pool, 1, &image->depth_commands);
    if (image->depth) vkDestroyImage(device, image->depth, NULL);
    if (image->depth_memory) vkFreeMemory(device, image->depth_memory, NULL);
    if (image->depth_read) vkDestroyBuffer(device, image->depth_read, NULL);
    if (image->depth_read_memory) vkFreeMemory(device, image->depth_read_memory, NULL);
    image->depth_commands = VK_NULL_HANDLE;
    image->depth = VK_NULL_HANDLE;
    image->depth_memory = image->depth_read_memory = VK_NULL_HANDLE;
    image->depth_read = VK_NULL_HANDLE;
    image->depth_flags = 0;
}

static void destroy_readback(VkDevice device, struct image *image) {
    if (image->pixels) vkUnmapMemory(device, image->copy_memory);
    if (image->copy) vkDestroyBuffer(device, image->copy, NULL);
    if (image->copy_memory) vkFreeMemory(device, image->copy_memory, NULL);
    image->pixels = NULL;
    image->copy = VK_NULL_HANDLE;
    image->copy_memory = VK_NULL_HANDLE;
}

// Only images sent to X need pixel storage in memory visible to the CPU.
static VkResult make_readback(struct swapchain *s, struct image *image) {
    if (image->pixels) return VK_SUCCESS;
    VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                 .size = (VkDeviceSize)s->width * s->height * 4,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer copy;
    VkResult r = vkCreateBuffer(s->device, &buffer, NULL, &copy);
    if (r) return r;
    image->copy = copy;
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(s->device, copy, &needs);
    // Cached memory, since the CPU reads every pixel of it.
    VkDeviceMemory memory;
    r = allocate(s->device, s->physical, &needs,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &memory);
    if (!r) {
        image->copy_memory = memory;
        r = vkBindBufferMemory(s->device, copy, memory, 0);
    }
    if (!r) {
        void *pixels;
        r = vkMapMemory(s->device, memory, 0, VK_WHOLE_SIZE, 0, &pixels);
        if (!r) image->pixels = pixels;
        if (r == VK_ERROR_MEMORY_MAP_FAILED) r = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (r) destroy_readback(s->device, image);
    else if (getenv("PINGUIN_VK_STATS"))
        fprintf(stderr, "vulkan: X11 readback ready for %ux%u swapchain image (%llu bytes, %s)\n", s->width, s->height,
                (unsigned long long)needs.size, s->eager_readback ? "eager" : "lazy");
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
    for (int i = 0; i < MAX_POOLS; i++)
        if (s->pools[i].pool) vkDestroyCommandPool(device, s->pools[i].pool, NULL);
    for (uint32_t i = 0; i < s->count; i++) {
        struct image *image = &s->images[i];
        vkDestroyFence(device, image->rendered, NULL);
        destroy_depth(device, image);
        destroy_readback(device, image);
        vkDestroyImage(device, image->image, NULL);
        vkFreeMemory(device, image->memory, NULL);
    }
    vkDestroyFence(device, s->fence, NULL);
    free(s);
}

VkResult vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                              const VkAllocationCallbacks *allocator, VkSwapchainKHR *out) {
    struct device d = find_device(device);
    if (!d.handle) return VK_ERROR_INITIALIZATION_FAILED;
    if (info->oldSwapchain) {
        // Drain any frames queued on the old swapchain's shower thread so old-size frames do not race new-size ones.
        struct swapchain *old = swapchain_of(info->oldSwapchain);
        if (old->shower_running) {
            pthread_mutex_lock(&old->lock);
            while (old->length > 0 && !old->stopping) pthread_cond_wait(&old->queued, &old->lock);
            pthread_mutex_unlock(&old->lock);
        }
    }
    struct swapchain *s = calloc(1, sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->device = device;
    s->physical = d.physical;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->queued, NULL);
    s->surface = surface_of(info->surface);
    s->width = info->imageExtent.width;
    s->height = info->imageExtent.height;
    const char *eager = getenv("PINGUIN_VK_EAGER_READBACK");
    s->eager_readback = eager && !strcmp(eager, "1");
    s->count = info->minImageCount < MIN_IMAGES ? MIN_IMAGES
             : info->minImageCount > MAX_IMAGES ? MAX_IMAGES : info->minImageCount;
    uint32_t width, height;
    if (!window_size(s->surface, &width, &height, &s->depth)) {
        pthread_cond_destroy(&s->queued);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    if (!s->surface->gc) {
        s->surface->gc = X.generate_id(s->surface->connection);
        X.create_gc(s->surface->connection, s->surface->gc, s->surface->window, 0, NULL);
    }
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence handle;
    VkResult r = vkCreateFence(device, &fence, NULL, &handle);
    if (!r) s->fence = handle;
    for (uint32_t i = 0; !r && i < s->count; i++) {
        r = make_image(s, info, &s->images[i]);
        if (!r && s->eager_readback) r = make_readback(s, &s->images[i]);
    }
    if (r) {
        fprintf(stderr, "vulkan: vkCreateSwapchainKHR failed (%d) format=%u %ux%u usage=0x%x flags=0x%x\n",
                r, (unsigned)info->imageFormat, s->width, s->height,
                (unsigned)info->imageUsage, (unsigned)info->flags);
        vkDestroySwapchainKHR(device, (VkSwapchainKHR)(uintptr_t)s, NULL);
        return r;
    }
    s->direct = s->width == width && s->height == height && fills_screen(s->surface, width, height) &&
                !getenv("PINGUIN_VK_THROUGH_X");
    if (getenv("PINGUIN_VK_STATS"))
        fprintf(stderr, "vulkan: swapchain of %u images, %ux%u, depth %u%s\n", s->count, s->width, s->height, s->depth,
                s->direct ? ", shown by the app from the GPU" : "");
    *out = (VkSwapchainKHR)(uintptr_t)s;
    return VK_SUCCESS;
}

VkResult vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR handle, uint32_t *count, VkImage *out) {
    struct swapchain *s = swapchain_of(handle);
    if (!s) { if (count) *count = 0; return VK_ERROR_OUT_OF_DATE_KHR; }
    if (!out) { *count = s->count; return VK_SUCCESS; }
    uint32_t n = *count < s->count ? *count : s->count;
    for (uint32_t i = 0; i < n; i++) out[i] = s->images[i].image;
    *count = n;
    return n < s->count ? VK_INCOMPLETE : VK_SUCCESS;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static int stats_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("PINGUIN_VK_STATS") != NULL;
    return on;
}

// Which images are acquired: zink presents on a thread of its own while the program acquires on another.
static pthread_mutex_t images_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t image_freed = PTHREAD_COND_INITIALIZER;

// Takes a free image, waiting up to `timeout` nanoseconds for one to be presented.
static VkResult take_image(struct swapchain *s, uint64_t timeout, uint32_t *index) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    uint64_t nanoseconds = (uint64_t)until.tv_nsec + timeout % 1000000000u;
    until.tv_sec += (time_t)(timeout / 1000000000u + nanoseconds / 1000000000u);
    until.tv_nsec = (long)(nanoseconds % 1000000000u);
    int found = -1, expired = !timeout;
    VkResult result = timeout ? VK_TIMEOUT : VK_NOT_READY;
    pthread_mutex_lock(&images_lock);
    for (;;) {
        if (__atomic_load_n(&s->present_lost, __ATOMIC_RELAXED)) {
            result = VK_ERROR_DEVICE_LOST;
            break;
        }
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
        if (stats_on()) s->images[found].acquired_at = now_ns();
        s->next = ((uint32_t)found + 1) % s->count;
        *index = (uint32_t)found;
        result = VK_SUCCESS;
    }
    pthread_mutex_unlock(&images_lock);
    return result;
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
    if (!s) return VK_ERROR_OUT_OF_DATE_KHR;
    int watch = __atomic_load_n(&s->resize_watch, __ATOMIC_RELAXED);
    if (watch > 0) __atomic_sub_fetch(&s->resize_watch, 1, __ATOMIC_RELAXED);
    if (watch > 0 || ((++s->acquires & 15u) == 0)) {
        uint32_t w = 0, h = 0;
        if (!window_size(s->surface, &w, &h, NULL)) return VK_ERROR_SURFACE_LOST_KHR;
        if (w > 0 && h > 0 && (w != s->width || h != s->height)) {
            if (stats_on())
                fprintf(stderr, "vulkan: the window is now %ux%u, the %ux%u swapchain is out of date\n", w, h,
                        s->width, s->height);
            return VK_ERROR_OUT_OF_DATE_KHR;
        }
    }
    uint32_t k;
    uint64_t asked = stats_on() ? now_ns() : 0;
    VkResult acquired = take_image(s, timeout, &k);
    if (asked) {
        uint64_t waited = now_ns() - asked;
        if (!s->first_acquired || waited > 1000000000u)
            fprintf(stderr, "vulkan: %s image of the %ux%u swapchain: %d after %.1f ms\n",
                    s->first_acquired ? "slow acquire of an" : "first acquire of an", s->width, s->height,
                    (int)acquired, (double)waited / 1e6);
        s->first_acquired = 1;
    }
    if (acquired) return acquired;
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
    *index = k;
    return VK_SUCCESS;
}

VkResult vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *info, uint32_t *index) {
    return vkAcquireNextImageKHR(device, info->swapchain, info->timeout, info->semaphore, info->fence, index);
}

static VkResult pool_for(struct swapchain *s, uint32_t family, VkCommandPool *out) {
    for (int i = 0; i < MAX_POOLS; i++) {
        if (!s->pools[i].pool) {
            VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                            .queueFamilyIndex = family};
            VkResult r = vkCreateCommandPool(s->device, &info, NULL, out);
            if (r) return r;
            s->pools[i].pool = *out;
            s->pools[i].family = family;
            return VK_SUCCESS;
        }
        if (s->pools[i].family == family) {
            *out = s->pools[i].pool;
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

// The commands copying image `image` into its buffer. The app leaves it ready to present and gets it back so.
static VkResult record(struct swapchain *s, struct image *image, uint32_t family) {
    if (image->commands && image->family == family) return VK_SUCCESS;
    VkResult r = make_readback(s, image);
    if (r) return r;
    VkCommandPool pool;
    r = pool_for(s, family, &pool);
    if (r) return r;
    VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                              .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                              .commandBufferCount = 1};
    VkCommandBuffer commands;
    r = vkAllocateCommandBuffers(s->device, &allocation, &commands);
    if (r) return r;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    r = vkBeginCommandBuffer(commands, &begin);
    if (r) {
        vkFreeCommandBuffers(s->device, pool, 1, &commands);
        return r;
    }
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
    if (r) {
        vkFreeCommandBuffers(s->device, pool, 1, &commands);
        return r;
    }
    image->commands = commands;
    image->copy_pool = pool;
    image->family = family;
    return VK_SUCCESS;
}

enum { DEPTH_SHOWN = 0x100 };  // with host_frame_depth's flags: this frame has a depth copy

static int has_stencil(uint32_t format) { return format >= VK_FORMAT_D16_UNORM_S8_UINT && format <= VK_FORMAT_D32_SFLOAT_S8_UINT; }

// The commands that copy the depth image the frame drew most into (host_frame_depth), for the app's frame generation,
// into a copy of the same format kept with the swapchain's image: they go in the present's own submission, after the
// frame on its queue, where the game cannot yet have started drawing its next frame into it. VK_NULL_HANDLE when there
// is no depth to copy, or it could not be. Recorded again when the image copied changes.
static VkCommandBuffer depth_copy(struct swapchain *s, struct image *image, uint32_t family) {
    struct frame_depth from;
    image->depth_flags = 0;
    if (!hostcall_vk_frame_depth(&from, image->image, s->width, s->height)) return VK_NULL_HANDLE;
    if (image->depth_commands && image->depth_family == family && !memcmp(&from, &image->depth_from, sizeof(from))) {
        image->depth_flags = from.flags | DEPTH_SHOWN;
        return image->depth_commands;
    }
    destroy_depth(s->device, image);
    int test = getenv("PINGUIN_TEST_DEPTH") != NULL;
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                              .format = from.format, .extent = {from.width, from.height, 1}, .mipLevels = 1,
                              .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                              .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       (test ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0)};
    VkMemoryRequirements needs;
    VkResult r = vkCreateImage(s->device, &info, NULL, &image->depth);
    if (!r) {
        vkGetImageMemoryRequirements(s->device, image->depth, &needs);
        r = allocate(s->device, s->physical, &needs, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &image->depth_memory);
    }
    if (!r) r = vkBindImageMemory(s->device, image->depth, image->depth_memory, 0);
    if (!r && test) {
        VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                     .size = (VkDeviceSize)from.width * from.height * 4,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        r = vkCreateBuffer(s->device, &buffer, NULL, &image->depth_read);
        if (!r) {
            vkGetBufferMemoryRequirements(s->device, image->depth_read, &needs);
            r = allocate(s->device, s->physical, &needs,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0,
                         &image->depth_read_memory);
        }
        if (!r) r = vkBindBufferMemory(s->device, image->depth_read, image->depth_read_memory, 0);
    }
    VkCommandPool pool = VK_NULL_HANDLE;
    if (!r) r = pool_for(s, family, &pool);
    if (!r) {
        VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                  .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                  .commandBufferCount = 1};
        r = vkAllocateCommandBuffers(s->device, &allocation, &image->depth_commands);
        image->depth_pool = pool;
    }
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    if (!r) r = vkBeginCommandBuffer(image->depth_commands, &begin);
    if (r) {
        destroy_depth(s->device, image);
        return VK_NULL_HANDLE;
    }
    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(from.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    VkImageMemoryBarrier before[2] = {
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = from.layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = (VkImage)from.image, .subresourceRange = {aspects, 0, 1, 0, 1}},
        {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image->depth,
         .subresourceRange = {aspects, 0, 1, 0, 1}}};
    vkCmdPipelineBarrier(image->depth_commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 2, before);
    VkImageCopy region = {.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                          .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                          .extent = {from.width, from.height, 1}};
    vkCmdCopyImage(image->depth_commands, (VkImage)from.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image->depth,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier after[2] = {before[0], before[1]};
    after[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    after[0].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    after[0].newLayout = from.layout;
    after[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    after[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    after[1].newLayout = image->depth_read ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                           : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(image->depth_commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         0, NULL, 0, NULL, 2, after);
    if (image->depth_read) {
        VkBufferImageCopy read = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                                  .imageExtent = {from.width, from.height, 1}};
        vkCmdCopyImageToBuffer(image->depth_commands, image->depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               image->depth_read, 1, &read);
    }
    if (vkEndCommandBuffer(image->depth_commands)) {
        destroy_depth(s->device, image);
        return VK_NULL_HANDLE;
    }
    image->depth_from = from;
    image->depth_family = family;
    image->depth_flags = from.flags | DEPTH_SHOWN;
    if (stats_on() || test)
        fprintf(stderr, "vulkan: frame depth from image %llx, %ux%u, format %u, layout %u%s%s\n",
                (unsigned long long)from.image, from.width, from.height, from.format, from.layout,
                from.flags & 1 ? ", reversed" : "", from.flags & 2 ? ", upside down" : "");
    return image->depth_commands;
}

// Names the frame's depth copy to the host before it is shown, and with PINGUIN_TEST_DEPTH says what it holds a quarter of
// the way down and a quarter of the way up (the frame and its copy are done: the shower waited for them).
static void present_depth(struct swapchain *s, struct image *image) {
    hostcall_vk_present_depth(image->depth_flags ? image->depth : VK_NULL_HANDLE, image->depth_flags & 0xff);
    if (!image->depth_flags || !image->depth_read) return;
    void *mapped;
    if (vkMapMemory(s->device, image->depth_read_memory, 0, VK_WHOLE_SIZE, 0, &mapped)) return;
    uint32_t w = image->depth_from.width, h = image->depth_from.height, format = image->depth_from.format;
    float at[2];
    for (int k = 0; k < 2; k++) {
        size_t i = (size_t)(k ? h * 3 / 4 : h / 4) * w + w / 2;
        if (format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D16_UNORM_S8_UINT)
            at[k] = ((const uint16_t *)mapped)[i] / 65535.0f;
        else if (format == VK_FORMAT_X8_D24_UNORM_PACK32 || format == VK_FORMAT_D24_UNORM_S8_UINT)
            at[k] = (((const uint32_t *)mapped)[i] & 0xffffff) / 16777215.0f;
        else
            at[k] = ((const float *)mapped)[i];
    }
    fprintf(stderr, "vulkan: frame depth %ux%u: top %.3f, bottom %.3f\n", w, h, at[0], at[1]);
    vkUnmapMemory(s->device, image->depth_read_memory);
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

// The screen's refresh rate: PINGUIN_DISPLAY_HZ, which the app sets (120 on iPhones with ProMotion), else 60. 0 (the app's
// bench) presents without waiting, so a program draws as fast as it can whatever the screen's rate. From 10: frame
// generation can ask for 22 (x4 for 90 shown) or 15 (x4 for 60).
#define UNPACED 0xffffffffu
static unsigned display_hz(void) {
    static unsigned hz;
    if (!hz) {
        const char *v = getenv("PINGUIN_DISPLAY_HZ");
        unsigned n = v ? (unsigned)strtoul(v, NULL, 10) : 0;
        hz = v && v[0] == '0' && !v[1] ? UNPACED : n >= 10 && n <= 240 ? n : 60;
    }
    return hz;
}

// Where the program waits for its next frame's turn: on its own thread at the end of its swap, before it reads input
// for that frame (zink's flushsync presents there), or on zink's flush thread after it queued the present, while the
// program draws its next frame already.
static const char *paced_where(void) {
    static const char *where;
    if (!where) {
        const char *debug = getenv("ZINK_DEBUG");
        where = debug && strstr(debug, "flushsync") ? "the program's thread" : "the presenting thread";
    }
    return where;
}

// FIFO presentation: at most one frame per refresh of the screen, so a program does not draw frames nobody sees.
// Frames are due on a fixed schedule: a late wake-up does not push the later ones back, which lowered the rate to
// about 53 a second on the iPhone. A frame a whole period late starts the schedule over. The host app can ask for
// another rate while the program runs (paced_hz), and for the schedule to move later once (delay_ns): its frames then
// wait less in front of the screen, which shows the ones waiting while the program sleeps.
static void pace(struct swapchain *s) {
    unsigned hz = __atomic_load_n(&s->paced_hz, __ATOMIC_RELAXED);
    if (!hz) hz = display_hz();
    const uint64_t period = hz == UNPACED ? 0 : 1000000000u / hz;
    uint64_t later = __atomic_exchange_n(&s->delay_ns, 0, __ATOMIC_RELAXED);
    if (!period || later > 4 * period) later = 0;
    uint64_t due = s->presented_at + period + later, now = now_ns();
    if (now < due) {
        struct timespec until = {(time_t)(due / 1000000000u), (long)(due % 1000000000u)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
    }
    s->presented_at = now < due + period ? due : now;
    if (!stats_on()) return;
    uint64_t woke = now_ns();
    s->woke_at = woke;
    s->slept += woke - now;
    if (later) {
        s->delays++;
        s->delayed_ns += later;
    }
    now = woke;
    if (!s->report_at) s->report_at = now;
    if (s->last_frame) {
        uint64_t gap = now - s->last_frame;
        if (gap > s->longest_gap) s->longest_gap = gap;
        if (gap > 100000000u) s->slow_frames++;
        // Pinguin's profiler then says what the threads did over that wait (PINGUIN_SYS_STALL); elsewhere, ENOSYS.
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
    uint64_t timed = __atomic_exchange_n(&s->timed, 0, __ATOMIC_RELAXED);
    double each = timed ? 1e6 * (double)timed : 1.0;
    double on_thread = (double)__atomic_exchange_n(&s->on_thread, 0, __ATOMIC_RELAXED) / each;
    double after_call = (double)__atomic_exchange_n(&s->after_call, 0, __ATOMIC_RELAXED) / each;
    double in_app = (double)__atomic_exchange_n(&s->in_app, 0, __ATOMIC_RELAXED) / each;
    double from_acquire = (double)__atomic_exchange_n(&s->from_acquire, 0, __ATOMIC_RELAXED) / each;
    fprintf(stderr, "vulkan: presented %llu frames, %.1f per second, %.1f ms each to %s; longest wait "
                    "%.0f ms, %llu over 100 ms; paced on %s, asleep %.1f ms a frame, %u later starts asked by the "
                    "app (%.1f ms in all); a frame %.1f ms from that thread's wake to its next present, rendered and "
                    "taken %.1f ms after that, %.1f ms in the app; %.1f ms from its acquire to the app\n",
            (unsigned long long)s->reported, (double)s->reported * 1e9 / (double)since,
            (double)__atomic_exchange_n(&s->presenting, 0, __ATOMIC_RELAXED) / (double)s->reported / 1e6,
            s->direct ? "show" : "copy and send",
            (double)s->longest_gap / 1e6,
            (unsigned long long)s->slow_frames, paced_where(), (double)s->slept / (double)s->reported / 1e6,
            s->delays, (double)s->delayed_ns / 1e6, on_thread, after_call, in_app, from_acquire);
    s->report_at = now;
    s->reported = 0;
    s->longest_gap = 0;
    s->slow_frames = 0;
    s->slept = 0;
    s->delays = 0;
    s->delayed_ns = 0;
}

static VkResult wait_present_fence(struct swapchain *s, VkFence fence) {
    VkResult waited = vkWaitForFences(s->device, 1, &fence, VK_TRUE, 5000000000u);
    if (!waited && !vkResetFences(s->device, 1, &fence)) return VK_SUCCESS;
    fprintf(stderr, "vulkan: a frame of the %ux%u swapchain was not rendered within 5 s (%d): presents fail from now on\n",
            s->width, s->height, (int)waited);
    // Reacquiring an image tells the client it can reuse the previous present's binary wait semaphores.
    // A failed wait cannot give that guarantee, even if the app stops producing any more frames.
    pthread_mutex_lock(&images_lock);
    __atomic_store_n(&s->present_lost, 1, __ATOMIC_RELAXED);
    pthread_cond_broadcast(&image_freed);
    pthread_mutex_unlock(&images_lock);
    return VK_ERROR_DEVICE_LOST;
}

// hostcall_vk_present's answer: in bits 0-7 a rate to pace to from now on, when it gives one (255: the program's own,
// display_hz()); in bits 8-23 how much later
// the schedule should go, in tenths of a millisecond (frames waited in front of the screen); bit 31 on a host RANDR
// resize.
static void note_pace(struct swapchain *s, uint32_t shown) {
    if (shown & 0x80000000u) __atomic_store_n(&s->resize_watch, 30, __ATOMIC_RELAXED);
    uint32_t rate = shown & 0xffu, later = (shown >> 8) & 0xffffu;
    if (rate >= 10 && rate <= 240) __atomic_store_n(&s->paced_hz, rate, __ATOMIC_RELAXED);
    else if (rate == 255) __atomic_store_n(&s->paced_hz, 0, __ATOMIC_RELAXED);
    if (later) __atomic_fetch_add(&s->delay_ns, (uint64_t)later * 100000u, __ATOMIC_RELAXED);
}

// How long a program has drawn nothing new before its last shown frame also goes into its X window.
#define KEEP_AFTER_NS 250000000u

// The last frame shown from the GPU, put into the X window too. The app shows the X screen again when no frame came for
// a while (an idle browser draws only when something changes) and other windows are drawn there; without this, the
// window behind them would be empty, a black screen.
static void keep_in_window(struct swapchain *s, struct image *image) {
    struct device d = find_device(s->device);
    if (!d.queue || X.has_error(s->surface->connection)) return;
    if (image->commands && image->family != d.family) return;  // recorded for a queue of another family
    if (record(s, image, d.family)) goto release;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                           .pCommandBuffers = &image->commands};
    if (vkQueueSubmit(d.queue, 1, &submit, image->rendered)) goto release;
    if (wait_present_fence(s, image->rendered)) return;  // the copy could still be pending
    put(s, image->pixels);
    if (stats_on()) fprintf(stderr, "vulkan: no new frame for %u ms, the last one shown is in the X window too\n",
                            KEEP_AFTER_NS / 1000000u);
release:
    // XCB has taken its own copy. A direct presenter can go the rest of the session without ever
    // needing these pixels again. Keep the hot X-only path and the eager comparison mode unchanged.
    if (!s->eager_readback && image->copy) {
        if (image->commands) {
            vkFreeCommandBuffers(s->device, image->copy_pool, 1, &image->commands);
            image->commands = VK_NULL_HANDLE;
        }
        destroy_readback(s->device, image);
        if (stats_on()) fprintf(stderr, "vulkan: released idle X11 readback for %ux%u\n", s->width, s->height);
    }
}

// The swapchain's shower: each queued frame, once rendered, goes to the app from the GPU. Its image is free once the
// next one is shown, or once it is in the X window too (keep_in_window).
static void *show_frames(void *argument) {
    struct swapchain *s = argument;
    struct image *kept = s->first_shown;
    for (;;) {
        pthread_mutex_lock(&s->lock);
        int idle = 0;
        while (!s->length && !s->stopping && !idle) {
            if (!kept) {
                pthread_cond_wait(&s->queued, &s->lock);
                continue;
            }
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            uint64_t nanoseconds = (uint64_t)until.tv_nsec + KEEP_AFTER_NS;
            until.tv_sec += (time_t)(nanoseconds / 1000000000u);
            until.tv_nsec = (long)(nanoseconds % 1000000000u);
            idle = pthread_cond_timedwait(&s->queued, &s->lock, &until) != 0 && !s->length && !s->stopping;
        }
        if (idle) {
            pthread_mutex_unlock(&s->lock);
            keep_in_window(s, kept);
            free_image(kept);
            kept = NULL;
            continue;
        }
        if (!s->length) {
            pthread_mutex_unlock(&s->lock);
            if (kept) free_image(kept);
            return NULL;
        }
        struct image *image = &s->images[s->queue[s->head]];
        s->head = (s->head + 1) % MAX_IMAGES;
        s->length--;
        if (!s->length) pthread_cond_broadcast(&s->queued);
        pthread_mutex_unlock(&s->lock);
        uint64_t began = now_ns();
        VkResult result = wait_present_fence(s, image->rendered);
        uint64_t rendered = stats_on() ? now_ns() : 0;
        if (!result) present_depth(s, image);
        if (!result) note_pace(s, hostcall_vk_present(image->image, s->width, s->height));
        uint64_t done = now_ns();
        __atomic_fetch_add(&s->presenting, done - began, __ATOMIC_RELAXED);
        if (!result && rendered && image->woke_at && image->acquired_at && image->queued_at >= image->woke_at &&
            rendered >= image->queued_at && rendered >= image->acquired_at) {
            __atomic_fetch_add(&s->on_thread, image->queued_at - image->woke_at, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s->after_call, rendered - image->queued_at, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s->in_app, done - rendered, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s->from_acquire, rendered - image->acquired_at, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s->timed, 1, __ATOMIC_RELAXED);
        }
        if (result) continue;
        if (kept) free_image(kept);
        kept = image;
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
        if (!s) return VK_ERROR_OUT_OF_DATE_KHR;
        if (__atomic_load_n(&s->present_lost, __ATOMIC_RELAXED)) return VK_ERROR_DEVICE_LOST;
    }
    struct swapchain *first = swapchain_of(info->pSwapchains[0]);
    if (n == 1 && first->direct && first->eager_readback) {
        VkResult r = record(first, &first->images[info->pImageIndices[0]], q.family);
        if (r) return r;
    }
    uint64_t began = now_ns();
    int semaphores_consumed = 0;
    if (n == 1 && first->direct && first->shower_running) {
        // Rendered once the queue gets past the waits; the shower then has the app copy it on the GPU. The frame's
        // depth is copied in the same submission, after it.
        struct image *image = &first->images[info->pImageIndices[0]];
        VkCommandBuffer depth = depth_copy(first, image, q.family);
        VkSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                             .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = stages,
                             .commandBufferCount = depth ? 1 : 0, .pCommandBuffers = &depth};
        VkResult r = vkQueueSubmit(queue, 1, &wait, image->rendered);
        if (r) return r;
        image->queued_at = began;
        image->woke_at = first->woke_at;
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
        VkCommandBuffer depth = depth_copy(first, image, q.family);
        VkSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                             .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = stages,
                             .commandBufferCount = depth ? 1 : 0, .pCommandBuffers = &depth};
        int report = stats_on() && !first->first_presented;
        first->first_presented = 1;
        if (report)
            fprintf(stderr, "vulkan: first present of the %ux%u swapchain, %u wait semaphore(s): waiting for it to be "
                            "rendered\n", first->width, first->height, waits);
        VkResult r = vkQueueSubmit(queue, 1, &wait, first->fence);
        if (r) return r;
        if (wait_present_fence(first, first->fence)) return VK_ERROR_DEVICE_LOST;
        semaphores_consumed = waits != 0;
        waits = 0;
        uint64_t rendered = now_ns();
        if (report)
            fprintf(stderr, "vulkan: rendered after %.1f ms, handed to the app\n", (double)(rendered - began) / 1e6);
        present_depth(first, image);
        uint32_t shown = hostcall_vk_present(image->image, first->width, first->height);
        if (report)
            fprintf(stderr, "vulkan: the app %s it after %.1f ms\n", shown ? "showed" : "refused",
                    (double)(now_ns() - rendered) / 1e6);
        note_pace(first, shown);
        if (shown) {
            if (info->pResults) info->pResults[0] = VK_SUCCESS;
            first->first_shown = image;
            first->shower_running = !pthread_create(&first->shower, NULL, show_frames, first);
            if (!first->shower_running) free_image(image);
            first->presenting += now_ns() - began;
            pace(first);
            return VK_SUCCESS;
        }
        first->direct = 0;  // no app shows frames (the PC's tests): through the X server from now on
    }
    if (stats_on() && !first->first_presented) {
        first->first_presented = 1;
        fprintf(stderr, "vulkan: first present of the %ux%u swapchain, through the X server\n", first->width,
                first->height);
    }
    // The first direct attempt may already have consumed the app's semaphores. In that case the caller cannot retry
    // the same present on allocation or submission failure.
    for (uint32_t i = 0; i < n; i++) {
        struct swapchain *s = swapchain_of(info->pSwapchains[i]);
        struct image *image = &s->images[info->pImageIndices[i]];
        VkResult r = record(s, image, q.family);
        if (r) return semaphores_consumed ? VK_ERROR_DEVICE_LOST : r;
        commands[i] = image->commands;
    }
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = waits,
                           .pWaitSemaphores = waits ? info->pWaitSemaphores : NULL, .pWaitDstStageMask = stages,
                           .commandBufferCount = n, .pCommandBuffers = commands};
    VkResult r = vkQueueSubmit(queue, 1, &submit, first->fence);
    if (r) return semaphores_consumed ? VK_ERROR_DEVICE_LOST : r;
    if (wait_present_fence(first, first->fence)) return VK_ERROR_DEVICE_LOST;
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
