// Presents frames with SDL3's GPU API on Vulkan, as FNA3D does (Terraria): a window, a device claiming it, and frames
// that only clear the swapchain texture. Says how many frames it submitted and how long the first took. SDL3 is opened
// at run time from the path given as the first argument; the build has no SDL3 headers.
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

typedef struct {
    void *texture;
    uint32_t mip_level, layer_or_depth_plane;
    float clear_color[4];
    int load_op, store_op;
    void *resolve_texture;
    uint32_t resolve_mip_level, resolve_layer;
    bool cycle, cycle_resolve_texture;
    uint8_t padding1, padding2;
} color_target;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

#define LOAD(name, result, ...)                                                    \
    result (*name)(__VA_ARGS__) = (result (*)(__VA_ARGS__))dlsym(sdl, #name);      \
    if (!name) return printf("sdlgpu: no %s\n", #name), 2

int main(int argc, char **argv) {
    void *sdl = dlopen(argc > 1 ? argv[1] : "libSDL3.so.0", RTLD_NOW);
    if (!sdl) return printf("sdlgpu: %s\n", dlerror()), 2;
    LOAD(SDL_Init, bool, uint32_t);
    LOAD(SDL_GetError, const char *, void);
    LOAD(SDL_CreateWindow, void *, const char *, int, int, uint64_t);
    LOAD(SDL_CreateGPUDevice, void *, uint32_t, bool, const char *);
    LOAD(SDL_ClaimWindowForGPUDevice, bool, void *, void *);
    LOAD(SDL_AcquireGPUCommandBuffer, void *, void *);
    LOAD(SDL_WaitAndAcquireGPUSwapchainTexture, bool, void *, void *, void **, uint32_t *, uint32_t *);
    LOAD(SDL_BeginGPURenderPass, void *, void *, const color_target *, uint32_t, const void *);
    LOAD(SDL_EndGPURenderPass, void, void *);
    LOAD(SDL_SubmitGPUCommandBuffer, bool, void *);
    LOAD(SDL_WaitForGPUIdle, bool, void *);
    if (!SDL_Init(0x20 /* SDL_INIT_VIDEO */)) return printf("sdlgpu: SDL_Init: %s\n", SDL_GetError()), 2;
    // A size as the second argument ("854x480"): a window as large as the screen has its frames go to the app from
    // the GPU, as games' do.
    int width = 320, height = 240;
    if (argc > 2) sscanf(argv[2], "%dx%d", &width, &height);
    void *window = SDL_CreateWindow("sdlgpu", width, height, 0);
    if (!window) return printf("sdlgpu: SDL_CreateWindow: %s\n", SDL_GetError()), 2;
    void *device = SDL_CreateGPUDevice(1u << 1 /* SPIR-V */, false, "vulkan");
    if (!device) return printf("sdlgpu: SDL_CreateGPUDevice: %s\n", SDL_GetError()), 2;
    if (!SDL_ClaimWindowForGPUDevice(device, window)) return printf("sdlgpu: claim: %s\n", SDL_GetError()), 2;
    double began = now(), first = -1;
    int frames = 0;
    for (; frames < 60; frames++) {
        void *commands = SDL_AcquireGPUCommandBuffer(device);
        void *texture = NULL;
        uint32_t w = 0, h = 0;
        if (!commands || !SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &texture, &w, &h))
            return printf("sdlgpu: frame %d: %s\n", frames, SDL_GetError()), 1;
        if (texture) {
            color_target target = {.texture = texture, .clear_color = {1, 0, 1, 1}, .load_op = 1 /* CLEAR */,
                                   .store_op = 0 /* STORE */};
            void *pass = SDL_BeginGPURenderPass(commands, &target, 1, NULL);
            if (pass) SDL_EndGPURenderPass(pass);
        }
        if (!SDL_SubmitGPUCommandBuffer(commands)) return printf("sdlgpu: submit: %s\n", SDL_GetError()), 1;
        if (first < 0) first = now() - began;
    }
    SDL_WaitForGPUIdle(device);
    printf("sdlgpu: %d frames presented in %.1f s, the first after %.0f ms\n", frames, now() - began, first * 1e3);
    fflush(stdout);
    return 0;
}
