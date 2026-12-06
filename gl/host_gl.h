#pragma once
#include "pinguin.h"
#include <stddef.h>

// The hostcall table that serves the guest libEGL.so.1 and libGLESv2.so.2 (gl/guest_egl.c, gl/generated),
// resolved in dlopen handles of the host's EGL and GLES libraries. Register it with pinguin_native_set_hostcalls.
const pinguin_native_hostcall *pinguin_gl_host_table(void *egl, void *gles, size_t *count);
