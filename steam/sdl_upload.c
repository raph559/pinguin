// SDL 3.4 Vulkan can keep submitted copy buffers referenced until presentation
// or a fence wait. During loading, cycling a busy transfer buffer then grows
// its pool on every cycle. Reap completed commands at large batch boundaries.
// Only the x86-64 guest loads this adapter. SDL still supplies the whole API.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct transfer_info { uint32_t usage, size, props; };
struct texture_source { void *buffer; uint32_t offset, pixels, rows; };
struct texture_info { uint32_t type, format, usage, w, h, layers, levels, samples, props; };
struct region { void *texture; uint32_t mip, layer, x, y, z, w, h, d; };

static const char *(*driver)(void *);
static void *(*create)(void *, const struct transfer_info *);
static void (*release)(void *, void *);
static void (*destroy)(void *);
static void *(*acquire)(void *);
static void *(*begin)(void *);
static void (*upload)(void *, const struct texture_source *, const void *, bool);
static bool (*submit)(void *);
static void *(*submit_fenced)(void *);
static bool (*wait_fences)(void *, bool, void *const *, uint32_t);
static void (*release_fence)(void *, void *);
static void *(*create_image)(void *, const struct texture_info *);
static void (*release_image)(void *, void *);
static void (*blit)(void *, const void *);
static void (*copy_image)(void *, const void *, const void *, uint32_t, uint32_t, uint32_t, bool);
static void (*download)(void *, const void *, const void *);
static void (*bind_compute)(void *, uint32_t, const void *, uint32_t);
static void (*bind_fragment)(void *, uint32_t, const void *, uint32_t);
static void (*bind_vertex)(void *, uint32_t, const void *, uint32_t);

// FNA3D can record a copy pass on several threads under its own mutex.
// No SDL calls under our lock. Missing records just skip the optimization.
enum { SLOTS = 64, LARGE = 16 << 20, BATCH = 64 << 20 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct transfer { void *buffer, *device; uint32_t size; } transfers[SLOTS];
static struct command { void *cmd, *pass, *device; uint64_t bytes; } commands[SLOTS];
static unsigned next_command;
static bool reported;

// SDL submits a layout transition at creation. Its reference alone can
// make cycle=true allocate a second image on the very first upload.
// Only remember the most recent single-level, sampler-only 2D image.
// A competing create or any possible use can only lose the optimization.
static _Atomic(void *) fresh;
static uint32_t width, height;
static bool reported_image;

static void *create_texture(void *device, const struct texture_info *info) {
    void *image = create_image(device, info);
    // SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM and B8G8R8A8_UNORM.
    if (!image || info->type || (info->format != 4 && info->format != 12) || info->usage != 1 ||
        info->layers != 1 || info->levels != 1 || info->samples || info->props) return image;
    const char *backend = driver(device);
    if (!backend || strcmp(backend, "vulkan")) return image;
    pthread_mutex_lock(&lock);
    width = info->w;
    height = info->h;
    atomic_store(&fresh, image);
    pthread_mutex_unlock(&lock);
    return image;
}

// Invalidate before forwarding, including for recorded but unsubmitted
// commands. Sampler-only images cannot be render or storage targets.
static void forget_texture(void) {
    if (atomic_load(&fresh)) atomic_store(&fresh, NULL);
}

static void release_texture(void *dev, void *image) {
    forget_texture();
    release_image(dev, image);
}

static void blit_texture(void *cmd, const void *info) {
    forget_texture();
    blit(cmd, info);
}

static void copy_texture(void *pass, const void *src, const void *dst, uint32_t w, uint32_t h, uint32_t d, bool cycle) {
    forget_texture();
    copy_image(pass, src, dst, w, h, d, cycle);
}

static void download_texture(void *pass, const void *src, const void *dst) {
    forget_texture();
    download(pass, src, dst);
}

static void compute_samplers(void *pass, uint32_t slot, const void *bindings, uint32_t n) {
    forget_texture();
    bind_compute(pass, slot, bindings, n);
}

static void fragment_samplers(void *pass, uint32_t slot, const void *bindings, uint32_t n) {
    forget_texture();
    bind_fragment(pass, slot, bindings, n);
}

static void vertex_samplers(void *pass, uint32_t slot, const void *bindings, uint32_t n) {
    forget_texture();
    bind_vertex(pass, slot, bindings, n);
}

static void *create_transfer(void *device, const struct transfer_info *info) {
    void *buffer = create(device, info);
    if (!buffer || info->usage != 0 || info->size < LARGE) return buffer;
    const char *backend = driver(device);
    if (!backend || strcmp(backend, "vulkan")) return buffer;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < SLOTS; i++)
        if (!transfers[i].buffer) {
            transfers[i] = (struct transfer){buffer, device, info->size};
            break;
        }
    pthread_mutex_unlock(&lock);
    return buffer;
}

