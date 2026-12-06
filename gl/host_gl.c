// Host side of the GLES/EGL forwarding: the hostcall table for gl/generated/gl_functions.h, resolved in the
// host's EGL and GLES libraries (ANGLE on Metal on iOS, Mesa in the PC tests).
#include "host_gl.h"
#include "generated/gl_functions.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>

static pinguin_native_hostcall table[PINGUIN_GL_FIRST + PINGUIN_GL_COUNT];
static void *(*get_platform_display)(unsigned platform, void *native, const intptr_t *attribs);
static void *(*get_display)(void *native);
static void *display;
static pthread_once_t display_once = PTHREAD_ONCE_INIT;

static void open_display(void) {
#ifdef __APPLE__
    // EGL_PLATFORM_ANGLE_ANGLE with EGL_PLATFORM_ANGLE_TYPE_ANGLE = EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE.
    static const intptr_t attribs[] = {0x3203, 0x3489, 0x3038};
    if (get_platform_display) display = get_platform_display(0x3202, NULL, attribs);
#else
    // EGL_PLATFORM_SURFACELESS_MESA: the PC tests render off screen.
    if (get_platform_display) display = get_platform_display(0x31DD, NULL, NULL);
#endif
    if (!display && get_display) display = get_display(NULL);
}

// Every guest program shares this display; see guest_egl.c's eglTerminate.
static void *host_get_display(void) {
    pthread_once(&display_once, open_display);
    return display;
}

static uint32_t host_has(uint32_t index) {
    return index < PINGUIN_GL_FIRST + PINGUIN_GL_COUNT && table[index].fn != NULL;
}

const pinguin_native_hostcall *pinguin_gl_host_table(void *egl, void *gles, size_t *count) {
    void *(*proc)(const char *) = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
    get_platform_display = (void *(*)(unsigned, void *, const intptr_t *))dlsym(egl, "eglGetPlatformDisplay");
    if (!get_platform_display && proc)
        get_platform_display = (void *(*)(unsigned, void *, const intptr_t *))proc("eglGetPlatformDisplayEXT");
    get_display = (void *(*)(void *))dlsym(egl, "eglGetDisplay");
    table[0] = (pinguin_native_hostcall){(const void *)host_get_display, "p"};
    table[1] = (pinguin_native_hostcall){(const void *)host_has, "uu"};
    for (int i = 0; i < PINGUIN_GL_COUNT; i++) {
        const char *name = pinguin_gl_functions[i].name;
        void *fn = NULL;
        // A host function that takes a callback would call guest code directly: the guest has a no-op instead.
        if (!pinguin_gl_functions[i].callback) {
            fn = dlsym(name[0] == 'e' ? egl : gles, name);
            if (!fn && proc) fn = proc(name);
        }
        table[PINGUIN_GL_FIRST + i] = (pinguin_native_hostcall){fn, pinguin_gl_functions[i].sig};
    }
    *count = PINGUIN_GL_FIRST + PINGUIN_GL_COUNT;
    return table;
}
