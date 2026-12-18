// Says whether OpenGL's depth test works, by reading back what was drawn: a near red square, then a far green one over
// the same pixels, in a window and in an offscreen framebuffer. With the argument "ask-too-much" it instead asks for
// an OpenGL that does not exist, without an X error handler of its own, to see that it is told no and lives
// (vk/guest_vulkan.c). With "rest" it draws three frames in a window as large as the screen, which the app shows from the
// GPU, then stops and reads the X window: the last frame must be there too (vk/guest_wsi.c, keep_in_window). With
// "queries" it draws frames as games with occlusion queries do: a square, a square counted by a query, whether that
// query's result is there yet asked in the middle of the frame, then a last square; what zink does with the passes
// shows in the host's Vulkan report (pinguin_vk_call_report). With "splits" it samples the depth of the framebuffer it
// draws into, as soft particles do, in the pass that wrote it ("splits N screen": in a window as large as the screen,
// whose frames the app shows from the GPU, as a frame dump needs; "splits N apart", "alternate" or "cleared", before
// "screen" or not: the sampling squares each a draw of its own, after one square that writes depth, after one each, or
// after a clear only). With "dynamic" it draws from a vertex buffer kept as
// Direct3D 9 games keep one: new storage when its ring is full, unsynchronized maps, writes in place now and then; each
// cell drawn is read back. With "lights" it lights terrain through stencil marks from the depth it samples, as a deferred
// renderer does ("lights cleared": each mark cleared by a masked stencil clear; "lights shadowed": a shadow map drawn
// before each light; "lights sampledshadow": that shadow map sampled by the light; "lights fragdepth": the lights'
// shader outputs depth; "lights twodepths": a second scene at half size lit between the first one's lights; "lights
// invalidated": depth and stencil invalidated after the lights), and reads the lit pixels back. With
// "exposure" it counts pixels with queries
// as Source's HDR exposure does (reused queries, polled without waiting, counts that change every frame) and checks
// every count.
// With "turn" it forks a child that waits for a byte and
// draws three frames before it sends it, as a launcher renders before it answers its helper: the context and a first
// frame come before the fork, so zink's own threads predate it. "turn thread" draws them from a thread started then.
// With "keeps" it draws in a window as large as the screen at the screen's first size, frame after frame; when the
// screen grows (xrandr), it makes its window as large as the screen again, as a window manager does with a full-screen
// window, and goes on drawing at the first size, as a game that keeps its resolution does. "keeps follow" draws at the
// window's size instead; "keeps offscreen" draws at the first size into a framebuffer of its own and blits that to the
// whole window, as Tomb Raider does, and "keeps offscreen WxH" at WxH from the start, as a game whose settings ask for
// it; "keeps offscreen depth" gives that framebuffer a depth buffer and draws only the picture's top half, at z 0, so
// the depth a frame shows with (tests/test_native_vk.py) says which way up it is; "keeps offscreen depth turned" draws
// that picture turned over and blits it turned back, its first row at the top, as a D3D game drawn through GL keeps its
// own framebuffers so that D3D's shaders sample them right (wined3d, Valve's ToGL); "keeps offscreen depth stencil" gives
// it a D32F_S8 depth and stencil, as Tomb Raider's, marks the top half in the stencil, ends the pass (glFlush: the
// stencil must be stored and loaded again), then draws red where the stencil is set, as a deferred renderer lights the
// parts its stencil chose, and at frame 100 says how much of each half it reads back red. Smaller screens are followed
// the same way. It makes /tmp/gldepth-drawing after 30 frames and stops 150 frames after the window changed.
// With "dxt" it uploads DXT1 (with and without alpha), DXT3, DXT5 and sRGB DXT5 textures with their mip levels (the
// sRGB one drawn into an sRGB framebuffer, so that what is read is the encoded value again), draws each level
// texel for texel and compares what it reads with its own decoding of the blocks: within 3 of 255 for every block a
// GPU without BC keeps exactly as ASTC 4x4, and within 6 in colour and 64 in alpha for the DXT5 blocks whose colour
// and alpha both vary. "dxt memory" then uploads 16 DXT5 textures of 1024x1024 more and waits 11 s, for the host's
// report of live device memory and Mesa's of what it did with the DXT textures. "dxt pbo" uploads each level from a
// pixel buffer instead (DXT1 and DXT3 by glCompressedTexImage2D, DXT5 by glCompressedTexSubImage2D into levels made
// empty first), then waits 11 s and uploads an 8x8 DXT1 texture of zeros from memory, for Mesa's totals of the
// compressed uploads.
// Built without OpenGL or X headers, which the build does not have; the libraries are opened at run time.
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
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
#define GL_STENCIL_BUFFER_BIT 0x0400
#define GL_STENCIL_TEST 0x0B90
#define GL_DEPTH32F_STENCIL8 0x8CAD
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A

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

static unsigned use_program(const char **source) {
    LOAD(gl, unsigned, glCreateProgram, void);
    LOAD(gl, unsigned, glCreateShader, unsigned);
    LOAD(gl, void, glShaderSource, unsigned, int, const char *const *, const int *);
    LOAD(gl, void, glCompileShader, unsigned);
    LOAD(gl, void, glAttachShader, unsigned, unsigned);
    LOAD(gl, void, glLinkProgram, unsigned);
    LOAD(gl, void, glUseProgram, unsigned);
    LOAD(gl, void, glGenVertexArrays, int, unsigned *);
    LOAD(gl, void, glBindVertexArray, unsigned);
    unsigned program = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        unsigned shader = glCreateShader(i ? 0x8B30 : 0x8B31);
        glShaderSource(shader, 1, &source[i], NULL);
        glCompileShader(shader);
        glAttachShader(program, shader);
    }
    glLinkProgram(program);
    glUseProgram(program);
    unsigned vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    return program;
}

// Each tile records the atlas as sampled at that draw. Read only once, after overwriting
// the same glyph many times, so a misplaced transfer can also corrupt earlier draws.
static int atlas(void) {
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexParameteri, unsigned, unsigned, int);
    LOAD(gl, void, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glTexSubImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glDrawArrays, unsigned, int, int);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    const char *source[] = {
        "#version 430\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2-1,0,1);}",
        "#version 430\nuniform sampler2D atlas; out vec4 result;"
        "void main(){vec2 p=mod(gl_FragCoord.xy,8)+vec2(11.5,13); vec4 t=texture(atlas,p/512);"
        "result=vec4(t.r,t.a,0,1);}"
    };
    use_program(source);
    enum { texture = 0x0DE1, red = 0x1903, r8 = 0x8229, linear = 0x2601 };
    unsigned name;
    glGenTextures(1, &name);
    glBindTexture(texture, name);
    glTexParameteri(texture, 0x2801 /* MIN_FILTER */, linear);
    glTexParameteri(texture, 0x2800 /* MAG_FILTER */, linear);
    glTexParameteri(texture, 0x8E45 /* SWIZZLE_A */, red);
    glTexParameteri(texture, 0x813D /* MAX_LEVEL */, 0);
    static unsigned char initial[512][512];
    unsigned char glyph[6][8], expected[64][64], pixels[64][64][4];
    initial[16][17] = 173;  // next glyph, just past the right edge of the update
    glTexImage2D(texture, 0, r8, 512, 512, 0, red, GL_UNSIGNED_BYTE, initial);
    for (int tile = 0; tile < 64; tile++) {
        int x = tile % 8 * 8, y = tile / 8 * 8;
        if (tile) {
            memset(glyph, 255, sizeof(glyph));  // three padding bytes per row at default alignment
            for (int j = 0; j < 6; j++)
                for (int i = 0; i < 5; i++)
                    glyph[j][i] = initial[14 + j][12 + i] = (tile + i + j) % 3 ? 0 : 64 + tile * 3;
            glTexSubImage2D(texture, 0, 12, 14, 5, 6, red, GL_UNSIGNED_BYTE, glyph);
        }
        glViewport(x, y, 8, 8);
        glDrawArrays(4 /* GL_TRIANGLES */, 0, 3);
        // Halfway between texel centers, including the boundary of the neighboring glyph.
        for (int j = 0; j < 8; j++)
            for (int i = 0; i < 8; i++)
                expected[y + j][x + i] = (initial[13 + j][11 + i] + initial[13 + j][12 + i]) / 2;
    }
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    unsigned error = glGetError();
    if (error) return printf("gldepth: atlas error 0x%x\n", error), 1;
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
            if (abs(pixels[y][x][0] - expected[y][x]) > 1 || abs(pixels[y][x][1] - expected[y][x]) > 1)
                return printf("gldepth: atlas at %d,%d expected %u, red %u alpha %u\n", x, y, expected[y][x],
                              pixels[y][x][0], pixels[y][x][1]), 1;
    if (getenv("PINGUIN_VK_STATS")) sleep(3);  // let the host report the recorded transfers
    return puts("gldepth: atlas red and alpha correct in 64 draws"), 0;
}