static void release_transfer(void *device, void *buffer) {
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < SLOTS; i++)
        if (transfers[i].buffer == buffer) transfers[i] = (struct transfer){0};
    pthread_mutex_unlock(&lock);
    release(device, buffer);
}

static void destroy_device(void *device) {
    forget_texture();
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < SLOTS; i++) {
        if (transfers[i].device == device) transfers[i] = (struct transfer){0};
        if (commands[i].device == device) commands[i] = (struct command){0};
    }
    pthread_mutex_unlock(&lock);
    destroy(device);
}

static void *acquire_command(void *device) {
    void *cmd = acquire(device);
    if (!cmd) return NULL;
    // A canceled or explicitly fenced command can return from the pool.
    pthread_mutex_lock(&lock);
    unsigned slot = next_command++ % SLOTS;
    for (unsigned i = 0; i < SLOTS; i++)
        if (commands[i].cmd == cmd) { slot = i; break; }
    commands[slot] = (struct command){.cmd = cmd, .device = device};
    pthread_mutex_unlock(&lock);
    return cmd;
}

static void *begin_copy(void *cmd) {
    void *pass = begin(cmd);
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < SLOTS; i++)
        if (commands[i].cmd == cmd) commands[i].pass = pass;
    pthread_mutex_unlock(&lock);
    return pass;
}

static void upload_texture(void *pass, const struct texture_source *src, const void *dst, bool cycle) {
    if (atomic_load(&fresh)) {
        const struct region *r = dst;
        pthread_mutex_lock(&lock);
        void *image = atomic_exchange(&fresh, NULL);
        bool first = image && pass && src && r && cycle && image == r->texture && !r->mip && !r->layer &&
                     !r->x && !r->y && !r->z && r->d == 1 && r->w == width && r->h == height;
        bool log = first && !reported_image;
        if (first) reported_image = true;
        pthread_mutex_unlock(&lock);
        if (first) cycle = false;
        if (log) fprintf(stderr, "pinguin: SDL Vulkan first full upload reuses initial image\n");
    }
    // Count capacity at the start of each new transfer, not every subregion.
    if (pass && src && src->offset == 0) {
        pthread_mutex_lock(&lock);
        for (unsigned i = 0; i < SLOTS; i++) {
            struct command *c = &commands[i];
            if (c->pass != pass) continue;
            for (unsigned j = 0; j < SLOTS; j++) {
                const struct transfer *t = &transfers[j];
                if (t->device == c->device && t->buffer == src->buffer) c->bytes += t->size;
            }
        }
        pthread_mutex_unlock(&lock);
    }
    upload(pass, src, dst, cycle);
}

static bool submit_command(void *cmd) {
    void *device = NULL;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < SLOTS; i++) {
        struct command *c = &commands[i];
        if (c->cmd != cmd) continue;
        if (c->bytes >= BATCH) device = c->device;
        *c = (struct command){0};
        break;
    }
    bool log = device && !reported;
    if (log) reported = true;
    pthread_mutex_unlock(&lock);
    if (!device) return submit(cmd);
    // Submit exactly once. SDL waits for this batch and cleans up earlier
    // completed commands without waiting for unrelated work queued later.
    void *fence = submit_fenced(cmd);
    if (!fence) return false;
    bool ok = wait_fences(device, true, &fence, 1);
    release_fence(device, fence);
    if (log) fprintf(stderr, "pinguin: SDL Vulkan upload batch fence %s\n", ok ? "complete" : "failed");
    return ok;
}

