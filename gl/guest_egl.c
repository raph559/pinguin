// Guest libEGL.so.1: forwards EGL to the host's EGL (ANGLE on Metal in Pinguin) through hostcalls.
// The host has no X11 windows, so a window surface is a host pbuffer of the window's size. eglSwapBuffers reads
// the pbuffer back and puts it into the X window with XPutImage.
#define _GNU_SOURCE
#define EGL_NO_X11
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "generated/gl_functions.h"

#define H(name) mdh_##name
EGLDisplay mdh_get_display(void);
EGLBoolean mdh_has(EGLint index);
EGLBoolean mdh_eglChooseConfig(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
EGLBoolean mdh_eglGetConfigAttrib(EGLDisplay, EGLConfig, EGLint, EGLint *);
EGLSurface mdh_eglCreatePbufferSurface(EGLDisplay, EGLConfig, const EGLint *);
EGLBoolean mdh_eglSwapBuffers(EGLDisplay, EGLSurface);
EGLBoolean mdh_eglDestroySurface(EGLDisplay, EGLSurface);
EGLBoolean mdh_eglTerminate(EGLDisplay);
EGLSurface mdh_eglGetCurrentSurface(EGLint);
void mdh_glReadPixels(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
void mdh_glGetIntegerv(GLenum, GLint *);
void mdh_glBindFramebuffer(GLenum, GLuint);
void mdh_glPixelStorei(GLenum, GLint);
extern void *const mdh_entries[];

// The few Xlib calls the present path needs, resolved at run time so non-X programs do not need libX11.
typedef unsigned long XID;
static struct {
    void *(*CreateGC)(void *, XID, unsigned long, void *);
    void *(*CreateImage)(void *, void *, unsigned, int, int, char *, unsigned, unsigned, int, int);
    int (*PutImage)(void *, XID, void *, void *, int, int, int, int, unsigned, unsigned);
    int (*GetGeometry)(void *, XID, XID *, int *, int *, unsigned *, unsigned *, unsigned *, unsigned *);
    int (*DefaultScreen)(void *);
    void *(*DefaultVisual)(void *, int);
    int (*DefaultDepth)(void *, int);
    unsigned long (*VisualIDFromVisual)(void *);
    int (*Flush)(void *);
} X;
static pthread_once_t x_once = PTHREAD_ONCE_INIT;
static int x_ready;

static void load_x(void) {
    void *lib = dlopen("libX11.so.6", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) return;
    X.CreateGC = dlsym(lib, "XCreateGC");
    X.CreateImage = dlsym(lib, "XCreateImage");
    X.PutImage = dlsym(lib, "XPutImage");
    X.GetGeometry = dlsym(lib, "XGetGeometry");
    X.DefaultScreen = dlsym(lib, "XDefaultScreen");
    X.DefaultVisual = dlsym(lib, "XDefaultVisual");
    X.DefaultDepth = dlsym(lib, "XDefaultDepth");
    X.VisualIDFromVisual = dlsym(lib, "XVisualIDFromVisual");
    X.Flush = dlsym(lib, "XFlush");
    x_ready = X.CreateGC && X.CreateImage && X.PutImage && X.GetGeometry && X.DefaultScreen && X.DefaultVisual &&
              X.DefaultDepth && X.VisualIDFromVisual && X.Flush;
}

static int have_x(void) {
    pthread_once(&x_once, load_x);
    return x_ready;
}

struct window_surface {
    struct window_surface *next;
    EGLSurface surface;
    void *display;  // X Display*
    XID window;
    unsigned width, height;
    void *gc, *image;
    uint8_t *rgba, *pixels;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static void *native_display;  // the X display the program passed to eglGetDisplay
static struct window_surface *windows;

static EGLDisplay get_display(void *native) {
    if (native) native_display = native;
    EGLDisplay display = mdh_get_display();
    // Without a host GL table the hostcall returns -ENOSYS.
    return (uintptr_t)display >= (uintptr_t)-4095 ? EGL_NO_DISPLAY : display;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType native) { return get_display((void *)native); }

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native, const EGLAttrib *attribs) {
    return get_display(platform == EGL_PLATFORM_X11_KHR ? native : NULL);
}

EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native, const EGLint *attribs) {
    return get_display(platform == EGL_PLATFORM_X11_KHR ? native : NULL);
}

EGLBoolean eglTerminate(EGLDisplay dpy) {
    // Several programs share the host display: terminating it would end the others' contexts.
    return EGL_TRUE;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attribs, EGLConfig *configs, EGLint size, EGLint *count) {
    EGLint copy[128];
    int n = 0;
    for (; attribs && attribs[n] != EGL_NONE && n < 126; n += 2) {
        copy[n] = attribs[n];
        copy[n + 1] = attribs[n + 1];
        if (attribs[n] == EGL_SURFACE_TYPE && attribs[n + 1] != EGL_DONT_CARE && (attribs[n + 1] & EGL_WINDOW_BIT))
            copy[n + 1] = (attribs[n + 1] & ~EGL_WINDOW_BIT) | EGL_PBUFFER_BIT;
        // Window configs come with an X visual on Linux; the host knows none.
        if (attribs[n] == EGL_NATIVE_VISUAL_ID || attribs[n] == EGL_NATIVE_VISUAL_TYPE ||
            attribs[n] == EGL_NATIVE_RENDERABLE)
            copy[n + 1] = EGL_DONT_CARE;
    }
    copy[n] = EGL_NONE;
    return mdh_eglChooseConfig(dpy, copy, configs, size, count);
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value) {
    if ((attribute == EGL_NATIVE_VISUAL_ID || attribute == EGL_NATIVE_VISUAL_TYPE) && native_display && have_x()) {
        int screen = X.DefaultScreen(native_display);
        *value = attribute == EGL_NATIVE_VISUAL_ID ? (EGLint)X.VisualIDFromVisual(X.DefaultVisual(native_display, screen))
                                                   : 4;  // TrueColor
        return EGL_TRUE;
    }
    if (attribute == EGL_NATIVE_RENDERABLE) { *value = EGL_TRUE; return EGL_TRUE; }
    EGLBoolean ok = mdh_eglGetConfigAttrib(dpy, config, attribute, value);
    if (ok && attribute == EGL_SURFACE_TYPE && (*value & EGL_PBUFFER_BIT)) *value |= EGL_WINDOW_BIT;
    return ok;
}

static EGLSurface create_window_surface(EGLDisplay dpy, EGLConfig config, XID window) {
    if (!native_display || !have_x()) return EGL_NO_SURFACE;
    XID root;
    int x, y;
    unsigned width, height, border, depth;
    if (!X.GetGeometry(native_display, window, &root, &x, &y, &width, &height, &border, &depth)) return EGL_NO_SURFACE;
    struct window_surface *w = calloc(1, sizeof(*w));
    if (!w) return EGL_NO_SURFACE;
    w->rgba = malloc((size_t)width * height * 4);
    w->pixels = malloc((size_t)width * height * 4);
    int screen = X.DefaultScreen(native_display);
    if (w->rgba && w->pixels)
        w->image = X.CreateImage(native_display, X.DefaultVisual(native_display, screen),
                                 (unsigned)X.DefaultDepth(native_display, screen), 2 /* ZPixmap */, 0,
                                 (char *)w->pixels, width, height, 32, (int)width * 4);
    EGLint attribs[] = {EGL_WIDTH, (EGLint)width, EGL_HEIGHT, (EGLint)height, EGL_NONE};
    w->surface = w->image ? mdh_eglCreatePbufferSurface(dpy, config, attribs) : EGL_NO_SURFACE;
    if (w->surface == EGL_NO_SURFACE) {
        free(w->rgba);
        free(w->pixels);
        free(w);
        return EGL_NO_SURFACE;
    }
    w->display = native_display;
    w->window = window;
    w->width = width;
    w->height = height;
    w->gc = X.CreateGC(native_display, window, 0, NULL);
    pthread_mutex_lock(&lock);
    w->next = windows;
    windows = w;
    pthread_mutex_unlock(&lock);
    return w->surface;
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType window, const EGLint *attribs) {
    return create_window_surface(dpy, config, (XID)window);
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config, void *window, const EGLAttrib *attribs) {
    return window ? create_window_surface(dpy, config, *(XID *)window) : EGL_NO_SURFACE;
}

EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config, void *window, const EGLint *attribs) {
    return window ? create_window_surface(dpy, config, *(XID *)window) : EGL_NO_SURFACE;
}