// A core VAO keeps the byte offset of an enabled attribute after its VBO is deleted.
// The driver used to try to upload 252 bytes of client memory from address 0x24.
static int core_context(void *display, XVisualInfo *visual, XID window, int glyphs) {
    LOAD(gl, void **, glXGetFBConfigs, void *, int, int *);
    LOAD(gl, int, glXGetFBConfigAttrib, void *, void *, int, int *);
    LOAD(gl, void *, glXGetProcAddressARB, const char *);
    LOAD(gl, int, glXMakeCurrent, void *, XID, void *);
    void *(*create)(void *, void *, void *, int, const int *) = (void *(*)(void *, void *, void *, int, const int *))
        glXGetProcAddressARB("glXCreateContextAttribsARB");
    int count = 0;
    void **configs = glXGetFBConfigs(display, visual->screen, &count);
    void *context = NULL;
    const int core[] = {0x2091, 4, 0x2092, 3, 0x9126 /* GLX_CONTEXT_PROFILE_MASK_ARB */, 1, 0};
    for (int i = 0; create && configs && i < count; i++) {
        int id = 0;
        if (!glXGetFBConfigAttrib(display, configs[i], 0x800B /* GLX_VISUAL_ID */, &id) &&
            (XID)id == visual->visualid) {
            context = create(display, configs[i], NULL, 1, core);
            break;
        }
    }
    if (!context || !glXMakeCurrent(display, window, context)) return puts("gldepth: no core context"), 2;

    if (glyphs) return atlas();

    LOAD(gl, void, glGenBuffers, int, unsigned *);
    LOAD(gl, void, glBindBuffer, unsigned, unsigned);
    LOAD(gl, void, glBufferData, unsigned, long, const void *, unsigned);
    LOAD(gl, void, glVertexAttribPointer, unsigned, int, unsigned, unsigned char, int, const void *);
    LOAD(gl, void, glEnableVertexAttribArray, unsigned);
    LOAD(gl, void, glDeleteBuffers, int, const unsigned *);
    LOAD(gl, void, glBindVertexBuffer, unsigned, unsigned, long, int);
    LOAD(gl, void, glVertexAttrib3f, unsigned, float, float, float);
    LOAD(gl, void, glDrawArrays, unsigned, int, int);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    const char *source[] = {
        "#version 430\nlayout(location=0) in vec2 position; layout(location=1) in vec3 color; out vec3 c;"
        "void main(){ gl_Position=vec4(position,0,1); c=color; }",
        "#version 430\nin vec3 c; out vec4 result; void main(){result=vec4(c,1);}"
    };
    use_program(source);
    unsigned buffers[3];
    glGenBuffers(3, buffers);
    // Positions must still come from their own VBO while the color binding changes.
    const float positions[] = {-1, -1, 3, -1, -1, 3, -1, -1, 3, -1, -1, 3};
    glBindBuffer(0x8892 /* GL_ARRAY_BUFFER */, buffers[2]);
    glBufferData(0x8892, sizeof(positions), positions, 0x88E4 /* GL_STATIC_DRAW */);
    glVertexAttribPointer(0, 2, 0x1406 /* GL_FLOAT */, 0, 0, NULL);
    glEnableVertexAttribArray(0);
    float vertices[6][12] = {0};
    for (int i = 0; i < 6; i++) vertices[i][9] = 1;
    for (int i = 0; i < 2; i++) {
        glBindBuffer(0x8892, buffers[i]);
        glBufferData(0x8892, sizeof(vertices), vertices, 0x88E4);
    }
    glVertexAttribPointer(1, 3, 0x1406, 0, 48, (void *)36);
    glEnableVertexAttribArray(1);
    for (int i = 0; i < 5; i++) {
        if (i == 1) glDeleteBuffers(1, &buffers[1]);
        if (i == 2 || i == 4) glBindVertexBuffer(1, buffers[0], 36, 48);
        if (i == 3) glBindVertexBuffer(1, 0, 36, 48);
        glVertexAttrib3f(1, 0, 1, 0);
        glClear(GL_COLOR_AND_DEPTH_BITS);
        glDrawArrays(4 /* GL_TRIANGLES */, 0, 6);
        unsigned char pixel[4] = {0};
        glReadPixels(SIZE / 2, SIZE / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        unsigned error = glGetError();
        if (error || pixel[0] != (i % 2 ? 0 : 255) || pixel[1] != (i % 2 ? 255 : 0))
            return printf("gldepth: unbound draw %d read %u %u, error 0x%x\n", i, pixel[0], pixel[1], error), 1;
    }
    return puts("gldepth: unbound and rebound, five draws correct"), 0;
}

// Keep all images alive. No draw, readback or swap may drain the upload queue during the burst.
static int uploads(int compressed) {
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glCompressedTexImage2D, unsigned, int, unsigned, int, int, int, int, const void *);
    LOAD(gl, void, glGetTexImage, unsigned, int, unsigned, unsigned, void *);
    LOAD(gl, void, glGetCompressedTexImage, unsigned, int, void *);
    LOAD(gl, unsigned, glGetError, void);
    enum { texture = 0x0DE1, dxt5 = 0x83F3, count = 64, bytes = 4 << 20 };
    unsigned names[count];
    unsigned char *data = malloc(bytes);
    if (!data) return 2;
    glGenTextures(count, names);
    for (int i = 0; i < count; i++) {
        memset(data, i + 1, bytes);
        glBindTexture(texture, names[i]);
        if (compressed)
            glCompressedTexImage2D(texture, 0, dxt5, 2048, 2048, 0, bytes, data);
        else
            glTexImage2D(texture, 0, GL_RGBA8, 1024, 1024, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    }
    if (glGetError()) return puts("gldepth: upload readback aborted after upload error"), 1;
    puts("gldepth: uploads queued");
    fflush(stdout);
    for (int i = 0; i < count; i++) {
        glBindTexture(texture, names[i]);
        data[0] = data[bytes - 1] = 0;
        if (compressed)
            glGetCompressedTexImage(texture, 0, data);
        else
            glGetTexImage(texture, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        if (glGetError() || data[0] != i + 1 || data[bytes - 1] != i + 1)
            return printf("gldepth: upload readback failed at %d\n", i), 1;
    }
    free(data);
    return puts("gldepth: upload readback passed"), 0;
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

// Draws frames as deferred renderers draw soft particles and decals: into a framebuffer whose depth is a texture,
// first a square that writes depth, then, with depth writes off and the depth still attached, one that samples that
// depth in its fragment shader. zink must make the depth written in the pass visible to the shader that reads it, with
// a barrier on the pass's command buffer: it ends the pass for it and starts it again (vk/host_vk.c,
// pinguin_vk_split_report). It reads what the last square drew. `order` says how the squares follow each other:
// "merged", `samplers` sampling squares with nothing between them, which Mesa merges into one draw after the first;
// "apart", the same with a uniform set between them, so each is a draw of its own; "alternate", `samplers` times a
// square that writes depth, nearer each time, then one that samples it; "cleared", a depth clear, to 1 and 0.75 in
// turn, and `samplers` sampling squares apart, with no square that writes depth; "stencil", into a depth and stencil
// texture, a square that writes depth, then `samplers` times a square that writes stencil alone (depth writes off),
// then one that samples the depth.
static int splits(void *display, XID window, int samplers, const char *order) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClearDepth, double);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDepthFunc, unsigned);
    LOAD(gl, void, glDepthMask, unsigned char);
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexParameteri, unsigned, unsigned, int);
    LOAD(gl, void, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glFramebufferTexture2D, unsigned, unsigned, unsigned, unsigned, int);
    LOAD(gl, unsigned, glCheckFramebufferStatus, unsigned);
    LOAD(gl, void, glUseProgram, unsigned);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(gl, int, glGetUniformLocation, unsigned, const char *);
    LOAD(gl, void, glUniform1f, int, float);
    LOAD(gl, void, glDisable, unsigned);
    LOAD(gl, void, glStencilFunc, unsigned, int, unsigned);
    LOAD(gl, void, glStencilOp, unsigned, unsigned, unsigned);
    LOAD(gl, void, glStencilMask, unsigned);
    LOAD(gl, void, glClearStencil, int);
    const char *reads_depth[] = {
        "#version 120\nvarying vec2 uv;\nvoid main() { uv = gl_Vertex.xy * 0.5 + 0.5; gl_Position = gl_Vertex; }",
        "#version 120\nuniform sampler2D d;\nuniform float b;\nvarying vec2 uv;\n"
        "void main() { gl_FragColor = vec4(texture2D(d, uv).r, 1.0, b, 1.0); }"};
    unsigned program = use_program(reads_depth);
    int blue = glGetUniformLocation(program, "b");
    int apart = strcmp(order, "merged") != 0, alternate = !strcmp(order, "alternate");
    int cleared = !strcmp(order, "cleared"), stencil = !strcmp(order, "stencil");
    alternate |= stencil;
    enum { texture_2d = 0x0DE1, nearest = 0x2600, depth_component = 0x1902, unsigned_int = 0x1405 };
    enum { depth24_stencil8 = 0x88F0, depth_stencil = 0x84F9, unsigned_int_24_8 = 0x84FA, depth_stencil_attachment = 0x821A };
    enum { stencil_test = 0x0B90, always = 0x0207, keep = 0x1E00, replace = 0x1E01, stencil_bit = 0x0400 };
    unsigned textures[2], framebuffer;
    glGenTextures(2, textures);
    for (int i = 0; i < 2; i++) {
        glBindTexture(texture_2d, textures[i]);
        glTexParameteri(texture_2d, 0x2801 /* MIN_FILTER */, nearest);
        glTexParameteri(texture_2d, 0x2800 /* MAG_FILTER */, nearest);
        if (i && stencil)
            glTexImage2D(texture_2d, 0, depth24_stencil8, 256, 256, 0, depth_stencil, unsigned_int_24_8, NULL);
        else if (i)
            glTexImage2D(texture_2d, 0, GL_DEPTH_COMPONENT24, 256, 256, 0, depth_component, unsigned_int, NULL);
        else
            glTexImage2D(texture_2d, 0, GL_RGBA8, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glBindTexture(texture_2d, 0);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_2d, textures[0], 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, stencil ? depth_stencil_attachment : GL_DEPTH_ATTACHMENT, texture_2d,
                           textures[1], 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return puts("gldepth: splits: framebuffer incomplete"), 2;
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    unsigned char pixel[4] = {0};
    float last = 0.5f;  // the depth the last sampling square reads
    for (int frame = 0; frame < 120; frame++) {
        glViewport(0, 0, 256, 256);
        glClearColor(0, 0, 1, 1);
        glClearDepth(cleared && !(frame & 1) ? 0.75 : 1);
        glClearStencil(0);
        glClear(GL_COLOR_AND_DEPTH_BITS | (stencil ? stencil_bit : 0));
        last = cleared ? (frame & 1 ? 1.0f : 0.75f) : 0.5f;
        for (int k = 0; k < samplers; k++) {
            if (!cleared && (alternate || !k)) {
                glDepthMask(stencil && k ? 0 : 1);
                glUseProgram(0);
                glBindTexture(texture_2d, 0);
                float z = alternate && !stencil ? -0.1f * k : 0;  // nearer each time: depth 0.5, 0.45, 0.4...
                if (stencil && k) {
                    // Stencil alone: the depth stays as the first square wrote it.
                    glEnable(stencil_test);
                    glStencilFunc(always, k, 0xff);
                    glStencilOp(keep, keep, replace);
                    glStencilMask(0xff);
                    square(-0.2f, 1, 0);
                    glDisable(stencil_test);
                } else {
                    square(z, 1, 0);
                    last = z * 0.5f + 0.5f;
                }
                glDepthMask(0);
                glBindTexture(texture_2d, textures[1]);
                glUseProgram(program);
            } else if (!k) {
                glDepthMask(0);
                glBindTexture(texture_2d, textures[1]);
                glUseProgram(program);
            }
            if (apart) glUniform1f(blue, 0.001f * k);  // a draw of its own; blue stays under 5/255
            square(-0.5f, 0, 0);  // in front (depth 0.25): draws the depth it reads in red
        }
        glUseProgram(0);
        glBindTexture(texture_2d, 0);
        glDepthMask(1);
        if (frame == 119) glReadPixels(128, 128, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        glXSwapBuffers(display, window);
        usleep(16000);
    }
    unsigned error = glGetError();
    sleep(3);  // a report of the host's comes in between
    int want = (int)(last * 255 + 0.5f);
    printf("gldepth: splits: 120 frames, the depth read back as %u %u %u, error 0x%x; %s, the depth last written %d\n",
           pixel[0], pixel[1], pixel[2], error, order, want);
    return pixel[0] >= want - 8 && pixel[0] <= want + 8 && pixel[1] > 250 && pixel[2] < 5 && !error ? 0 : 1;
}

static void rect(float x0, float y0, float x1, float y1, float z) {
    LOAD(gl, void, glBegin, unsigned);
    LOAD(gl, void, glEnd, void);
    LOAD(gl, void, glVertex3f, float, float, float);
    glBegin(GL_QUADS);
    glVertex3f(x0, y0, z);
    glVertex3f(x1, y0, z);
    glVertex3f(x1, y1, z);
    glVertex3f(x0, y1, z);
    glEnd();
}

// Depths stored for what comes next, as a renderer keeps them: "stores" draws a shadow map (a depth-only framebuffer),
// a scene whose depth the next pass samples (colour and depth textures), and a scene whose colour alone is sampled (its
// depth a renderbuffer no one reads); each cleared at the start of each frame, the scenes to their colour, then a
// square that writes depth alone. (Drawn in colour, as GL_QUADS of the current colour, the scenes came out black on
// lavapipe with PINGUIN_VK_DRIVER=kosmickrisp, which leaves zink its quads geometry shader; KosmicKrisp's zink converts
// quads on the CPU, tools/mesa/patches/0006.) A last pass samples the shadow map's depth, the scene's depth and the
// other scene's colour into thirds of a framebuffer, read back at the last frame. The host's store report
// (tests/test_native_vk.py) counts the two depths sampled as read, and the third, overwritten by the next frame's clear
// unread, as predicted away once its pass has done so 16 times running.
static int stores(void *display, XID window) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClearDepth, double);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDisable, unsigned);
    LOAD(gl, void, glDepthFunc, unsigned);
    LOAD(gl, void, glDepthMask, unsigned char);
    LOAD(gl, void, glColorMask, unsigned char, unsigned char, unsigned char, unsigned char);
    LOAD(gl, void, glDrawBuffer, unsigned);
    LOAD(gl, void, glReadBuffer, unsigned);
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexParameteri, unsigned, unsigned, int);
    LOAD(gl, void, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glFramebufferTexture2D, unsigned, unsigned, unsigned, unsigned, int);
    LOAD(gl, void, glGenRenderbuffers, int, unsigned *);
    LOAD(gl, void, glBindRenderbuffer, unsigned, unsigned);
    LOAD(gl, void, glRenderbufferStorage, unsigned, unsigned, int, int);
    LOAD(gl, void, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned);
    LOAD(gl, unsigned, glCheckFramebufferStatus, unsigned);
    LOAD(gl, void, glUseProgram, unsigned);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    const char *sample_source[] = {
        "#version 120\nvarying vec2 uv;\nvoid main() { uv = gl_Vertex.xy * 0.5 + 0.5; gl_Position = gl_Vertex; }",
        "#version 120\nuniform sampler2D d;\nvarying vec2 uv;\n"
        "void main() { gl_FragColor = vec4(texture2D(d, uv).rgb, 1.0); }"};
    unsigned program = use_program(sample_source);
    enum { texture_2d = 0x0DE1, nearest = 0x2600, side = 256, depth_bit = 0x0100 };
    // textures: the shadow map's depth, the scene's colour and depth, the other scene's colour; framebuffers: the
    // shadow map, the scene, the other scene and the output.
    unsigned textures[5], framebuffers[4], other_depth;
    glGenTextures(5, textures);
    for (int i = 0; i < 5; i++) {
        int depth = i == 0 || i == 2;
        glBindTexture(texture_2d, textures[i]);
        glTexParameteri(texture_2d, 0x2801 /* MIN_FILTER */, nearest);
        glTexParameteri(texture_2d, 0x2800 /* MAG_FILTER */, nearest);
        if (depth)
            glTexImage2D(texture_2d, 0, GL_DEPTH_COMPONENT24, side, side, 0, 0x1902 /* DEPTH_COMPONENT */,
                         0x1405 /* UNSIGNED_INT */, NULL);
        else
            glTexImage2D(texture_2d, 0, GL_RGBA8, side, side, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glBindTexture(texture_2d, 0);
    glGenFramebuffers(4, framebuffers);
    glGenRenderbuffers(1, &other_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, other_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, side, side);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[0]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, texture_2d, textures[0], 0);
    glDrawBuffer(0);
    glReadBuffer(0);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[1]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_2d, textures[1], 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, texture_2d, textures[2], 0);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[2]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_2d, textures[3], 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, other_depth);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[3]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_2d, textures[4], 0);
    for (int i = 0; i < 4; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[i]);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return printf("gldepth: stores: framebuffer %d incomplete\n", i), 2;
    }
    // What each third reads: the shadow map's depth 0.6, the scene's 0.3, the other scene's blue.
    static const struct { int framebuffer; float z, r, g, b; } scenes[3] = {
        {0, 0.2f, 0, 0, 0}, {1, -0.4f, 0, 1, 0}, {2, 0, 0, 0, 1}};
    static const int sampled[3] = {0, 2, 3};
    unsigned char thirds[3][4] = {{0}}, drawn[2][4] = {{0}};  // drawn: the two scenes' colour, read from them
    for (int frame = 0; frame < 300; frame++) {
        glUseProgram(0);
        glBindTexture(texture_2d, 0);
        glDisable(texture_2d);
        glViewport(0, 0, side, side);
        glClearColor(0, 0, 0, 0);
        glClearDepth(1);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glDepthMask(1);
        for (int k = 0; k < 3; k++) {
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[scenes[k].framebuffer]);
            glColorMask(1, 1, 1, 1);
            glClearColor(scenes[k].r, scenes[k].g, scenes[k].b, 1);
            glClear(k ? GL_COLOR_AND_DEPTH_BITS : depth_bit);
            glColorMask(0, 0, 0, 0);
            rect(-1, -1, 1, 1, scenes[k].z);
        }
        glColorMask(1, 1, 1, 1);
        glClearColor(0, 0, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[3]);
        glDisable(GL_DEPTH_TEST);
        glClear(0x4000 /* COLOR_BUFFER_BIT */);
        glUseProgram(program);
        for (int k = 0; k < 3; k++) {
            glBindTexture(texture_2d, textures[sampled[k]]);
            rect(-1 + k * 2.0f / 3, -1, -1 + (k + 1) * 2.0f / 3, 1, 0);
        }
        glUseProgram(0);
        glBindTexture(texture_2d, 0);
        if (frame == 299) {
            for (int k = 0; k < 3; k++)
                glReadPixels(side * (2 * k + 1) / 6, side / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, thirds[k]);
            for (int k = 0; k < 2; k++) {
                glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[1 + k]);
                glReadPixels(side / 2, side / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, drawn[k]);
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glXSwapBuffers(display, window);
        usleep(16000);
    }
    unsigned error = glGetError();
    sleep(3);  // a report of the host's comes in between
    // Depth 0.6 and 0.3 as read (153 and 77 of 255, within 2), the blue scene's colour, sampled and in it.
    int ok = !error && abs(thirds[0][0] - 153) <= 2 && abs(thirds[1][0] - 77) <= 2 && thirds[2][2] == 255 &&
             thirds[2][0] == 0 && drawn[1][2] == 255 && drawn[0][1] == 255;
    printf("gldepth: stores: 300 frames, shadow map read %u, scene depth %u, other scene sampled %u,%u,%u,%u, the "
           "scenes drawn %u,%u,%u,%u and %u,%u,%u,%u, error 0x%x%s\n", thirds[0][0], thirds[1][0], thirds[2][0],
           thirds[2][1], thirds[2][2], thirds[2][3], drawn[0][0], drawn[0][1], drawn[0][2], drawn[0][3], drawn[1][0],
           drawn[1][1], drawn[1][2], drawn[1][3], error, ok ? "" : " (wrong)");
    return ok ? 0 : 1;
}

