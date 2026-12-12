// A private SDL-shaped table for testing the x86-64 adapter without SDL or a GPU.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static int version = 3004011;
static const char *backend = "vulkan";
static int device, cmd, pass, buffer, fence;
static int normal, fenced, waited, released;
static bool fail_submit, fail_wait;
static void *slots[1270];

int SDL_GetVersion(void) { return version; }
const char *SDL_GetGPUDeviceDriver(void *dev) { assert(dev == &device); return backend; }
void *SDL_AcquireGPUCommandBuffer(void *dev) { assert(dev == &device); return &cmd; }
void *SDL_BeginGPUCopyPass(void *c) { assert(c == &cmd); return &pass; }
void *SDL_CreateGPUTransferBuffer(void *dev, const void *info) { assert(dev == &device && info); return &buffer; }
void SDL_ReleaseGPUTransferBuffer(void *dev, void *b) { assert(dev == &device && b == &buffer); }
void SDL_DestroyGPUDevice(void *dev) { assert(dev == &device); }
void SDL_UploadToGPUTexture(void *p, const void *src, const void *dst, bool cycle) {
    assert(p == &pass && src && !dst && !cycle);
}
bool SDL_SubmitGPUCommandBuffer(void *c) { assert(c == &cmd); normal++; return true; }
void *SDL_SubmitGPUCommandBufferAndAcquireFence(void *c) {
    assert(c == &cmd);
    fenced++;
    return fail_submit ? NULL : &fence;
}
bool SDL_WaitForGPUFences(void *dev, bool all, void *const *fences, uint32_t n) {
    assert(dev == &device && all && n == 1 && *fences == &fence);
    waited++;
    return !fail_wait;
}
void SDL_ReleaseGPUFence(void *dev, void *f) { assert(dev == &device && f == &fence); released++; }

int32_t SDL_DYNAPI_entry(uint32_t api, void *table, uint32_t size) {
    assert(api == 2 && size <= sizeof(slots) && table == slots);
    slots[16] = SDL_AcquireGPUCommandBuffer;
    slots[31] = SDL_BeginGPUCopyPass;
    slots[103] = SDL_CreateGPUTransferBuffer;
    slots[137] = SDL_DestroyGPUDevice;
    slots[300] = SDL_GetGPUDeviceDriver;
    slots[534] = SDL_GetVersion;
    slots[716] = SDL_ReleaseGPUFence;
    slots[721] = SDL_ReleaseGPUTransferBuffer;
    slots[921] = SDL_SubmitGPUCommandBuffer;
    slots[922] = SDL_SubmitGPUCommandBufferAndAcquireFence;
    slots[962] = SDL_UploadToGPUTexture;
    slots[974] = SDL_WaitForGPUFences;
    return 0;
}

#define CALL(slot, fn) ((__typeof__(&SDL_##fn))slots[slot])
static void record(unsigned usage, unsigned mib, int maps, unsigned offset) {
    uint32_t info[] = {usage, mib << 20, 0};
    void *b = CALL(103, CreateGPUTransferBuffer)(&device, info);
    void *c = CALL(16, AcquireGPUCommandBuffer)(&device);
    void *p = CALL(31, BeginGPUCopyPass)(c);
    struct { void *b; uint32_t offset, pixels, rows; } src = {b, offset, 0, 0};
    for (int i = 0; i < maps; i++) CALL(962, UploadToGPUTexture)(p, &src, NULL, false);
    CALL(721, ReleaseGPUTransferBuffer)(&device, b);
}

void exercise(int32_t (*entry)(uint32_t, void *, uint32_t)) {
    assert(entry(1, slots, sizeof(slots)) < 0);
    assert(entry(2, slots, sizeof(slots) - 8) == 0 && slots[921] == SDL_SubmitGPUCommandBuffer);
    version = 3004022;
    assert(entry(2, slots, sizeof(slots)) == 0 && slots[921] == SDL_SubmitGPUCommandBuffer);
    version = 3004011;
    assert(entry(2, slots, sizeof(slots)) == 0 && slots[921] != SDL_SubmitGPUCommandBuffer);
    assert(slots[922] == SDL_SubmitGPUCommandBufferAndAcquireFence);
    bool (*send)(void *) = slots[921];
    record(1, 16, 5, 0); assert(send(&cmd));
    record(0, 8, 10, 0); assert(send(&cmd));
    record(0, 16, 3, 0); assert(send(&cmd));
    record(0, 16, 5, 4); assert(send(&cmd));
    backend = "other";
    record(0, 16, 5, 0); assert(send(&cmd));
    backend = "vulkan";
    record(0, 16, 5, 0);  // Canceled, then recycled for an ordinary command.
    assert(send(CALL(16, AcquireGPUCommandBuffer)(&device)));
    assert(normal == 6 && fenced == 0);
    record(0, 16, 5, 0); assert(send(&cmd));
    fail_wait = true;
    record(0, 64, 1, 0); assert(!send(&cmd));
    fail_submit = true;
    record(0, 16, 4, 0); assert(!send(&cmd));
    assert(normal == 6 && fenced == 3 && waited == 2 && released == 2);
    CALL(137, DestroyGPUDevice)(&device);
}