// Zero-based slots in SDL's append-only dynapi v2 (SDL_dynapi_procs.h).
// Ask the very library that owns the table for its implementation, even
// when it was loaded with RTLD_LOCAL, an absolute path or a private RPATH.
int32_t SDL_DYNAPI_entry(uint32_t api, void *table, uint32_t size) {
    Dl_info owner;
    if (api != 2 || !table || !dladdr(table, &owner)) return -1;
    void *lib = dlopen(owner.dli_fname, RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
    if (!lib) return -1;
    int32_t (*fill)(uint32_t, void *, uint32_t) = dlsym(lib, "SDL_DYNAPI_entry");
    int32_t result = fill ? fill(api, table, size) : -1;
    // Keep an unfamiliar build's complete original table. No other SDL is
    // located or loaded if its exports or the table layout don't match.
    static const char *const required[] = {
        "SDL_GetVersion", "SDL_GetGPUDeviceDriver", "SDL_AcquireGPUCommandBuffer", "SDL_BeginGPUCopyPass",
        "SDL_CreateGPUTransferBuffer", "SDL_ReleaseGPUTransferBuffer", "SDL_UploadToGPUTexture",
        "SDL_SubmitGPUCommandBuffer", "SDL_SubmitGPUCommandBufferAndAcquireFence",
        "SDL_WaitForGPUFences", "SDL_ReleaseGPUFence", "SDL_DestroyGPUDevice",
        "SDL_CreateGPUTexture", "SDL_ReleaseGPUTexture", "SDL_DownloadFromGPUTexture",
        "SDL_CopyGPUTextureToTexture", "SDL_BlitGPUTexture", "SDL_BindGPUComputeSamplers",
        "SDL_BindGPUFragmentSamplers", "SDL_BindGPUVertexSamplers"
    };
    bool compatible = result == 0 && size == 1270 * sizeof(void *);
    for (unsigned i = 0; compatible && i < sizeof(required) / sizeof(*required); i++)
        compatible = dlsym(lib, required[i]) != NULL;
    dlclose(lib);
    if (!compatible) {
        fprintf(stderr, "pinguin: keeping original SDL dispatch (table %u bytes or missing exports)\n", size);
        return result;
    }
    void **slots = table;
    int (*version)(void) = slots[534];
    int v = version();
    if (v != 3004011 && v != 3004012) {
        fprintf(stderr, "pinguin: keeping original SDL %d dispatch\n", v);
        return 0;
    }
    pthread_mutex_lock(&lock);
    if (!submit) {
        driver = slots[300];
        submit_fenced = slots[922];
        wait_fences = slots[974];
        release_fence = slots[716];
        acquire = slots[16]; slots[16] = acquire_command;
        begin = slots[31]; slots[31] = begin_copy;
        bind_compute = slots[36]; slots[36] = compute_samplers;
        bind_fragment = slots[39]; slots[39] = fragment_samplers;
        bind_vertex = slots[45]; slots[45] = vertex_samplers;
        blit = slots[48]; slots[48] = blit_texture;
        copy_image = slots[86]; slots[86] = copy_texture;
        create_image = slots[102]; slots[102] = create_texture;
        create = slots[103]; slots[103] = create_transfer;
        destroy = slots[137]; slots[137] = destroy_device;
        download = slots[156]; slots[156] = download_texture;
        release_image = slots[720]; slots[720] = release_texture;
        release = slots[721]; slots[721] = release_transfer;
        upload = slots[962]; slots[962] = upload_texture;
        submit = slots[921]; slots[921] = submit_command;
        fprintf(stderr, "pinguin: SDL %d upload tracking enabled\n", v);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}