// Lights as a deferred renderer draws them, Tomb Raider's way: the scene's depth and stencil first (terrain marked 1,
// an object in front of part of it marked 2), then for each light a draw that marks in the stencil where the light's
// volume lies in front of the scene (stencil alone), and a draw that lights what it marked of the terrain from the
// depth it samples, additively, and clears its mark. Each light adds a quarter of the terrain's depth (0.5) in red where
// it covers terrain; the object and the empty top half stay dark. A light that tested a stale stencil, or read a stale
// depth, leaves terrain unlit or lights the wrong pixels. `variant` "cleared": each light's mark is cleared by a masked
// stencil clear after its light instead of by the light's own stencil writes; "shadowed": before each light, a square
// is drawn into another framebuffer's depth, as a shadowed light's shadow map is; "sampledshadow": as "shadowed", and
// the light samples that shadow map too, bound after its stencil mark (into blue, which the probes leave out), as
// Tomb Raider's shadowed lights do; "fragdepth": the lights' shader
// outputs depth (gl_FragDepth) with the depth test off, which writes none; "twodepths": a second scene in a framebuffer
// of its own at half size, its depth and stencil apart, lit after each light of the first, as Tomb Raider keeps a
// full and a half size depth: each light samples one depth after the other's was made readable; "invalidated": after
// the lights the program invalidates the depth and stencil (glInvalidateFramebuffer), which it needs no more, as
// renderers do for tiled GPUs.
static int lights(void *display, XID window, const char *variant) {
    int cleared = !strcmp(variant, "cleared"), sampled = !strcmp(variant, "sampledshadow");
    int shadowed = sampled || !strcmp(variant, "shadowed");
    int fragdepth = !strcmp(variant, "fragdepth"), scenes = !strcmp(variant, "twodepths") ? 2 : 1;
    int invalidated = !strcmp(variant, "invalidated");
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClearDepth, double);
    LOAD(gl, void, glClearStencil, int);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDisable, unsigned);
    LOAD(gl, void, glDepthFunc, unsigned);
    LOAD(gl, void, glDepthMask, unsigned char);
    LOAD(gl, void, glColorMask, unsigned char, unsigned char, unsigned char, unsigned char);
    LOAD(gl, void, glBlendFunc, unsigned, unsigned);
    LOAD(gl, void, glStencilFunc, unsigned, int, unsigned);
    LOAD(gl, void, glStencilOp, unsigned, unsigned, unsigned);
    LOAD(gl, void, glStencilMask, unsigned);
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexParameteri, unsigned, unsigned, int);
    LOAD(gl, void, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glFramebufferTexture2D, unsigned, unsigned, unsigned, unsigned, int);
    LOAD(gl, unsigned, glCheckFramebufferStatus, unsigned);
    LOAD(gl, void, glUseProgram, unsigned);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(gl, int, glGetUniformLocation, unsigned, const char *);
    LOAD(gl, void, glUniform1i, int, int);
    LOAD(gl, void, glActiveTexture, unsigned);
    LOAD(gl, void, glInvalidateFramebuffer, unsigned, int, const unsigned *);
    const char *light_source[] = {
        "#version 120\nvarying vec2 uv;\nvoid main() { uv = gl_Vertex.xy * 0.5 + 0.5; gl_Position = gl_Vertex; }",
        fragdepth ? "#version 120\nuniform sampler2D d;\nvarying vec2 uv;\n"
                    "void main() { float z = texture2D(d, uv).r; gl_FragColor = vec4(z * 0.25, 0.0, 0.0, 1.0); "
                    "gl_FragDepth = z; }"
        : sampled ? "#version 120\nuniform sampler2D d;\nuniform sampler2D s;\nvarying vec2 uv;\n"
                    "void main() { gl_FragColor = vec4(texture2D(d, uv).r * 0.25, 0.0, texture2D(s, uv).r * 0.25, "
                    "1.0); }"
                  : "#version 120\nuniform sampler2D d;\nvarying vec2 uv;\n"
                    "void main() { gl_FragColor = vec4(texture2D(d, uv).r * 0.25, 0.0, 0.0, 1.0); }"};
    unsigned program = use_program(light_source);
    if (sampled) glUniform1i(glGetUniformLocation(program, "s"), 1);  // the shadow map on unit 1
    enum { texture_2d = 0x0DE1, nearest = 0x2600, blend = 0x0BE2, one = 1, zero = 0 };
    enum { depth24_stencil8 = 0x88F0, depth_stencil = 0x84F9, unsigned_int_24_8 = 0x84FA, depth_stencil_attachment = 0x821A };
    enum { stencil_test = 0x0B90, always = 0x0207, equal = 0x0202, keep = 0x1E00, replace = 0x1E01, stencil_bit = 0x0400 };
    // Each scene's colour and depth-and-stencil textures and framebuffer; the second at half size.
    unsigned textures[2][2], framebuffers[2];
    const int size[2] = {256, 128};
    glGenFramebuffers(scenes, framebuffers);
    for (int s = 0; s < scenes; s++) {
        glGenTextures(2, textures[s]);
        for (int i = 0; i < 2; i++) {
            glBindTexture(texture_2d, textures[s][i]);
            glTexParameteri(texture_2d, 0x2801 /* MIN_FILTER */, nearest);
            glTexParameteri(texture_2d, 0x2800 /* MAG_FILTER */, nearest);
            if (i)
                glTexImage2D(texture_2d, 0, depth24_stencil8, size[s], size[s], 0, depth_stencil, unsigned_int_24_8,
                             NULL);
            else
                glTexImage2D(texture_2d, 0, GL_RGBA8, size[s], size[s], 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        }
        glBindTexture(texture_2d, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[s]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_2d, textures[s][0], 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, depth_stencil_attachment, texture_2d, textures[s][1], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return puts("gldepth: lights: framebuffer incomplete"), 2;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[0]);
    unsigned shadow_textures[2], shadow = 0;  // "shadowed": a framebuffer of its own, colour and depth
    if (shadowed) {
        glGenTextures(2, shadow_textures);
        for (int i = 0; i < 2; i++) {
            glBindTexture(texture_2d, shadow_textures[i]);
            glTexParameteri(texture_2d, 0x2801 /* MIN_FILTER */, nearest);
            glTexParameteri(texture_2d, 0x2800 /* MAG_FILTER */, nearest);
            if (i)
                glTexImage2D(texture_2d, 0, GL_DEPTH_COMPONENT24, 128, 128, 0, 0x1902 /* DEPTH_COMPONENT */,
                             0x1405 /* UNSIGNED_INT */, NULL);
            else
                glTexImage2D(texture_2d, 0, GL_RGBA8, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        }
        glBindTexture(texture_2d, 0);
        glGenFramebuffers(1, &shadow);
        glBindFramebuffer(GL_FRAMEBUFFER, shadow);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture_2d, shadow_textures[0], 0);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, texture_2d, shadow_textures[1], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return puts("gldepth: lights: shadow framebuffer incomplete"), 2;
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[0]);
    }
    // The lights' rectangles (x0, y0, x1, y1), and the pixels read back with how many lights reach terrain there.
    static const float light[3][4] = {{-1, -1, 0, 0}, {-0.5f, -1, 0.5f, 0}, {0, -1, 1, 1}};
    static const struct { float x, y; int lit; } probe[] = {
        {-0.75f, -0.25f, 1}, {-0.25f, -0.25f, 2}, {0.25f, -0.25f, 2}, {0.75f, -0.25f, 1},
        {-0.75f, -0.75f, 0} /* the object */, {0.75f, 0.5f, 0} /* no terrain */};
    enum { PROBES = sizeof(probe) / sizeof(probe[0]) };
    unsigned char red[2][PROBES] = {{0}};
    for (int frame = 0; frame < 120; frame++) {
        glClearColor(0, 0, 0, 0);
        glClearDepth(1);
        glClearStencil(0);
        for (int s = scenes - 1; s >= 0; s--) {  // the first scene last, so that its lights start in its framebuffer
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[s]);
            glViewport(0, 0, size[s], size[s]);
            glColorMask(1, 1, 1, 1);  // the scene set up before left them off; glClear follows them
            glDepthMask(1);
            glStencilMask(0xff);
            glClear(GL_COLOR_AND_DEPTH_BITS | stencil_bit);
            glUseProgram(0);
            glBindTexture(texture_2d, 0);
            glDisable(blend);
            glColorMask(0, 0, 0, 0);
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LESS);
            glDepthMask(1);
            glEnable(stencil_test);
            glStencilOp(keep, keep, replace);
            glStencilFunc(always, 1, 0xff);
            rect(-1, -1, 1, 0, 0);  // the terrain: depth 0.5, stencil 1
            glStencilFunc(always, 2, 0xff);
            rect(-1, -1, -0.5f, -0.5f, -0.5f);  // an object in front of it: depth 0.25, stencil 2
            glDepthMask(0);
        }
        for (int k = 0; k < 3; k++)
            for (int s = 0; s < scenes; s++) {
                glUseProgram(0);
                if (sampled) {  // the shadow map is bound again for the light, after its mark
                    glActiveTexture(0x84C1 /* TEXTURE1 */);
                    glBindTexture(texture_2d, 0);
                    glActiveTexture(0x84C0 /* TEXTURE0 */);
                }
                glBindTexture(texture_2d, 0);
                if (shadowed) {
                    // The light's shadow map: depth written into another framebuffer's depth.
                    glBindFramebuffer(GL_FRAMEBUFFER, shadow);
                    glViewport(0, 0, 128, 128);
                    glDisable(stencil_test);
                    glColorMask(0, 0, 0, 0);
                    glEnable(GL_DEPTH_TEST);
                    glDepthMask(1);
                    glClear(0x0100 /* DEPTH_BUFFER_BIT */);
                    rect(-1, -1, 1, 1, 0.1f * (float)k);
                    glDepthMask(0);
                    glEnable(stencil_test);
                }
                glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[s]);
                glViewport(0, 0, size[s], size[s]);
                // Where the light's volume (depth 0.4) lies in front of the scene: bit 0x80.
                glColorMask(0, 0, 0, 0);
                glDisable(blend);
                glEnable(GL_DEPTH_TEST);
                glStencilMask(0x80);
                glStencilFunc(always, 0x80, 0x80);
                glStencilOp(keep, keep, replace);
                rect(light[k][0], light[k][1], light[k][2], light[k][3], -0.2f);
                // The terrain it marked, lit from the depth sampled there; the mark cleared as it goes.
                glDisable(GL_DEPTH_TEST);
                glColorMask(1, 1, 1, 1);
                glEnable(blend);
                glBlendFunc(one, one);
                glStencilFunc(equal, 0x81, 0x83);
                if (cleared) glStencilOp(keep, keep, keep);
                else glStencilOp(zero, zero, zero);
                glBindTexture(texture_2d, textures[s][1]);
                if (sampled) {
                    glActiveTexture(0x84C1 /* TEXTURE1 */);
                    glBindTexture(texture_2d, shadow_textures[1]);
                    glActiveTexture(0x84C0 /* TEXTURE0 */);
                }
                glUseProgram(program);
                rect(light[k][0], light[k][1], light[k][2], light[k][3], 0);
                if (cleared) glClear(stencil_bit);  // the write mask (0x80) keeps the terrain's and the object's marks
            }
        if (invalidated)
            for (int s = 0; s < scenes; s++) {
                const unsigned depth_and_stencil = depth_stencil_attachment;
                glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[s]);
                glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &depth_and_stencil);
            }
        glUseProgram(0);
        glBindTexture(texture_2d, 0);
        glDisable(stencil_test);
        glDisable(blend);
        glColorMask(1, 1, 1, 1);
        glStencilMask(0xff);
        glDepthMask(1);
        glEnable(GL_DEPTH_TEST);
        if (frame == 119)
            for (int s = 0; s < scenes; s++) {
                glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[s]);
                for (int i = 0; i < PROBES; i++) {
                    unsigned char pixel[4] = {0};
                    glReadPixels((int)((probe[i].x + 1) * size[s] / 2), (int)((probe[i].y + 1) * size[s] / 2), 1, 1,
                                 GL_RGBA, GL_UNSIGNED_BYTE, pixel);
                    red[s][i] = pixel[0];
                }
            }
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[0]);
        glXSwapBuffers(display, window);
        usleep(16000);
    }
    unsigned error = glGetError();
    sleep(3);  // a report of the host's comes in between
    int ok = !error;
    char said[160] = "", wanted[160] = "";
    for (int s = 0; s < scenes; s++)  // the second scene's after the first's
        for (int i = 0; i < PROBES; i++) {
            int want = probe[i].lit * 32;  // a quarter of 0.5 each, 31.9 of 255
            ok &= red[s][i] >= want - 4 && red[s][i] <= want + 4;
            snprintf(said + strlen(said), sizeof(said) - strlen(said), "%s%u", s || i ? " " : "", red[s][i]);
            snprintf(wanted + strlen(wanted), sizeof(wanted) - strlen(wanted), "%s%d", s || i ? " " : "", want);
        }
    printf("gldepth: lights%s%s: 120 frames, red read %s, wanted %s, error 0x%x\n", *variant ? " " : "", variant, said,
           wanted, error);
    return ok ? 0 : 1;
}

