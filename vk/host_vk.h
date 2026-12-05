#pragma once
#include "mdnative.h"
#include <stddef.h>

// Builds the hostcall table that serves the guest libvulkan from `vulkan`, the host's Vulkan library (KosmicKrisp on
// iOS, the Linux loader in the PC tests). `gl` is the GLES table to keep beside it, or NULL. The result replaces
// both: pass it to md_native_set_hostcalls.
const md_native_hostcall *md_vk_host_table(void *vulkan, const md_native_hostcall *gl, size_t gl_count,
                                           size_t *count);
// The Vulkan function at `index` in that table, or NULL (md_native_hostcall_report).
const char *md_vk_host_call_name(size_t index);
// Which calls of that table are fast (command recording, descriptor updates): for md_native_set_fast_hostcalls.
const uint8_t *md_vk_fast_hostcalls(void);
// "vulkan per second: submits N, render passes N, ..." over the last host call report's window of `seconds`, with what
// dynamic render passes loaded and stored, into out (empty for no window). Call after md_native_hostcall_report.
void md_vk_call_report(char *out, size_t cap, double seconds);
// "stores, Mpx/s, by next use: ..." over the last `seconds`: what each stored attachment was used for next (loaded by a
// pass, read, shown, or overwritten unused), and what the depth store prediction removed.
void md_vk_store_report(char *out, size_t cap, double seconds);
// For the next session: trace the commands around passes (twice, about 70 and 110 s in), and with
// `predict_depth_stores` turn a depth store that has always been overwritten unused into DONT_CARE (bench only: a
// wrong guess draws a frame with a stale depth buffer).
void md_vk_set_pass_options(int trace_passes, int predict_depth_stores);
// The next line of a finished trace ("pass trace N ..."), 1 when there was one.
int md_vk_pass_trace_line(char *out, size_t cap);
// Optional Metal bridge for Vulkan drivers that expose MTLHeap via VK_EXT_external_memory_metal rather than
// kk_pinguin_image_texture: creates a retained id<MTLTexture> aliasing the image's heap slice, and releases it when
// the image is destroyed.
typedef void *(*md_vk_heap_texture_fn)(void *mtl_heap, uint64_t offset, uint32_t width, uint32_t height,
                                       uint32_t vk_format, uint32_t vk_usage, uint32_t vk_flags);
typedef void (*md_vk_release_texture_fn)(void *mtl_texture);
void md_vk_set_metal_heap_bridge(md_vk_heap_texture_fn make_texture, md_vk_release_texture_fn release_texture);
// Receives KosmicKrisp's Metal 4 commit GPU start/end timestamps (seconds, CACurrentMediaTime domain) for unified
// GPU busy accounting alongside the app's own Metal 3 presenter buffers.
void md_vk_set_gpu_span_callback(void (*fn)(double start, double end));
