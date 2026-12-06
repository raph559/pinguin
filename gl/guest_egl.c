// Guest libEGL.so.1: forwards EGL to the host's EGL (ANGLE on Metal on iOS) through hostcalls.
// The host has no X11 windows, so a window surface is a host pbuffer of the window's size. eglSwapBuffers reads
// the pbuffer back, puts it into the X window with XPutImage, and recreates the pbuffer if the window resized.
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

#define H(name) hostcall_##name
EGLDisplay hostcall_get_display(void);
EGLBoolean hostcall_has(EGLint index);
EGLBoolean hostcall_eglChooseConfig(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
EGLBoolean hostcall_eglGetConfigAttrib(EGLDisplay, EGLConfig, EGLint, EGLint *);
EGLSurface hostcall_eglCreatePbufferSurface(EGLDisplay, EGLConfig, const EGLint *);
EGLBoolean hostcall_eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
EGLContext hostcall_eglGetCurrentContext(void);
EGLSurface hostcall_eglGetCurrentSurface(EGLint);
EGLBoolean hostcall_eglQuerySurface(EGLDisplay, EGLSurface, EGLint, EGLint *);
EGLBoolean hostcall_eglSurfaceAttrib(EGLDisplay, EGLSurface, EGLint, EGLint);
EGLBoolean hostcall_eglCopyBuffers(EGLDisplay, EGLSurface, EGLNativePixmapType);
EGLBoolean hostcall_eglBindTexImage(EGLDisplay, EGLSurface, EGLint);
EGLBoolean hostcall_eglReleaseTexImage(EGLDisplay, EGLSurface, EGLint);
EGLBoolean hostcall_eglSwapBuffers(EGLDisplay, EGLSurface);
EGLBoolean hostcall_eglDestroySurface(EGLDisplay, EGLSurface);
EGLBoolean hostcall_eglTerminate(EGLDisplay);
void hostcall_glReadPixels(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
void hostcall_glGetIntegerv(GLenum, GLint *);
void hostcall_glBindFramebuffer(GLenum, GLuint);
void hostcall_glPixelStorei(GLenum, GLint);
extern void *const hostcall_entries[];

// The few Xlib calls the present path needs, resolved at run time so non-X programs do not need libX11.
typedef unsigned long XID;
static struct {
    void *(*CreateGC)(void *, XID, unsigned long, void *);
    int (*FreeGC)(void *, void *);
    void *(*CreateImage)(void *, void *, unsigned, int, int, char *, unsigned, unsigned, int, int);
    int (*DestroyImage)(void *);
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
    X.FreeGC = dlsym(lib, "XFreeGC");
    X.CreateImage = dlsym(lib, "XCreateImage");
    X.DestroyImage = dlsym(lib, "XDestroyImage");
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
    pthread_mutex_t mu;
    EGLDisplay dpy;
    EGLConfig config;
    EGLSurface host_surface;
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
    EGLDisplay display = hostcall_get_display();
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
    return hostcall_eglChooseConfig(dpy, copy, configs, size, count);
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value) {
    if ((attribute == EGL_NATIVE_VISUAL_ID || attribute == EGL_NATIVE_VISUAL_TYPE) && native_display && have_x()) {
        int screen = X.DefaultScreen(native_display);
        *value = attribute == EGL_NATIVE_VISUAL_ID ? (EGLint)X.VisualIDFromVisual(X.DefaultVisual(native_display, screen))
                                                   : 4;  // TrueColor
        return EGL_TRUE;
    }
    if (attribute == EGL_NATIVE_RENDERABLE) { *value = EGL_TRUE; return EGL_TRUE; }
    EGLBoolean ok = hostcall_eglGetConfigAttrib(dpy, config, attribute, value);
    if (ok && attribute == EGL_SURFACE_TYPE && (*value & EGL_PBUFFER_BIT)) *value |= EGL_WINDOW_BIT;
    return ok;
}

static void free_image(void *image, uint8_t *pixels) {
    if (image) {
        if (X.DestroyImage) X.DestroyImage(image);
    } else {
        free(pixels);
    }
}

static int alloc_backing(EGLDisplay dpy, EGLConfig config, void *xdisplay, unsigned width, unsigned height,
                         EGLSurface *out_host, void **out_image, uint8_t **out_rgba, uint8_t **out_pixels) {
    if (!width || !height || width > 16384 || height > 16384) return 0;
    size_t bytes = (size_t)width * height * 4;
    uint8_t *rgba = malloc(bytes);
    uint8_t *pixels = malloc(bytes);
    void *image = NULL;
    if (rgba && pixels) {
        int screen = X.DefaultScreen(xdisplay);
        image = X.CreateImage(xdisplay, X.DefaultVisual(xdisplay, screen),
                              (unsigned)X.DefaultDepth(xdisplay, screen), 2 /* ZPixmap */, 0,
                              (char *)pixels, width, height, 32, (int)width * 4);
    }
    EGLint attribs[] = {EGL_WIDTH, (EGLint)width, EGL_HEIGHT, (EGLint)height, EGL_NONE};
    EGLSurface host = image ? hostcall_eglCreatePbufferSurface(dpy, config, attribs) : EGL_NO_SURFACE;
    if (host == EGL_NO_SURFACE) {
        free(rgba);
        free_image(image, pixels);
        return 0;
    }
    *out_host = host;
    *out_image = image;
    *out_rgba = rgba;
    *out_pixels = pixels;
    return 1;
}

static EGLSurface create_window_surface(EGLDisplay dpy, EGLConfig config, XID window) {
    if (!native_display || !have_x()) return EGL_NO_SURFACE;
    XID root;
    int x, y;
    unsigned width, height, border, depth;
    if (!X.GetGeometry(native_display, window, &root, &x, &y, &width, &height, &border, &depth)) return EGL_NO_SURFACE;
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    struct window_surface *w = calloc(1, sizeof(*w));
    if (!w) return EGL_NO_SURFACE;
    if (!alloc_backing(dpy, config, native_display, width, height, &w->host_surface, &w->image, &w->rgba, &w->pixels)) {
        free(w);
        return EGL_NO_SURFACE;
    }
    pthread_mutex_init(&w->mu, NULL);
    w->dpy = dpy;
    w->config = config;
    w->display = native_display;
    w->window = window;
    w->width = width;
    w->height = height;
    w->gc = X.CreateGC(native_display, window, 0, NULL);
    pthread_mutex_lock(&lock);
    w->next = windows;
    windows = w;
    pthread_mutex_unlock(&lock);
    return (EGLSurface)w;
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
    if (surface == EGL_NO_SURFACE) return NULL;
    pthread_mutex_lock(&lock);
    struct window_surface *w = windows;
    while (w && (EGLSurface)w != surface) w = w->next;
    pthread_mutex_unlock(&lock);
    return w;
}

static EGLSurface host_surface_of(EGLSurface surface) {
    if (surface == EGL_NO_SURFACE) return EGL_NO_SURFACE;
    pthread_mutex_lock(&lock);
    for (struct window_surface *w = windows; w; w = w->next) {
        if ((EGLSurface)w == surface) {
            EGLSurface host = w->host_surface;
            pthread_mutex_unlock(&lock);
            return host;
        }
    }
    pthread_mutex_unlock(&lock);
    return surface;
}

static void sync_window_size(struct window_surface *w) {
    XID root;
    int x, y;
    unsigned width, height, border, depth;
    if (!X.GetGeometry(w->display, w->window, &root, &x, &y, &width, &height, &border, &depth)) return;
    if (!width || !height) return;
    pthread_mutex_lock(&w->mu);
    if (width == w->width && height == w->height) {
        pthread_mutex_unlock(&w->mu);
        return;
    }
    EGLSurface new_host = EGL_NO_SURFACE;
    void *new_image = NULL;
    uint8_t *new_rgba = NULL, *new_pixels = NULL;
    if (!alloc_backing(w->dpy, w->config, w->display, width, height, &new_host, &new_image, &new_rgba, &new_pixels)) {
        pthread_mutex_unlock(&w->mu);
        return;
    }
    EGLSurface old_host = w->host_surface;
    EGLSurface cur_draw = hostcall_eglGetCurrentSurface(EGL_DRAW);
    EGLSurface cur_read = hostcall_eglGetCurrentSurface(EGL_READ);
    if (cur_draw == old_host || cur_read == old_host) {
        EGLContext cur_ctx = hostcall_eglGetCurrentContext();
        EGLSurface new_draw = cur_draw == old_host ? new_host : cur_draw;
        EGLSurface new_read = cur_read == old_host ? new_host : cur_read;
        if (!hostcall_eglMakeCurrent(w->dpy, new_draw, new_read, cur_ctx)) {
            hostcall_eglDestroySurface(w->dpy, new_host);
            free(new_rgba);
            free_image(new_image, new_pixels);
            pthread_mutex_unlock(&w->mu);
            return;
        }
    }
    void *old_image = w->image;
    uint8_t *old_rgba = w->rgba, *old_pixels = w->pixels;
    pthread_mutex_lock(&lock);
    w->host_surface = new_host;
    pthread_mutex_unlock(&lock);
    w->image = new_image;
    w->rgba = new_rgba;
    w->pixels = new_pixels;
    w->width = width;
    w->height = height;
    pthread_mutex_unlock(&w->mu);
    hostcall_eglDestroySurface(w->dpy, old_host);
    free(old_rgba);
    free_image(old_image, old_pixels);
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    struct window_surface *wd = find_window(draw);
    struct window_surface *wr = find_window(read);
    if (wd) sync_window_size(wd);
    if (wr && wr != wd) sync_window_size(wr);
    return hostcall_eglMakeCurrent(dpy, host_surface_of(draw), host_surface_of(read), ctx);
}

EGLSurface eglGetCurrentSurface(EGLint readdraw) {
    EGLSurface host = hostcall_eglGetCurrentSurface(readdraw);
    if (host == EGL_NO_SURFACE) return EGL_NO_SURFACE;
    pthread_mutex_lock(&lock);
    for (struct window_surface *w = windows; w; w = w->next) {
        if (w->host_surface == host) {
            pthread_mutex_unlock(&lock);
            return (EGLSurface)w;
        }
    }
    pthread_mutex_unlock(&lock);
    return host;
}

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value) {
    struct window_surface *w = find_window(surface);
    if (!w) return hostcall_eglQuerySurface(dpy, surface, attribute, value);
    if (attribute == EGL_WIDTH || attribute == EGL_HEIGHT) sync_window_size(w);
    return hostcall_eglQuerySurface(dpy, host_surface_of(surface), attribute, value);
}

EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value) {
    return hostcall_eglSurfaceAttrib(dpy, host_surface_of(surface), attribute, value);
}

