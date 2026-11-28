#pragma once
#include "mdnative.h"
#include <stddef.h>

// The hostcall table that serves the guest libEGL.so.1 and libGLESv2.so.2 (gl/guest_egl.c, gl/generated),
// resolved in dlopen handles of the host's EGL and GLES libraries. Register it with md_native_set_hostcalls.
const md_native_hostcall *md_gl_host_table(void *egl, void *gles, size_t *count);
