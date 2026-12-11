// Says whether OpenGL's depth test works, by reading back what was drawn: a near red square, then a far green one over
// the same pixels, in a window and in an offscreen framebuffer. With the argument "ask-too-much" it instead asks for
// an OpenGL that does not exist, without an X error handler of its own, to see that it is told no and lives
// (vk/guest_vulkan.c). With "rest" it draws three frames in a window as large as the screen, which the app shows from the
// GPU, then stops and reads the X window: the last frame must be there too (vk/guest_wsi.c, keep_in_window). With
// "queries" it draws frames as games with occlusion queries do: a square, a square counted by a query, whether that
// query's result is there yet asked in the middle of the frame, then a last square; what zink does with the passes
// shows in the host's Vulkan report (pinguin_vk_call_report). Built without OpenGL or X headers, which the build does not have; the libraries are opened at
// run time.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef unsigned long XID;
typedef struct {
    void *visual;
    XID visualid;
    int screen, depth, class_;
    unsigned long red_mask, green_mask, blue_mask;
    int colormap_size, bits_per_rgb;
} XVisualInfo;
typedef struct {
    XID background_pixmap;
    unsigned long background_pixel;
    XID border_pixmap;
    unsigned long border_pixel;
    int bit_gravity, win_gravity, backing_store;
    unsigned long backing_planes, backing_pixel;
    int save_under;
    long event_mask, do_not_propagate_mask;
    int override_redirect;
    XID colormap, cursor;
} XSetWindowAttributes;

#define GL_QUADS 0x0007
#define GL_LESS 0x0201
#define GL_DEPTH_BITS 0x0D56
#define GL_DEPTH_TEST 0x0B71
#define GL_UNSIGNED_BYTE 0x1401
#define GL_RGBA 0x1908
#define GL_RGBA8 0x8058
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_AND_DEPTH_BITS 0x4100

#define SIZE 64

static void *need(void *library, const char *name) {
    void *found = dlsym(library, name);
    if (!found) {
        printf("gldepth: no %s\n", name);
        exit(2);
    }
    return found;
}

#define LOAD(library, result, name, ...) result (*name)(__VA_ARGS__) = (result (*)(__VA_ARGS__))need(library, #name)

static void *gl;

static void square(float z, float red, float green) {
    LOAD(gl, void, glBegin, unsigned);
    LOAD(gl, void, glEnd, void);
    LOAD(gl, void, glColor3f, float, float, float);
    LOAD(gl, void, glVertex3f, float, float, float);
    glColor3f(red, green, 0);
    glBegin(GL_QUADS);
    glVertex3f(-1, -1, z);
    glVertex3f(1, -1, z);
    glVertex3f(1, 1, z);
    glVertex3f(-1, 1, z);
    glEnd();
}

// Draws into whatever framebuffer is bound and returns whether the near square was kept.
static int check(const char *where) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClearDepth, double);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDepthFunc, unsigned);
    LOAD(gl, void, glGetIntegerv, unsigned, int *);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    int bits = -1;
    glGetIntegerv(GL_DEPTH_BITS, &bits);
    glViewport(0, 0, SIZE, SIZE);
    glClearColor(0, 0, 1, 1);
    glClearDepth(1);
    glClear(GL_COLOR_AND_DEPTH_BITS);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    square(-0.5f, 1, 0);
    square(0.5f, 0, 1);
    unsigned char pixel[4] = {0};
    glReadPixels(SIZE / 2, SIZE / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    int kept = pixel[0] > 200 && pixel[1] < 50;
    printf("gldepth: %s: %d depth bits, %s (read %u %u %u, error 0x%x)\n", where, bits,
           kept ? "depth test works" : "depth test does NOT work", pixel[0], pixel[1], pixel[2], glGetError());
    fflush(stdout);
    return kept;
}