EGLBoolean eglCopyBuffers(EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target) {
    return hostcall_eglCopyBuffers(dpy, host_surface_of(surface), target);
}

EGLBoolean eglBindTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    return hostcall_eglBindTexImage(dpy, host_surface_of(surface), buffer);
}

EGLBoolean eglReleaseTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    return hostcall_eglReleaseTexImage(dpy, host_surface_of(surface), buffer);
}

static void present(struct window_surface *w) {
    pthread_mutex_lock(&w->mu);
    GLint framebuffer = 0, alignment = 4;
    hostcall_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    hostcall_glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    if (framebuffer) hostcall_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    hostcall_glPixelStorei(GL_PACK_ALIGNMENT, 4);
    hostcall_glReadPixels(0, 0, (GLsizei)w->width, (GLsizei)w->height, GL_RGBA, GL_UNSIGNED_BYTE, w->rgba);
    hostcall_glPixelStorei(GL_PACK_ALIGNMENT, alignment);
    if (framebuffer) hostcall_glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)framebuffer);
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
    pthread_mutex_unlock(&w->mu);
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    struct window_surface *w = find_window(surface);
    if (!w) return hostcall_eglSwapBuffers(dpy, surface);
    present(w);
    EGLBoolean ok = hostcall_eglSwapBuffers(dpy, host_surface_of(surface));
    sync_window_size(w);
    return ok;
}

EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n) {
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n) {
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    EGLSurface host = surface;
    struct window_surface *removed = NULL;
    pthread_mutex_lock(&lock);
    for (struct window_surface **link = &windows; *link; link = &(*link)->next) {
        if ((EGLSurface)*link != surface) continue;
        removed = *link;
        *link = removed->next;
        host = removed->host_surface;
        break;
    }
    pthread_mutex_unlock(&lock);
    EGLBoolean ok = hostcall_eglDestroySurface(dpy, host);
    if (removed) {
        free_image(removed->image, removed->pixels);
        if (removed->gc && X.FreeGC) X.FreeGC(removed->display, removed->gc);
        free(removed->rgba);
        pthread_mutex_destroy(&removed->mu);
        free(removed);
    }
    return ok;
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name);

static const struct { const char *name; void *fn; } custom[] = {
    {"eglGetDisplay", (void *)eglGetDisplay}, {"eglGetPlatformDisplay", (void *)eglGetPlatformDisplay},
    {"eglGetPlatformDisplayEXT", (void *)eglGetPlatformDisplayEXT}, {"eglTerminate", (void *)eglTerminate},
    {"eglChooseConfig", (void *)eglChooseConfig}, {"eglGetConfigAttrib", (void *)eglGetConfigAttrib},
    {"eglCreateWindowSurface", (void *)eglCreateWindowSurface},
    {"eglCreatePlatformWindowSurface", (void *)eglCreatePlatformWindowSurface},
    {"eglCreatePlatformWindowSurfaceEXT", (void *)eglCreatePlatformWindowSurfaceEXT},
    {"eglMakeCurrent", (void *)eglMakeCurrent}, {"eglGetCurrentSurface", (void *)eglGetCurrentSurface},
    {"eglQuerySurface", (void *)eglQuerySurface}, {"eglSurfaceAttrib", (void *)eglSurfaceAttrib},
    {"eglCopyBuffers", (void *)eglCopyBuffers}, {"eglBindTexImage", (void *)eglBindTexImage},
    {"eglReleaseTexImage", (void *)eglReleaseTexImage},
    {"eglSwapBuffers", (void *)eglSwapBuffers}, {"eglSwapBuffersWithDamageKHR", (void *)eglSwapBuffersWithDamageKHR},
    {"eglSwapBuffersWithDamageEXT", (void *)eglSwapBuffersWithDamageEXT},
    {"eglDestroySurface", (void *)eglDestroySurface}, {"eglGetProcAddress", (void *)eglGetProcAddress},
};

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof(custom) / sizeof(custom[0]); i++)
        if (!strcmp(custom[i].name, name)) return (__eglMustCastToProperFunctionPointerType)custom[i].fn;
    for (int i = 0; i < PINGUIN_GL_COUNT; i++)
        if (!strcmp(pinguin_gl_functions[i].name, name))
            return hostcall_has(PINGUIN_GL_FIRST + i) ? (__eglMustCastToProperFunctionPointerType)hostcall_entries[i] : NULL;
    return NULL;
}