static struct window_surface *find_window(EGLSurface surface) {
    pthread_mutex_lock(&lock);
    struct window_surface *w = windows;
    while (w && w->surface != surface) w = w->next;
    pthread_mutex_unlock(&lock);
    return w;
}

static void present(struct window_surface *w) {
    GLint framebuffer = 0, alignment = 4;
    mdh_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    mdh_glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    if (framebuffer) mdh_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    mdh_glPixelStorei(GL_PACK_ALIGNMENT, 4);
    mdh_glReadPixels(0, 0, (GLsizei)w->width, (GLsizei)w->height, GL_RGBA, GL_UNSIGNED_BYTE, w->rgba);
    mdh_glPixelStorei(GL_PACK_ALIGNMENT, alignment);
    if (framebuffer) mdh_glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)framebuffer);
    // GL rows start at the bottom; a 24-bit TrueColor ZPixmap stores B, G, R, unused.
    for (unsigned row = 0; row < w->height; row++) {
        const uint8_t *src = w->rgba + (size_t)(w->height - 1 - row) * w->width * 4;
        uint8_t *dst = w->pixels + (size_t)row * w->width * 4;
        for (unsigned col = 0; col < w->width; col++, src += 4, dst += 4) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 0xff;
        }
    }
    X.PutImage(w->display, w->window, w->gc, w->image, 0, 0, 0, 0, w->width, w->height);
    X.Flush(w->display);
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    struct window_surface *w = find_window(surface);
    if (w) present(w);
    return mdh_eglSwapBuffers(dpy, surface);
}

EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n) {
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n) {
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    pthread_mutex_lock(&lock);
    for (struct window_surface **link = &windows; *link; link = &(*link)->next) {
        if ((*link)->surface != surface) continue;
        struct window_surface *w = *link;
        *link = w->next;
        // The XImage keeps pointing at `pixels`: both stay allocated, as the image cannot be freed without Xlib's
        // destroy hook freeing the pixels too.
        free(w->rgba);
        free(w);
        break;
    }
    pthread_mutex_unlock(&lock);
    return mdh_eglDestroySurface(dpy, surface);
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name);

static const struct { const char *name; void *fn; } custom[] = {
    {"eglGetDisplay", (void *)eglGetDisplay}, {"eglGetPlatformDisplay", (void *)eglGetPlatformDisplay},
    {"eglGetPlatformDisplayEXT", (void *)eglGetPlatformDisplayEXT}, {"eglTerminate", (void *)eglTerminate},
    {"eglChooseConfig", (void *)eglChooseConfig}, {"eglGetConfigAttrib", (void *)eglGetConfigAttrib},
    {"eglCreateWindowSurface", (void *)eglCreateWindowSurface},
    {"eglCreatePlatformWindowSurface", (void *)eglCreatePlatformWindowSurface},
    {"eglCreatePlatformWindowSurfaceEXT", (void *)eglCreatePlatformWindowSurfaceEXT},
    {"eglSwapBuffers", (void *)eglSwapBuffers}, {"eglSwapBuffersWithDamageKHR", (void *)eglSwapBuffersWithDamageKHR},
    {"eglSwapBuffersWithDamageEXT", (void *)eglSwapBuffersWithDamageEXT},
    {"eglDestroySurface", (void *)eglDestroySurface}, {"eglGetProcAddress", (void *)eglGetProcAddress},
};

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(custom) / sizeof(custom[0]); i++)
        if (!strcmp(custom[i].name, name)) return (__eglMustCastToProperFunctionPointerType)custom[i].fn;
    for (int i = 0; i < MD_GL_COUNT; i++)
        if (!strcmp(md_gl_functions[i].name, name))
            return mdh_has(MD_GL_FIRST + i) ? (__eglMustCastToProperFunctionPointerType)mdh_entries[i] : NULL;
    return NULL;
}
