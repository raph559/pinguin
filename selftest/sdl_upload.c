// SDL_GPU upload-only loading phase with a claimed window, followed by readback.
// Build with SDL 3 headers. Resolve the original library by path or through RPATH.
// gcc -O2 -I/path/to/SDL/include selftest/sdl_upload.c -ldl -Wl,--disable-new-dtags,-rpath,'$ORIGIN/lib64' -o upload.x86_64
// Set SDL3_DYNAMIC_API to sdl-upload.so from 4074800e and then the new
// adapter. Set PINGUIN_TEST_VK_MEMORY=1 on the Linux host for counts.
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOAD(f) __typeof__(&f) f = dlsym(lib, #f); if (!f) return fprintf(stderr, "%s\n", dlerror()), 2
#define CHECK(expr) do { if (!(expr)) return fprintf(stderr, "sdl upload failed at %d: %s\n", __LINE__, SDL_GetError()), 1; } while (0)

// Vary all channels and both axes. Repeat one scanline with a
// different marker at the beginning of each row.
static void pattern(Uint32 *pixels, Uint32 side, Uint32 seed) {
    for (Uint32 x = 0; x < side; x++) pixels[x] = (seed + 1) * 0x9e3779b9u + x * 0x01030507u;
    for (Uint32 y = 1; y < side; y++) {
        memcpy(pixels + y * side, pixels, side * 4);
        pixels[y * side] ^= y;
    }
}

int main(int argc, char **argv) {
    void *lib = dlopen(argc > 1 ? argv[1] : "libSDL3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return fprintf(stderr, "%s\n", dlerror()), 2;
    LOAD(SDL_Init);
    bool (*load_vk)(const char *) = dlsym(lib, "SDL_Vulkan_LoadLibrary");
    LOAD(SDL_GetCurrentVideoDriver);
    LOAD(SDL_GetVersion);
    LOAD(SDL_GetError);
    LOAD(SDL_CreateWindow);
    LOAD(SDL_CreateGPUDevice);
    LOAD(SDL_ClaimWindowForGPUDevice);
    LOAD(SDL_CreateGPUTransferBuffer);
    LOAD(SDL_CreateGPUTexture);
    LOAD(SDL_AcquireGPUCommandBuffer);
    LOAD(SDL_BeginGPUCopyPass);
    LOAD(SDL_EndGPUCopyPass);
    LOAD(SDL_MapGPUTransferBuffer);
    LOAD(SDL_UnmapGPUTransferBuffer);
    LOAD(SDL_UploadToGPUTexture);
    LOAD(SDL_DownloadFromGPUTexture);
    LOAD(SDL_SubmitGPUCommandBuffer);
    LOAD(SDL_WaitForGPUIdle);
    LOAD(SDL_ReleaseGPUTransferBuffer);
    LOAD(SDL_ReleaseGPUTexture);
    LOAD(SDL_DestroyGPUDevice);
    LOAD(SDL_DestroyWindow);
    LOAD(SDL_Quit);
    fprintf(stderr, "sdl upload version %d\n", SDL_GetVersion());
    CHECK(SDL_Init(SDL_INIT_VIDEO));
    fprintf(stderr, "sdl video %s\n", SDL_GetCurrentVideoDriver());
    CHECK(load_vk && load_vk(NULL));
    SDL_Window *window = SDL_CreateWindow("upload", 854, 480, 0);
    SDL_GPUDevice *dev = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
    CHECK(window && dev && SDL_ClaimWindowForGPUDevice(dev, window));

    // Each 9 MiB texture overflows the remaining space in a 16 MiB buffer.
    // FNA3D starts a batch with a fresh map and cycles four times before submitting.
    enum { BATCH = 5, N = 8 * BATCH, SIDE = 1536 };
    SDL_GPUTransferBufferCreateInfo info = {.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = 16 << 20};
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(dev, &info);
    CHECK(upload);
    SDL_GPUTextureCreateInfo tex = {.type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER, .width = SIDE, .height = SIDE, .layer_count_or_depth = 1, .num_levels = 1};
    SDL_GPUTexture *images[N + 1];
    SDL_GPUCommandBuffer *cmd = NULL;
    SDL_GPUCopyPass *pass = NULL;
    for (int i = 0; i <= N; i++) {
        if (i % BATCH == 0) {
            cmd = SDL_AcquireGPUCommandBuffer(dev);
            CHECK(cmd);
            pass = SDL_BeginGPUCopyPass(cmd);
            CHECK(pass);
        }
        // A final 16 MiB upload uses a temporary buffer released while still in flight.
        if (i == N) tex.width = tex.height = 2048;
        tex.format = i & 1 ? SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        SDL_GPUTransferBuffer *src = i == N ? SDL_CreateGPUTransferBuffer(dev, &info) : upload;
        images[i] = SDL_CreateGPUTexture(dev, &tex);
        CHECK(src && images[i]);
        void *bytes = SDL_MapGPUTransferBuffer(dev, src, i != N);
        CHECK(bytes);
        pattern(bytes, tex.width, i);
        SDL_UnmapGPUTransferBuffer(dev, src);
        SDL_GPUTextureTransferInfo from = {.transfer_buffer = src};
        SDL_GPUTextureRegion to = {.texture = images[i], .w = tex.width, .h = tex.height, .d = 1};
        // FNA3D requests cycling even for the first complete level.
        SDL_UploadToGPUTexture(pass, &from, &to, true);
        if (i == N) SDL_ReleaseGPUTransferBuffer(dev, src);
        if ((i + 1) % BATCH == 0 || i == N) {
            SDL_EndGPUCopyPass(pass);
            CHECK(SDL_SubmitGPUCommandBuffer(cmd));
            fprintf(stderr, "sdl upload submitted %d\n", i + 1);
        }
    }
    CHECK(SDL_WaitForGPUIdle(dev));
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    Uint32 *expected = malloc(info.size);
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(dev, &info);
    CHECK(download && expected);
    for (int i = 0; i <= N; i++) {
        Uint32 side = i == N ? 2048 : SIDE;
        cmd = SDL_AcquireGPUCommandBuffer(dev);
        CHECK(cmd);
        pass = SDL_BeginGPUCopyPass(cmd);
        CHECK(pass);
        SDL_GPUTextureRegion from = {.texture = images[i], .w = side, .h = side, .d = 1};
        SDL_GPUTextureTransferInfo to = {.transfer_buffer = download};
        SDL_DownloadFromGPUTexture(pass, &from, &to);
        SDL_EndGPUCopyPass(pass);
        CHECK(SDL_SubmitGPUCommandBuffer(cmd) && SDL_WaitForGPUIdle(dev));
        const void *pixels = SDL_MapGPUTransferBuffer(dev, download, false);
        pattern(expected, side, i);
        CHECK(pixels && !memcmp(pixels, expected, side * side * 4));
        SDL_UnmapGPUTransferBuffer(dev, download);
    }
    free(expected);
    SDL_ReleaseGPUTransferBuffer(dev, download);
    SDL_ReleaseGPUTransferBuffer(dev, upload);
    for (int i = 0; i <= N; i++) SDL_ReleaseGPUTexture(dev, images[i]);
    SDL_DestroyGPUDevice(dev);
    SDL_DestroyWindow(window);
    SDL_Quit();
    fprintf(stderr, "sdl upload verified %d textures\n", N + 1);
    return 0;
}
