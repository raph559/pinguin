// SDL_GPU upload-only loading phase with a claimed window, followed by readback.
// Build with SDL 3 headers. Resolve the original library by path or through RPATH.
// gcc -O2 -I/path/to/SDL/include selftest/sdl_upload.c -ldl -Wl,--disable-new-dtags,-rpath,'$ORIGIN/lib64' -o upload.x86_64
// With SDL 3.4.12 in lib64, compare SDL3_DYNAMIC_API= against the packaged
// sdl-upload.so. Set PINGUIN_TEST_VK_MEMORY=1 on the Linux host for counts.
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#define LOAD(f) __typeof__(&f) f = dlsym(lib, #f); if (!f) return fprintf(stderr, "%s\n", dlerror()), 2
#define CHECK(expr) do { if (!(expr)) return fprintf(stderr, "sdl upload failed at %d: %s\n", __LINE__, SDL_GetError()), 1; } while (0)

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
        SDL_GPUTransferBuffer *src = i == N ? SDL_CreateGPUTransferBuffer(dev, &info) : upload;
        images[i] = SDL_CreateGPUTexture(dev, &tex);
        CHECK(src && images[i]);
        void *bytes = SDL_MapGPUTransferBuffer(dev, src, i != N);
        CHECK(bytes);
        memset(bytes, i + 1, tex.width * tex.height * 4);
        SDL_UnmapGPUTransferBuffer(dev, src);
        SDL_GPUTextureTransferInfo from = {.transfer_buffer = src};
        SDL_GPUTextureRegion to = {.texture = images[i], .w = tex.width, .h = tex.height, .d = 1};
        SDL_UploadToGPUTexture(pass, &from, &to, false);
        if (i == N) SDL_ReleaseGPUTransferBuffer(dev, src);
        if ((i + 1) % BATCH == 0 || i == N) {
            SDL_EndGPUCopyPass(pass);
            CHECK(SDL_SubmitGPUCommandBuffer(cmd));
            fprintf(stderr, "sdl upload submitted %d\n", i + 1);
        }
    }
    CHECK(SDL_WaitForGPUIdle(dev));
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = (N + 1) * 512;
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(dev, &info);
    CHECK(download);
    cmd = SDL_AcquireGPUCommandBuffer(dev);
    CHECK(cmd);
    pass = SDL_BeginGPUCopyPass(cmd);
    CHECK(pass);
    for (int i = 0; i <= N; i++) {
        for (int j = 0; j < 2; j++) {
            Uint32 pos = j ? (i == N ? 2048 : SIDE) - 1 : 0;
            SDL_GPUTextureRegion from = {.texture = images[i], .x = pos, .y = pos, .w = 1, .h = 1, .d = 1};
            SDL_GPUTextureTransferInfo to = {.transfer_buffer = download, .offset = (i * 2 + j) * 256};
            SDL_DownloadFromGPUTexture(pass, &from, &to);
        }
    }
    SDL_EndGPUCopyPass(pass);
    CHECK(SDL_SubmitGPUCommandBuffer(cmd) && SDL_WaitForGPUIdle(dev));
    const Uint8 *pixels = SDL_MapGPUTransferBuffer(dev, download, false);
    CHECK(pixels);
    for (int i = 0; i <= N; i++)
        for (int j = 0; j < 2; j++)
            for (int k = 0; k < 4; k++)
                CHECK(pixels[(i * 2 + j) * 256 + k] == i + 1);
    SDL_UnmapGPUTransferBuffer(dev, download);
    SDL_ReleaseGPUTransferBuffer(dev, download);
    SDL_ReleaseGPUTransferBuffer(dev, upload);
    for (int i = 0; i <= N; i++) SDL_ReleaseGPUTexture(dev, images[i]);
    SDL_DestroyGPUDevice(dev);
    SDL_DestroyWindow(window);
    SDL_Quit();
    fprintf(stderr, "sdl upload verified %d textures\n", N + 1);
    return 0;
}
