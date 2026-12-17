#pragma once
#include "pinguin.h"
#include <stddef.h>

// Builds the hostcall table that serves the guest libvulkan from `vulkan`, the host's Vulkan library (KosmicKrisp on
// iOS, the Linux loader in the PC tests). `gl` is the GLES table to keep beside it, or NULL. The result replaces
// both: pass it to pinguin_native_set_hostcalls.
const pinguin_native_hostcall *pinguin_vk_host_table(void *vulkan, const pinguin_native_hostcall *gl, size_t gl_count,
                                           size_t *count);
// The Vulkan function at `index` in that table, or NULL (pinguin_native_hostcall_report).
const char *pinguin_vk_host_call_name(size_t index);
// Which calls of that table are fast (command recording, descriptor updates): for pinguin_native_set_fast_hostcalls.
const uint8_t *pinguin_vk_fast_hostcalls(void);
// "vulkan per second: submits N, render passes N, ..." over the last host call report's window of `seconds`, with what
// dynamic render passes loaded and stored, into out (empty for no window). Call after pinguin_native_hostcall_report.
void pinguin_vk_call_report(char *out, size_t cap, double seconds);
// "vulkan passes started again after barriers only, per second: N; by the first barrier ...; most often ...": of the
// passes that started again on what the one before stored with only barriers between, what the first barrier recorded
// after the end did, over the last `seconds` (empty when none did). Its own counts, read and reset at each call.
void pinguin_vk_split_report(char *out, size_t cap, double seconds);
// "vulkan memory: N MiB allocated in N blocks; images N MiB (RGBA/BGRA8 N, ASTC N, BC N, other N; N images), buffers
// N MiB (N); N of unknown size": what every process's devices hold now, by the memory requirements of each image and
// buffer (bindings may alias). Empty without a device.
void pinguin_vk_memory_report(char *out, size_t cap);
// "vulkan targets drawn into most, per second over N s: WxH FORMAT, N passes, N draws; ...": the attachments passes drew
// into most since the last call, by size and format (a game's own motion vectors would show as a two-channel float
// target the size of its scene). Its own counts, read and reset at each call.
void pinguin_vk_targets_report(char *out, size_t cap, double seconds);
// "stores, Mpx/s, by next use: ..." over the last `seconds`: what each stored attachment was used for next (loaded by a
// pass, read by a copy or a shader, shown, or overwritten unused), and what the depth store prediction removed.
void pinguin_vk_store_report(char *out, size_t cap, double seconds);
// For the next session: trace the commands around passes (twice, about 70 and 110 s in), and with
// `predict_depth_stores` turn the depth store prediction on and off by turns of report windows, to compare the GPU's
// time with and without. The prediction, on unless PINGUIN_VK_KEEP_DEPTH_STORES is set, makes a depth store that has
// been overwritten unused 16 times running DONT_CARE; a wrong guess draws one frame with a stale depth buffer, and that
// pass is never predicted again.
void pinguin_vk_set_pass_options(int trace_passes, int predict_depth_stores);
// The next line of a finished trace ("pass trace N ..."), 1 when there was one.
int pinguin_vk_pass_trace_line(char *out, size_t cap);
// Optional Metal bridge for Vulkan drivers that expose MTLHeap via VK_EXT_external_memory_metal rather than
// kk_pinguin_image_texture: creates a retained id<MTLTexture> aliasing the image's heap slice, and releases it when
// the image is destroyed.
typedef void *(*pinguin_vk_heap_texture_fn)(void *mtl_heap, uint64_t offset, uint32_t width, uint32_t height,
                                       uint32_t vk_format, uint32_t vk_usage, uint32_t vk_flags);
typedef void (*pinguin_vk_release_texture_fn)(void *mtl_texture);
void pinguin_vk_set_metal_heap_bridge(pinguin_vk_heap_texture_fn make_texture, pinguin_vk_release_texture_fn release_texture);
// Receives KosmicKrisp's Metal 4 commit GPU start/end timestamps (seconds, CACurrentMediaTime domain) for unified
// GPU busy accounting alongside the app's own Metal 3 presenter buffers.
void pinguin_vk_set_gpu_span_callback(void (*fn)(double start, double end));