static int ask_too_much(void *display, int screen) {
    LOAD(gl, void **, glXChooseFBConfig, void *, int, const int *, int *);
    LOAD(gl, void *, glXGetProcAddressARB, const char *);
    void *(*create)(void *, void *, void *, int, const int *) = (void *(*)(void *, void *, void *, int, const int *))
        glXGetProcAddressARB("glXCreateContextAttribsARB");
    int count = 0;
    void **configs = glXChooseFBConfig(display, screen, NULL, &count);
    if (!create || !configs || !count) return puts("gldepth: cannot ask"), 2;
    const int newer[] = {0x2091 /* major version */, 9, 0x2092 /* minor */, 9, 0};
    void *context = create(display, configs[0], NULL, 1, newer);
    printf("gldepth: OpenGL 9.9 %s, still running\n", context ? "was granted" : "was refused");
    return context ? 1 : 0;
}

static int rest(void *x11, void *display, XID window, unsigned width, unsigned height, int first) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glFinish, void);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(x11, void *, XGetImage, void *, XID, int, int, unsigned, unsigned, unsigned long, int);
    LOAD(x11, unsigned long, XGetPixel, void *, int, int);
    for (int frame = 0; frame < 3; frame++) {
        glViewport(0, 0, (int)width, (int)height);
        glClearColor(!first, first, 1, 1);
        glClear(GL_COLOR_AND_DEPTH_BITS);
        glXSwapBuffers(display, window);
    }
    glFinish();
    sleep(2);
    void *image = XGetImage(display, window, (int)width / 2, (int)height / 2, 1, 1, ~0ul, 2 /* ZPixmap */);
    if (!image) return puts("gldepth: no image of the window"), 2;
    unsigned long pixel = XGetPixel(image, 0, 0) & 0xffffff;
    printf("gldepth: after its %s frame the X window shows %06lx\n", first ? "first idle" : "last", pixel);
    return pixel != (first ? 0x00ffff : 0xff00ff);
}

#define GL_SAMPLES_PASSED 0x8914
#define GL_QUERY_RESULT 0x8866
#define GL_QUERY_RESULT_AVAILABLE 0x8867

static int queries(void *display, XID window, unsigned width, unsigned height) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClearDepth, double);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDepthFunc, unsigned);
    LOAD(gl, void, glGenQueries, int, unsigned *);
    LOAD(gl, void, glBeginQuery, unsigned, unsigned);
    LOAD(gl, void, glEndQuery, unsigned);
    LOAD(gl, void, glGetQueryObjectuiv, unsigned, unsigned, unsigned *);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    unsigned ids[120], available = 0, read_back = 0;
    glGenQueries(120, ids);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    for (int frame = 0; frame < 120; frame++) {
        glViewport(0, 0, (int)width, (int)height);
        glClearColor(0, 0, 1, 1);
        glClearDepth(1);
        glClear(GL_COLOR_AND_DEPTH_BITS);
        square(0.5f, 0, 1);
        glBeginQuery(GL_SAMPLES_PASSED, ids[frame]);
        square(-0.5f, 1, 0);
        glEndQuery(GL_SAMPLES_PASSED);
        unsigned ready = 0;
        glGetQueryObjectuiv(ids[frame], GL_QUERY_RESULT_AVAILABLE, &ready);
        available += ready != 0;
        if (frame >= 2) {
            unsigned samples = 0;
            glGetQueryObjectuiv(ids[frame - 2], GL_QUERY_RESULT, &samples);
            if (samples > 0) read_back++;
        }
        square(-0.6f, 1, 1);
        glXSwapBuffers(display, window);
        usleep(16000);
    }
    sleep(3);  // a report of the host's comes in between
    printf("gldepth: 120 frames with a query each, %u results there at once, %u read back\n", available, read_back);
    return read_back == 118 ? 0 : 1;
}