// A vertex buffer as Direct3D 9 games keep one (Source through ToGL): given new storage when its ring is full
// (glBufferData with no data, a DISCARD lock), filled by unsynchronized maps (NOOVERWRITE locks), and now and then
// written again in place with glBufferSubData, with the same bytes. Each cell drawn from it is read back.
static int dynamic(void) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexImage2D, unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glFramebufferTexture2D, unsigned, unsigned, unsigned, unsigned, int);
    LOAD(gl, unsigned, glCheckFramebufferStatus, unsigned);
    LOAD(gl, void, glGenBuffers, int, unsigned *);
    LOAD(gl, void, glBindBuffer, unsigned, unsigned);
    LOAD(gl, void, glBufferData, unsigned, long, const void *, unsigned);
    LOAD(gl, void, glBufferSubData, unsigned, long, long, const void *);
    LOAD(gl, void *, glMapBufferRange, unsigned, long, long, unsigned);
    LOAD(gl, unsigned char, glUnmapBuffer, unsigned);
    LOAD(gl, void, glEnableClientState, unsigned);
    LOAD(gl, void, glVertexPointer, int, unsigned, int, const void *);
    LOAD(gl, void, glColorPointer, int, unsigned, int, const void *);
    LOAD(gl, void, glDrawArrays, unsigned, int, int);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, unsigned, glGetError, void);
    enum { SIDE = 16, CELLS = SIDE * SIDE, RING = 64, FRAMES = 30, BYTES = 64 << 10, ARRAY = 0x8892 };
    struct vertex { float x, y; unsigned char rgba[4]; };
    unsigned texture, framebuffer, buffer;
    glGenTextures(1, &texture);
    glBindTexture(0x0DE1, texture);
    glTexImage2D(0x0DE1, 0, GL_RGBA8, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0x0DE1, texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return puts("gldepth: dynamic: framebuffer incomplete"), 2;
    glGenBuffers(1, &buffer);
    glBindBuffer(ARRAY, buffer);
    glBufferData(ARRAY, BYTES, NULL, 0x88E0 /* GL_STREAM_DRAW */);
    glEnableClientState(0x8074 /* GL_VERTEX_ARRAY */);
    glEnableClientState(0x8076 /* GL_COLOR_ARRAY */);
    glVertexPointer(2, 0x1406 /* GL_FLOAT */, sizeof(struct vertex), (void *)0);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(struct vertex), (void *)8);
    static unsigned char pixels[256 * 256 * 4];
    unsigned wrong = 0, first_frame = 0, first_cell = 0, read = 0, wanted = 0;
    for (unsigned frame = 0; frame < FRAMES; frame++) {
        glViewport(0, 0, 256, 256);
        glClearColor(0, 0, 0, 1);
        glClear(0x4000 /* GL_COLOR_BUFFER_BIT */);
        for (unsigned cell = 0; cell < CELLS; cell++) {
            unsigned slot = cell % RING;
            if (!slot) glBufferData(ARRAY, BYTES, NULL, 0x88E0);  // the ring is full: new storage
            float x0 = -1 + 2.0f * (cell % SIDE) / SIDE, y0 = -1 + 2.0f * (cell / SIDE) / SIDE, x1 = x0 + 2.0f / SIDE,
                  y1 = y0 + 2.0f / SIDE;
            unsigned colour = ((frame * 2654435761u + cell * 40503u) & 0xf0f0f0u) | 0x080808u;
            struct vertex v[6] = {{x0, y0, {0}}, {x1, y0, {0}}, {x1, y1, {0}}, {x0, y0, {0}}, {x1, y1, {0}}, {x0, y1, {0}}};
            for (int k = 0; k < 6; k++)
                v[k].rgba[0] = colour >> 16, v[k].rgba[1] = colour >> 8, v[k].rgba[2] = colour, v[k].rgba[3] = 255;
            long offset = (long)slot * sizeof(v);
            void *map = glMapBufferRange(ARRAY, offset, sizeof(v), 0x2 /* WRITE */ | 0x20 /* UNSYNCHRONIZED */);
            if (!map) return printf("gldepth: dynamic: no map, error 0x%x\n", glGetError()), 2;
            memcpy(map, v, sizeof(v));
            glUnmapBuffer(ARRAY);
            glDrawArrays(0x0004 /* GL_TRIANGLES */, (int)slot * 6, 6);
            if (slot % 16 == 15) glBufferSubData(ARRAY, offset, sizeof(v), v);  // in place, the same bytes
        }
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        for (unsigned cell = 0; cell < CELLS; cell++) {
            unsigned colour = ((frame * 2654435761u + cell * 40503u) & 0xf0f0f0u) | 0x080808u;
            const unsigned char *p = pixels + (((cell / SIDE) * 16 + 8) * 256 + (cell % SIDE) * 16 + 8) * 4;
            unsigned got = (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2];
            if (got != colour && !wrong++) first_frame = frame, first_cell = cell, read = got, wanted = colour;
        }
    }
    printf("gldepth: dynamic: %u of %u cells wrong in %u frames", wrong, CELLS * FRAMES, FRAMES);
    if (wrong) printf(" (first: frame %u cell %u read %06x, written %06x)", first_frame, first_cell, read, wanted);
    printf(", error 0x%x\n", glGetError());
    fflush(stdout);
    return wrong != 0;
}

