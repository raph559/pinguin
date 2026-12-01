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