int main(int argc, char **argv) {
    void *x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_GLOBAL);
    gl = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!x11 || !gl) return printf("gldepth: %s\n", dlerror()), 2;
    LOAD(x11, void *, XOpenDisplay, const char *);
    LOAD(x11, int, XDefaultScreen, void *);
    LOAD(x11, XID, XRootWindow, void *, int);
    LOAD(x11, XID, XCreateColormap, void *, XID, void *, int);
    LOAD(x11, XID, XCreateWindow, void *, XID, int, int, unsigned, unsigned, unsigned, int, unsigned, void *,
         unsigned long, XSetWindowAttributes *);
    LOAD(x11, int, XMapWindow, void *, XID);
    LOAD(x11, int, XSync, void *, int);
    LOAD(x11, int, XDisplayWidth, void *, int);
    LOAD(x11, int, XDisplayHeight, void *, int);
    LOAD(gl, XVisualInfo *, glXChooseVisual, void *, int, int *);
    LOAD(gl, void *, glXCreateContext, void *, XVisualInfo *, void *, int);
    LOAD(gl, int, glXMakeCurrent, void *, XID, void *);

    void *display = XOpenDisplay(NULL);
    if (!display) return puts("gldepth: no display"), 2;
    int screen = XDefaultScreen(display);
    int wanted[] = {4 /* GLX_RGBA */, 5 /* GLX_DOUBLEBUFFER */, 12 /* GLX_DEPTH_SIZE */, 1, 0};
    XVisualInfo *visual = glXChooseVisual(display, screen, wanted);
    if (!visual) return puts("gldepth: no visual with a depth buffer"), 2;
    XID root = XRootWindow(display, screen);
    XSetWindowAttributes attributes = {.colormap = XCreateColormap(display, root, visual->visual, 0)};
    int resting = argc > 1 && (!strcmp(argv[1], "rest") || !strcmp(argv[1], "queries"));
    unsigned width = resting ? (unsigned)XDisplayWidth(display, screen) : SIZE;
    unsigned height = resting ? (unsigned)XDisplayHeight(display, screen) : SIZE;
    XID window = XCreateWindow(display, root, 0, 0, width, height, 0, visual->depth, 1, visual->visual,
                               (1L << 3) | (1L << 13), &attributes);
    XMapWindow(display, window);
    XSync(display, 0);
    void *context = glXCreateContext(display, visual, NULL, 1);
    if (!context || !glXMakeCurrent(display, window, context)) return puts("gldepth: no context"), 2;
    if (argc > 1 && !strcmp(argv[1], "ask-too-much")) return ask_too_much(display, screen);
    if (argc > 1 && !strcmp(argv[1], "queries")) return queries(display, window, width, height);
    if (resting && argc > 2 && !strcmp(argv[2], "twice") && rest(x11, display, window, width, height, 1)) return 1;
    if (resting) return rest(x11, display, window, width, height, 0);
    int works = check("window");

    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glGenRenderbuffers, int, unsigned *);
    LOAD(gl, void, glBindRenderbuffer, unsigned, unsigned);
    LOAD(gl, void, glRenderbufferStorage, unsigned, unsigned, int, int);
    LOAD(gl, void, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned);
    LOAD(gl, unsigned, glCheckFramebufferStatus, unsigned);
    unsigned framebuffer, buffers[2];
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenRenderbuffers(2, buffers);
    const unsigned formats[] = {GL_RGBA8, GL_DEPTH_COMPONENT24};
    const unsigned places[] = {GL_COLOR_ATTACHMENT0, GL_DEPTH_ATTACHMENT};
    for (int i = 0; i < 2; i++) {
        glBindRenderbuffer(GL_RENDERBUFFER, buffers[i]);
        glRenderbufferStorage(GL_RENDERBUFFER, formats[i], SIZE, SIZE);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, places[i], GL_RENDERBUFFER, buffers[i]);
    }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return puts("gldepth: offscreen framebuffer incomplete"), 2;
    works &= check("offscreen");
    return !works;
}