#define GL_ANY_SAMPLES_PASSED 0x8C2F
#define GL_SCISSOR_TEST 0x0C11

// Source's HDR exposure, the way it counts: each frame a query per brightness bucket counts the pixels drawn in that
// bucket; later frames ask, without waiting, whether each result is there, read it when it is, and only then count
// with that query again. The counts change every frame (some are 0, two buckets only ask whether anything was drawn),
// so a result that is stale, zero, or another query's shows as wrong. Garry's Mod's exposure jumped from frame to frame.
static int exposure(void *display, XID window, unsigned width, unsigned height) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDisable, unsigned);
    LOAD(gl, void, glScissor, int, int, int, int);
    LOAD(gl, void, glGenQueries, int, unsigned *);
    LOAD(gl, void, glBeginQuery, unsigned, unsigned);
    LOAD(gl, void, glEndQuery, unsigned);
    LOAD(gl, void, glGetQueryObjectuiv, unsigned, unsigned, unsigned *);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(gl, void, glFinish, void);
    enum { BUCKETS = 16, FRAMES = 120 };
    unsigned ids[BUCKETS], expected[BUCKETS], previous[BUCKETS], begun[BUCKETS];
    int pending[BUCKETS] = {0};
    unsigned results = 0, wrong = 0, zero = 0, stale = 0, told = 0;
    glGenQueries(BUCKETS, ids);
    glDisable(GL_DEPTH_TEST);
    for (int b = 0; b < BUCKETS; b++) previous[b] = ~0u;
    for (int frame = 0; frame <= FRAMES; frame++) {
        glViewport(0, 0, (int)width, (int)height);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_AND_DEPTH_BITS);
        glEnable(GL_SCISSOR_TEST);
        for (int b = 0; b < BUCKETS; b++) {
            if (pending[b]) {
                unsigned ready = 0, samples = ~0u;
                // At the end, every result still out is waited for.
                if (frame < FRAMES) glGetQueryObjectuiv(ids[b], GL_QUERY_RESULT_AVAILABLE, &ready);
                if (frame < FRAMES && !ready) continue;
                glGetQueryObjectuiv(ids[b], GL_QUERY_RESULT, &samples);
                results++;
                if (samples != expected[b]) {
                    wrong++;
                    zero += samples == 0;
                    stale += samples == previous[b];
                    if (told++ < 6)
                        printf("gldepth: exposure: bucket %d of frame %u counted %u, not %u\n", b, begun[b], samples,
                               expected[b]);
                }
                previous[b] = expected[b];
                pending[b] = 0;
            }
            if (frame == FRAMES) continue;
            int any = b >= BUCKETS - 2;
            unsigned w = 4 + 3 * (unsigned)b, h = (unsigned)(frame % 5) * (unsigned)(b % 3 + 1);  // 0 every 5th frame
            expected[b] = any ? w * h != 0 : w * h;
            begun[b] = (unsigned)frame;
            glScissor(16 * b, 8, (int)w, (int)h);
            glBeginQuery(any ? GL_ANY_SAMPLES_PASSED : GL_SAMPLES_PASSED, ids[b]);
            square(0, 1, 1);
            glEndQuery(any ? GL_ANY_SAMPLES_PASSED : GL_SAMPLES_PASSED);
            pending[b] = 1;
        }
        glDisable(GL_SCISSOR_TEST);
        if (frame < FRAMES) glXSwapBuffers(display, window);
        usleep(8000);
    }
    glFinish();
    printf("gldepth: exposure: %u results, %u wrong (%u of them 0, %u the count before)\n", results, wrong, zero, stale);
    return results >= FRAMES && !wrong ? 0 : 1;
}

