#pragma once
#include "mdnative.h"
#include <stddef.h>

// Builds the hostcall table that serves the guest libvulkan from `vulkan`, the host's Vulkan library (MoltenVK on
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