struct turn {
    void *display, *context;
    XID window;
    int answer;
};

// Three frames, each read back, then the answer.
static void *turn_frames(void *argument) {
    struct turn *t = argument;
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(gl, int, glXMakeCurrent, void *, XID, void *);
    intptr_t works = glXMakeCurrent(t->display, t->window, t->context);
    for (int i = 0; i < 3 && works; i++) {
        works = check("in a reply turn");
        glXSwapBuffers(t->display, t->window);
    }
    glXMakeCurrent(t->display, 0, NULL);
    if (works && write(t->answer, "y", 1) != 1) works = 0;
    return (void *)works;
}

static int turn(void *display, XID window, void *context, int threaded) {
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(gl, int, glXMakeCurrent, void *, XID, void *);
    if (!check("before the fork")) return 1;
    glXSwapBuffers(display, window);
    int channel[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel)) return 2;
    pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        close(channel[0]);
        char byte;
        _exit(read(channel[1], &byte, 1) == 1 && byte == 'y' ? 0 : 3);
    }
    close(channel[1]);
    struct turn t = {display, context, window, channel[0]};
    void *works = NULL;
    glXMakeCurrent(display, 0, NULL);
    if (threaded) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, turn_frames, &t) || pthread_join(thread, &works)) return 2;
    } else {
        works = turn_frames(&t);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("gldepth: the child ended with status 0x%x\n", status);
        return 1;
    }
    if (!glXMakeCurrent(display, window, context) || !works) return 1;
    return !check("after the child");
}

// The top half of the picture at z 0: the near half of a depth "keeps offscreen depth" draws.
static void top_half(void) {
    LOAD(gl, void, glBegin, unsigned);
    LOAD(gl, void, glEnd, void);
    LOAD(gl, void, glColor3f, float, float, float);
    LOAD(gl, void, glVertex3f, float, float, float);
    glColor3f(0, 1, 0);
    glBegin(GL_QUADS);
    glVertex3f(-1, 0, 0);
    glVertex3f(1, 0, 0);
    glVertex3f(1, 1, 0);
    glVertex3f(-1, 1, 0);
    glEnd();
}

static int keeps(void *x11, void *display, XID root, XID window, unsigned width, unsigned height, int follow,
                 int offscreen, unsigned own_w, unsigned own_h, int with_depth, int turned, int stencil,
                 unsigned settle) {
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glMatrixMode, unsigned);
    LOAD(gl, void, glLoadIdentity, void);
    LOAD(gl, void, glScalef, float, float, float);
    LOAD(gl, void, glStencilFunc, unsigned, int, unsigned);
    LOAD(gl, void, glStencilOp, unsigned, unsigned, unsigned);
    LOAD(gl, void, glDisable, unsigned);
    LOAD(gl, void, glFlush, void);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, void, glBegin, unsigned);
    LOAD(gl, void, glEnd, void);
    LOAD(gl, void, glColor3f, float, float, float);
    LOAD(gl, void, glVertex3f, float, float, float);
    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glGenRenderbuffers, int, unsigned *);
    LOAD(gl, void, glBindRenderbuffer, unsigned, unsigned);
    LOAD(gl, void, glRenderbufferStorage, unsigned, unsigned, int, int);
    LOAD(gl, void, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned);
    LOAD(gl, unsigned, glCheckFramebufferStatus, unsigned);
    LOAD(gl, void, glBlitFramebuffer, int, int, int, int, int, int, int, int, unsigned, unsigned);
    LOAD(gl, void, glClearColor, float, float, float, float);
    LOAD(gl, void, glClear, unsigned);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDepthFunc, unsigned);
    LOAD(gl, void, glXSwapBuffers, void *, XID);
    LOAD(x11, int, XGetGeometry, void *, XID, XID *, int *, int *, unsigned *, unsigned *, unsigned *, unsigned *);
    LOAD(x11, int, XResizeWindow, void *, XID, unsigned, unsigned);
    LOAD(x11, int, XSync, void *, int);
    enum { read_framebuffer = 0x8CA8, draw_framebuffer = 0x8CA9, colour_bit = 0x4000, linear = 0x2601 };
    unsigned framebuffer = 0, colour = 0, depth_buffer = 0;
    if (offscreen) {
        glGenRenderbuffers(1, &colour);
        glBindRenderbuffer(GL_RENDERBUFFER, colour);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (int)own_w, (int)own_h);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colour);
        if (with_depth) {
            glGenRenderbuffers(1, &depth_buffer);
            glBindRenderbuffer(GL_RENDERBUFFER, depth_buffer);
            glRenderbufferStorage(GL_RENDERBUFFER, stencil ? GL_DEPTH32F_STENCIL8 : GL_DEPTH_COMPONENT24, (int)own_w,
                                  (int)own_h);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT,
                                      GL_RENDERBUFFER, depth_buffer);
        }
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            return puts("gldepth: keeps: framebuffer incomplete"), 2;
    }
    // With the depth test, so the square writes depth (0.5, at z 0) as a game's scene does: the depth frame generation
    // takes with each frame (tests/test_native_vk.py).
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    if (turned) {  // the picture turned over in its framebuffer: its top half in the framebuffer's first rows
        glMatrixMode(0x1701 /* GL_PROJECTION */);
        glLoadIdentity();
        glScalef(1, -1, 1);
    }
    unsigned w = width, h = height, grown_at = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (unsigned frame = 1; frame < 6000 && (!grown_at || frame < grown_at + 150); frame++) {
        if (settle) {  // "settles N": N s at its own size off screen, then at the window's in it, as a game's menu
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec >= (time_t)settle) {
                settle = 0, offscreen = 0, follow = 1;
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                printf("gldepth: now drawing at the window's %ux%u\n", w, h);
                fflush(stdout);
            }
        }
        XID r;
        int x, y;
        unsigned rw = 0, rh = 0, border, depth;
        if (!grown_at && XGetGeometry(display, root, &r, &x, &y, &rw, &rh, &border, &depth) && (rw != w || rh != h)) {
            XResizeWindow(display, window, rw, rh);
            XSync(display, 0);
            w = rw, h = rh, grown_at = frame;
            printf("gldepth: the screen is now %ux%u, the window too; drawing at %ux%u%s\n", rw, rh, follow ? rw : own_w,
                   follow ? rh : own_h, offscreen ? " off screen" : "");
            fflush(stdout);
        }
        if (offscreen) glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glViewport(0, 0, (int)(follow ? w : own_w), (int)(follow ? h : own_h));
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_AND_DEPTH_BITS | (stencil ? GL_STENCIL_BUFFER_BIT : 0));
        if (stencil) {  // the top half marked 1 in the stencil as it is drawn
            glEnable(GL_STENCIL_TEST);
            glStencilFunc(0x0207 /* GL_ALWAYS */, 1, 0xff);
            glStencilOp(0x1E00 /* GL_KEEP */, 0x1E00, 0x1E01 /* GL_REPLACE */);
        }
        if (with_depth) top_half();
        else square(0, 1, 0);
        if (stencil) {
            // A new pass, then red wherever the stencil says 1, over all the picture: the top half when the stencil
            // was stored and loaded again whole.
            glFlush();
            glStencilFunc(0x0202 /* GL_EQUAL */, 1, 0xff);
            glStencilOp(0x1E00, 0x1E00, 0x1E00);
            glDisable(GL_DEPTH_TEST);
            glColor3f(1, 0, 0);
            glBegin(GL_QUADS);
            glVertex3f(-1, -1, 0);
            glVertex3f(1, -1, 0);
            glVertex3f(1, 1, 0);
            glVertex3f(-1, 1, 0);
            glEnd();
            glEnable(GL_DEPTH_TEST);
            glDisable(GL_STENCIL_TEST);
            if (frame == 100) {
                // What the program reads back from its own framebuffer: red pixels in its top and bottom halves (GL's
                // rows from the bottom).
                unsigned char *pixels = malloc((size_t)own_w * own_h * 4);
                if (pixels) {
                    glReadPixels(0, 0, (int)own_w, (int)own_h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                    unsigned long top = 0, bottom = 0;
                    for (unsigned yy = 0; yy < own_h; yy++)
                        for (unsigned xx = 0; xx < own_w; xx++) {
                            const unsigned char *px = pixels + ((size_t)yy * own_w + xx) * 4;
                            int red = px[0] > 200 && px[1] < 50 && px[2] < 50;
                            if (yy >= own_h / 2) top += red;
                            else bottom += red;
                        }
                    printf("gldepth: frame 100 red: top %lu of %lu, bottom %lu of %lu\n", top,
                           (unsigned long)own_w * (own_h - own_h / 2), bottom, (unsigned long)own_w * (own_h / 2));
                    fflush(stdout);
                    free(pixels);
                }
            }
        }
        if (offscreen) {
            glBindFramebuffer(read_framebuffer, framebuffer);
            glBindFramebuffer(draw_framebuffer, 0);
            if (turned) glBlitFramebuffer(0, 0, (int)own_w, (int)own_h, 0, (int)h, (int)w, 0, colour_bit, linear);
            else glBlitFramebuffer(0, 0, (int)own_w, (int)own_h, 0, 0, (int)w, (int)h, colour_bit, linear);
        }
        glXSwapBuffers(display, window);
        if (frame == 30) {
            FILE *made = fopen("/tmp/gldepth-drawing", "w");
            if (made) fclose(made);
        }
    }
    puts(grown_at ? "gldepth: drew on after the screen grew" : "gldepth: the screen never grew");
    return !grown_at;
}

// A DXT block's texels as a decoder gives them: colours 0, 1, 1/3, 2/3 of the way (or 0, 1, 1/2 and black when the
// first colour is not the greater, for DXT1), alpha from DXT3's 4 bits or DXT5's 8 or 6 levels.
static void dxt_decode(int format, const unsigned char *d, unsigned char out[16][4]) {
    const unsigned char *c = format >= 2 ? d + 8 : d;
    unsigned c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8;
    int a[3] = {(c0 >> 11) << 3 | c0 >> 13, (c0 >> 5 & 63) << 2 | (c0 >> 9 & 3),
                (c0 & 31) << 3 | (c0 >> 2 & 7)};
    int b[3] = {(c1 >> 11) << 3 | c1 >> 13, (c1 >> 5 & 63) << 2 | (c1 >> 9 & 3),
                (c1 & 31) << 3 | (c1 >> 2 & 7)};
    int p[4][4];
    for (int k = 0; k < 3; k++) {
        p[0][k] = a[k], p[1][k] = b[k];
        if (format >= 2 || c0 > c1)
            p[2][k] = (2 * a[k] + b[k]) / 3, p[3][k] = (a[k] + 2 * b[k]) / 3;
        else
            p[2][k] = (a[k] + b[k]) / 2, p[3][k] = 0;
    }
    p[0][3] = p[1][3] = p[2][3] = p[3][3] = 255;
    if (format == 1 && c0 <= c1) p[3][3] = 0;
    unsigned indices = c[4] | c[5] << 8 | c[6] << 16 | (unsigned)c[7] << 24;
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 4; k++) out[i][k] = (unsigned char)p[indices >> (2 * i) & 3][k];
    if (format == 2)
        for (int i = 0; i < 16; i++) out[i][3] = (unsigned char)((d[i / 2] >> (4 * (i & 1)) & 15) * 17);
    if (format == 3) {
        unsigned a0 = d[0], a1 = d[1], level[8] = {a0, a1};
        for (unsigned k = 2; k < 8; k++)
            level[k] = a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1) / 7
                       : k < 6 ? ((6 - k) * a0 + (k - 1) * a1) / 5 : k == 6 ? 0 : 255;
        unsigned long long bits = 0;
        for (int i = 0; i < 6; i++) bits |= (unsigned long long)d[2 + i] << (8 * i);
        for (int i = 0; i < 16; i++) out[i][3] = (unsigned char)level[bits >> (3 * i) & 7];
    }
}

static unsigned dxt_random(void) {
    static unsigned state = 12345;
    state = state * 1103515245u + 12345u;
    return state >> 8;
}

// Block n of a texture: for DXT1, 4 colours, or 3 without black (with alpha: with transparent texels too); for DXT3
// and DXT5, one alpha, or one colour (DXT5: 8 alpha levels), and every eighth DXT5 block with both varying.
static int dxt_block(int format, int n, unsigned char *d) {
    for (int i = 0; i < 16; i++) d[i] = (unsigned char)dxt_random();
    unsigned char *c = format >= 2 ? d + 8 : d;
    unsigned c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8;
    if (format <= 1) {
        int four = n % 2 == 0;
        if (four != (c0 > c1)) {
            unsigned char t0 = c[0], t1 = c[1];
            c[0] = c[2], c[1] = c[3], c[2] = t0, c[3] = t1;
        }
        if (c[0] == c[2] && c[1] == c[3]) c[0] ^= 1;
        c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8;
        // Without alpha, a 3-colour block that uses black is exact on 2 partitions when a pattern fits it, approximated
        // otherwise: every fourth block keeps it, compared as approximate.
        if (c0 <= c1 && format == 0 && n % 4 == 3) return 1;
        if (c0 <= c1 && format == 0)
            for (int i = 4; i < 8; i++)
                for (int s = 0; s < 8; s += 2)
                    if ((c[i] >> s & 3) == 3) c[i] &= (unsigned char)~(1 << s);
        return 0;
    }
    int both = format == 3 && n % 8 == 7;
    if (both) return 1;
    if (n % 2 == 0) {  // one alpha
        if (format == 2) { unsigned char v = (unsigned char)(dxt_random() & 15); memset(d, v | v << 4, 8); }
        else { memset(d + 2, 0, 6); }
    } else {  // one colour, and for DXT5 8 alpha levels
        unsigned all = (c[4] & 3) * 0x55555555u;
        for (int i = 0; i < 4; i++) c[4 + i] = (unsigned char)(all >> (8 * i));
        if (format == 2) return 1;  // DXT3 alpha on 4 levels: approximate too
        if (d[0] <= d[1]) { unsigned char t = d[0]; d[0] = d[1], d[1] = t; if (d[0] == d[1]) d[0]++; }
    }
    return 0;
}

static int dxt(const char *mode) {
    int memory = !strcmp(mode, "memory"), pbo = !strcmp(mode, "pbo");
    LOAD(gl, void, glGenTextures, int, unsigned *);
    LOAD(gl, void, glBindTexture, unsigned, unsigned);
    LOAD(gl, void, glTexParameteri, unsigned, unsigned, int);
    LOAD(gl, void, glTexEnvi, unsigned, unsigned, int);
    LOAD(gl, void, glEnable, unsigned);
    LOAD(gl, void, glDisable, unsigned);
    LOAD(gl, void, glCompressedTexImage2D, unsigned, int, unsigned, int, int, int, int, const void *);
    LOAD(gl, void, glCompressedTexSubImage2D, unsigned, int, int, int, int, int, unsigned, int, const void *);
    LOAD(gl, void, glGenBuffers, int, unsigned *);
    LOAD(gl, void, glBindBuffer, unsigned, unsigned);
    LOAD(gl, void, glBufferData, unsigned, long, const void *, unsigned);
    LOAD(gl, void, glGenFramebuffers, int, unsigned *);
    LOAD(gl, void, glBindFramebuffer, unsigned, unsigned);
    LOAD(gl, void, glGenRenderbuffers, int, unsigned *);
    LOAD(gl, void, glBindRenderbuffer, unsigned, unsigned);
    LOAD(gl, void, glRenderbufferStorage, unsigned, unsigned, int, int);
    LOAD(gl, void, glFramebufferRenderbuffer, unsigned, unsigned, unsigned, unsigned);
    LOAD(gl, void, glViewport, int, int, int, int);
    LOAD(gl, void, glBegin, unsigned);
    LOAD(gl, void, glEnd, void);
    LOAD(gl, void, glTexCoord2f, float, float);
    LOAD(gl, void, glVertex2f, float, float);
    LOAD(gl, void, glReadPixels, int, int, int, int, unsigned, unsigned, void *);
    LOAD(gl, void, glFinish, void);
    LOAD(gl, unsigned, glGetError, void);
    enum { texture = 0x0DE1, nearest = 0x2600, side = 64, levels = 7, unpack = 0x88EC /* GL_PIXEL_UNPACK_BUFFER */ };
    static const unsigned formats[5] = {0x83F0, 0x83F1, 0x83F2, 0x83F3, 0x8C4F};
    static const char *names[5] = {"DXT1", "DXT1 with alpha", "DXT3", "DXT5", "sRGB DXT5"};
    unsigned framebuffers[2], colours[2];
    glGenFramebuffers(2, framebuffers);
    glGenRenderbuffers(2, colours);
    for (int i = 0; i < 2; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[i]);
        glBindRenderbuffer(GL_RENDERBUFFER, colours[i]);
        glRenderbufferStorage(GL_RENDERBUFFER, i ? 0x8C43 /* GL_SRGB8_ALPHA8 */ : GL_RGBA8, side, side);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colours[i]);
    }
    glEnable(texture);
    glDisable(0x0BE2 /* GL_BLEND */);
    glTexEnvi(0x2300 /* GL_TEXTURE_ENV */, 0x2200 /* MODE */, 0x1E01 /* GL_REPLACE */);
    int failed = 0;
    for (int f = 0; f < 5; f++) {
        int kind = f == 4 ? 3 : f, srgb = f == 4;
        unsigned name, size = kind <= 1 ? 8 : 16;
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffers[srgb]);
        if (srgb) glEnable(0x8DB9 /* GL_FRAMEBUFFER_SRGB */);
        glGenTextures(1, &name);
        glBindTexture(texture, name);
        glTexParameteri(texture, 0x2801, nearest);
        glTexParameteri(texture, 0x2800, nearest);
        static unsigned char data[levels][side / 4 * side / 4][16];
        static unsigned char approximate[levels][side / 4 * side / 4];
        for (int l = 0; l < levels; l++) {
            int w = side >> l, blocks = (w + 3) / 4;
            for (int n = 0; n < blocks * blocks; n++) approximate[l][n] = (unsigned char)dxt_block(kind, n, data[l][n]);
            unsigned char packed[side / 4 * side / 4 * 16];
            for (int n = 0; n < blocks * blocks; n++) memcpy(packed + n * size, data[l][n], size);
            int bytes = blocks * blocks * (int)size;
            if (!pbo) {
                glCompressedTexImage2D(texture, l, formats[f], w, w, 0, bytes, packed);
                continue;
            }
            unsigned buffer;
            glGenBuffers(1, &buffer);
            glBindBuffer(unpack, buffer);
            glBufferData(unpack, bytes, packed, 0x88E4 /* GL_STATIC_DRAW */);
            if (kind < 3) {
                glCompressedTexImage2D(texture, l, formats[f], w, w, 0, bytes, 0);
            } else {
                glBindBuffer(unpack, 0);
                glCompressedTexImage2D(texture, l, formats[f], w, w, 0, bytes, 0);
                glBindBuffer(unpack, buffer);
                glCompressedTexSubImage2D(texture, l, 0, 0, w, w, formats[f], bytes, 0);
            }
            glBindBuffer(unpack, 0);
        }
        int worst[2][2] = {{0, 0}, {0, 0}};  // exact blocks, approximate ones: colour, alpha
        for (int l = 0; l < levels; l++) {
            int w = side >> l, blocks = (w + 3) / 4;
            glTexParameteri(texture, 0x813C /* BASE_LEVEL */, l);
            glTexParameteri(texture, 0x813D /* MAX_LEVEL */, l);
            glViewport(0, 0, w, w);
            glBegin(GL_QUADS);
            glTexCoord2f(0, 0), glVertex2f(-1, -1);
            glTexCoord2f(1, 0), glVertex2f(1, -1);
            glTexCoord2f(1, 1), glVertex2f(1, 1);
            glTexCoord2f(0, 1), glVertex2f(-1, 1);
            glEnd();
            static unsigned char pixels[side * side][4];  // w rows of w
            glReadPixels(0, 0, w, w, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            for (int y = 0; y < w; y++)
                for (int x = 0; x < w; x++) {
                    int n = y / 4 * blocks + x / 4;
                    unsigned char texels[16][4];
                    dxt_decode(kind, data[l][n], texels);
                    const unsigned char *e = texels[y % 4 * 4 + x % 4], *g = pixels[y * w + x];
                    int dc = 0, da = abs(g[3] - e[3]);
                    if (e[3])  // a transparent texel's colour does not matter
                        for (int k = 0; k < 3; k++) dc = abs(g[k] - e[k]) > dc ? abs(g[k] - e[k]) : dc;
                    int *at = worst[approximate[l][n]];
                    at[0] = dc > at[0] ? dc : at[0];
                    at[1] = da > at[1] ? da : at[1];
                }
        }
        int bad = worst[0][0] > 3 || worst[0][1] > 3 || (kind && worst[1][0] > 6) || worst[1][1] > 64;
        printf("gldepth: dxt %s: exact blocks within %d in colour and %d in alpha, approximate ones %d and %d%s\n",
               names[f],
               worst[0][0], worst[0][1], worst[1][0], worst[1][1], bad ? " (too far)" : "");
        failed |= bad;
        if (srgb) glDisable(0x8DB9);
    }
    unsigned error = glGetError();
    if (error) printf("gldepth: dxt error 0x%x\n", error), failed = 1;
    if (pbo) {
        // Mesa says its totals of the compressed uploads at the first upload 10 s on: one of zeros, from memory.
        sleep(11);
        unsigned last;
        static unsigned char zeros[32];
        glGenTextures(1, &last);
        glBindTexture(texture, last);
        glCompressedTexImage2D(texture, 0, 0x83F0, 8, 8, 0, sizeof(zeros), zeros);
        glFinish();
    }
    if (memory) {
        // 16 MiB of DXT5: 64 MiB unpacked, 16 MiB as ASTC 4x4.
        enum { big = 1024 };
        unsigned char *blocks = malloc(big * big);
        for (int i = 0; i < big * big; i++) blocks[i] = (unsigned char)dxt_random();
        unsigned names16[16];
        glGenTextures(16, names16);
        for (int i = 0; i < 16; i++) {
            glBindTexture(texture, names16[i]);
            glCompressedTexImage2D(texture, 0, 0x83F3, big, big, 0, big * big, blocks);
        }
        glFinish();
        free(blocks);
        puts("gldepth: dxt memory uploaded");
        fflush(stdout);
        // The host reports live device memory meanwhile; Mesa reports its totals at the first upload 10 s on.
        sleep(11);
        unsigned last;
        unsigned char one[16] = {0};
        glGenTextures(1, &last);
        glBindTexture(texture, last);
        glCompressedTexImage2D(texture, 0, 0x83F3, 4, 4, 0, 16, one);
        glFinish();
    }
    printf("gldepth: dxt done: %s\n", failed ? "FAILED" : "correct");
    return failed;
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
    int resting = argc > 1 && (!strcmp(argv[1], "rest") || !strcmp(argv[1], "queries") || !strcmp(argv[1], "exposure") ||
                               !strcmp(argv[1], "keeps"));
    // "splits N [ORDER] [screen]"
    const char *order = "merged";
    int full = resting;
    for (int i = 3; argc > 1 && !strcmp(argv[1], "splits") && i < argc; i++) {
        if (!strcmp(argv[i], "screen")) full = 1;
        else order = argv[i];
    }
    unsigned width = full ? (unsigned)XDisplayWidth(display, screen) : SIZE;
    unsigned height = full ? (unsigned)XDisplayHeight(display, screen) : SIZE;
    XID window = XCreateWindow(display, root, 0, 0, width, height, 0, visual->depth, 1, visual->visual,
                               (1L << 3) | (1L << 13), &attributes);
    XMapWindow(display, window);
    XSync(display, 0);
    if (argc > 1 && (!strcmp(argv[1], "unbound") || !strcmp(argv[1], "atlas")))
        return core_context(display, visual, window, !strcmp(argv[1], "atlas"));
    void *context = glXCreateContext(display, visual, NULL, 1);
    if (!context || !glXMakeCurrent(display, window, context)) return puts("gldepth: no context"), 2;
    if (argc > 1 && !strcmp(argv[1], "uploads")) return uploads(argc > 2 && !strcmp(argv[2], "compressed"));
    if (argc > 1 && !strcmp(argv[1], "dxt")) return dxt(argc > 2 ? argv[2] : "");
    if (argc > 1 && !strcmp(argv[1], "ask-too-much")) return ask_too_much(display, screen);
    if (argc > 1 && !strcmp(argv[1], "queries")) return queries(display, window, width, height);
    if (argc > 1 && !strcmp(argv[1], "splits"))
        return splits(display, window, argc > 2 ? atoi(argv[2]) : 1, order);
    if (argc > 1 && !strcmp(argv[1], "lights")) return lights(display, window, argc > 2 ? argv[2] : "");
    if (argc > 1 && !strcmp(argv[1], "stores")) return stores(display, window);
    if (argc > 1 && !strcmp(argv[1], "dynamic")) return dynamic();
    if (argc > 1 && !strcmp(argv[1], "exposure")) return exposure(display, window, width, height);
    if (argc > 1 && !strcmp(argv[1], "turn")) return turn(display, window, context, argc > 2 && !strcmp(argv[2], "thread"));
    if (argc > 1 && !strcmp(argv[1], "keeps")) {
        unsigned own_w = width, own_h = height;
        int with_depth = argc > 3 && !strcmp(argv[3], "depth");
        if (argc > 3 && !with_depth && sscanf(argv[3], "%ux%u", &own_w, &own_h) != 2) own_w = width, own_h = height;
        unsigned settle = argc > 5 && !strcmp(argv[4], "settles") ? (unsigned)atoi(argv[5]) : 0;
        return keeps(x11, display, root, window, width, height, argc > 2 && !strcmp(argv[2], "follow"),
                     argc > 2 && !strcmp(argv[2], "offscreen"), own_w, own_h, with_depth,
                     with_depth && argc > 4 && !strcmp(argv[4], "turned"),
                     with_depth && argc > 4 && !strcmp(argv[4], "stencil"),
                     settle);
    }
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
