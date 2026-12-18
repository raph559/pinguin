// For tests/test_native_x86.py: a dynamic vertex buffer filled the way ToGL (Source's OpenGL layer, which Garry's Mod
// runs in 32 bits) fills it, through FEX's OpenGL thunk. Every quad is appended at the next offset (a no-overwrite
// lock: ToGL writes it into its own memory and hands it over with glBufferSubData, 128 KiB at a time) and drawn on its
// own, as the sky's faces are; the buffer is orphaned (glBufferData with no data, ToGL's discard lock) at each frame,
// or only once full. Then the whole frame is read back and the centre of each quad's cell is checked against the
// colour written for it in that frame.
//     glbuf32 [frames] [bytes a lock] [quads between flushes] [modes]
// bytes a lock pads each lock with vertices no draw uses (a lock of up to 320 bytes is queued as it is by Mesa's
// threaded context; a larger one is copied in when it is made). The modes are letters:
//   a  the buffer is appended to across frames and orphaned only once full, as a Direct3D 9 dynamic buffer is;
//   i  each quad is 4 vertices drawn through 6 indices appended the same way to a dynamic index buffer;
//   r  with i, each quad's indices are written at the same place instead, just past the start (glthread copies only
//      what is written past it), over the ones the draw before read, which the GPU may not have drawn yet;
//   s  with i, 16-bit indices (Direct3D 9's) in a 4 KiB index buffer drawn from a base vertex, so that the index buffer
//      is orphaned and starts again within a frame, as Garry's Mod's 64 KiB one does under a menu full of text;
//   b  each frame's quads are all written first, then all drawn, as a batch of a menu's elements is: each draw reads
//      what was written before the copies and renames of the writes after it (the buffers are orphaned between frames
//      only, so that a frame fits);
//   o  each frame writes its quads over the last frame's, from the start of the same storage, which the GPU may still
//      read (a lock without discard nor no-overwrite);
//   f  a child forked without exec once the context is made (as a game's browser helpers are) works a little every
//      millisecond while the parent draws, so that the processes of a family take turns;
//   m  alone: buffers left mapped (see left_mapped) instead of frames.
// Prints "glbuf32: F frames of N quads, ..., W wrong" and the first wrong cells. It links to the Steam runtime's i386 libc, without i386 headers.
typedef __SIZE_TYPE__ size_t;
typedef unsigned int GLuint;
typedef int GLint;
typedef unsigned int GLenum;
typedef int GLsizei;
typedef long GLintptr;
typedef long GLsizeiptr;
typedef float GLfloat;
typedef unsigned int GLbitfield;
struct timespec32 { long sec, nsec; };
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
extern int atoi(const char *);
extern void *malloc(size_t);
extern void *memset(void *, int, size_t);
extern int fork(void);
extern int kill(int, int);
extern int waitpid(int, int *, int);
extern int nanosleep(const struct timespec32 *, struct timespec32 *);
extern void _exit(int);
extern char *strchr(const char *, int);
// struct mallinfo on i386: ten ints, the bytes in use by small blocks 8th, those of mmapped blocks 5th.
struct mallinfo32 { int arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost; };
extern struct mallinfo32 mallinfo(void);

enum { RTLD_NOW = 2, RTLD_GLOBAL = 0x100 };
enum {
    GL_ARRAY_BUFFER = 0x8892, GL_DYNAMIC_DRAW = 0x88E8, GL_TRIANGLES = 4, GL_FLOAT = 0x1406, GL_UNSIGNED_BYTE = 0x1401,
    GL_VERTEX_ARRAY = 0x8074, GL_COLOR_ARRAY = 0x8076, GL_COLOR_BUFFER_BIT = 0x4000, GL_RGBA = 0x1908,
    GL_PACK_ALIGNMENT = 0x0D05, GL_VERSION = 0x1F02, GL_RENDERER = 0x1F01, GL_ELEMENT_ARRAY_BUFFER = 0x8893,
    GL_UNSIGNED_INT = 0x1405, GL_UNSIGNED_SHORT = 0x1403, GL_MAP_WRITE_BIT = 0x0002,
    GLX_RGBA = 4, GLX_DOUBLEBUFFER = 5, GLX_RED_SIZE = 8, GLX_GREEN_SIZE = 9, GLX_BLUE_SIZE = 10,
};
enum { WIDTH = 320, HEIGHT = 192, COLUMNS = 10, ROWS = 6, CELLS = COLUMNS * ROWS, CELL = 32 };
// ToGL's dynamic vertex buffer on the phone was 1.5 MiB.
enum { BUFFER_BYTES = 1572864, INDEX_BYTES = 262144, CHUNK = 0x20000 };

// XVisualInfo on i386: the visual first, the depth at 12 bytes.
struct visual_info { void *visual; unsigned long id; int screen, depth; };

static void *(*XOpenDisplay)(const char *);
static int (*XDefaultScreen)(void *);
static unsigned long (*XRootWindow)(void *, int);
static unsigned long (*XCreateColormap)(void *, unsigned long, void *, int);
static unsigned long (*XCreateWindow)(void *, unsigned long, int, int, unsigned, unsigned, unsigned, int, unsigned, void *,
                                      unsigned long, void *);
static int (*XMapWindow)(void *, unsigned long);
static int (*XSync)(void *, int);
static void *(*glXGetProcAddressARB)(const char *);
static struct visual_info *(*glXChooseVisual)(void *, int, int *);
static void *(*glXCreateContext)(void *, struct visual_info *, void *, int);
static int (*glXMakeCurrent)(void *, unsigned long, void *);
static void (*glXSwapBuffers)(void *, unsigned long);
static const char *(*glGetString)(GLenum);
static void (*glGenBuffers)(GLsizei, GLuint *);
static void (*glBindBuffer)(GLenum, GLuint);
static void (*glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
static void (*glBufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
static void (*glEnableClientState)(GLenum);
static void (*glVertexPointer)(GLint, GLenum, GLsizei, const void *);
static void (*glColorPointer)(GLint, GLenum, GLsizei, const void *);
static void (*glDrawArrays)(GLenum, GLint, GLsizei);
static void (*glDrawElements)(GLenum, GLsizei, GLenum, const void *);
static void (*glDrawElementsBaseVertex)(GLenum, GLsizei, GLenum, const void *, GLint);
static void (*glViewport)(GLint, GLint, GLsizei, GLsizei);
static void (*glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
static void (*glClear)(GLbitfield);
static void (*glFlush)(void);
static void (*glPixelStorei)(GLenum, GLint);
static void (*glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
static GLenum (*glGetError)(void);
static void *(*glMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
static void (*glDeleteBuffers)(GLsizei, const GLuint *);

struct vertex { float x, y; unsigned char r, g, b, a; };

// The colour of a cell in a frame: never black (the cleared background), and not the colour the cell had a frame or
// two before.
static unsigned colour(int frame, int cell) {
    unsigned h = (unsigned)(frame * 97 + cell * 31 + 7) * 2654435761u;
    unsigned r = 64 + (h >> 24) % 192, g = 64 + (h >> 16) % 192, b = 64 + (h >> 8) % 192;
    return r | g << 8 | b << 16;
}

// ToGL's unlock: what the lock wrote goes to the buffer 128 KiB at a time.
static void hand_over(GLenum target, int offset, int bytes, const void *data) {
    for (int done = 0; done < bytes; done += CHUNK)
        glBufferSubData(target, offset + done, bytes - done < CHUNK ? bytes - done : CHUNK,
                        (const char *)data + done);
}

static int load(void *lib, const char *name, void *slot) {
    void *f = dlsym(lib, name);
    if (!f && glXGetProcAddressARB) f = glXGetProcAddressARB(name);
    if (!f) printf("glbuf32: no %s\n", name);
    *(void **)slot = f;
    return f != 0;
}

// "m": buffers left mapped, as a program may leave them: 2000 buffers of 64 KiB mapped for writing and written, then
// every other one given new data store while mapped (glBufferData unmaps it) and all deleted while mapped. Through
// FEX's 32-bit OpenGL thunk a mapping is a shadow in the program's own heap, below 4 GiB, which glUnmapBuffer gives
// back: the heap must not keep what was mapped (Tomb Raider's ran out after 5 to 34 minutes). Prints
// "glbuf32: maps: 2000 buffers left mapped, the heap grew K KiB of M KiB mapped, error 0x..".
static int left_mapped(void *gl) {
    if (!load(gl, "glMapBufferRange", &glMapBufferRange) || !load(gl, "glDeleteBuffers", &glDeleteBuffers)) return 1;
    enum { BUFFERS = 2000, BYTES = 65536 };
    struct mallinfo32 before = mallinfo();
    for (int i = 0; i < BUFFERS; i++) {
        GLuint buffer;
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, BYTES, 0, GL_DYNAMIC_DRAW);
        void *mapped = glMapBufferRange(GL_ARRAY_BUFFER, 0, BYTES, GL_MAP_WRITE_BIT);
        if (!mapped) {
            printf("glbuf32: maps: buffer %d not mapped, error 0x%x\n", i, glGetError());
            return 1;
        }
        memset(mapped, i & 0xff, BYTES);
        if (i & 1) glBufferData(GL_ARRAY_BUFFER, BYTES, 0, GL_DYNAMIC_DRAW);
        glDeleteBuffers(1, &buffer);
    }
    struct mallinfo32 after = mallinfo();
    int grew = (after.uordblks + after.hblkhd) - (before.uordblks + before.hblkhd);
    printf("glbuf32: maps: %d buffers left mapped, the heap grew %d KiB of %d KiB mapped, error 0x%x\n", BUFFERS,
           grew / 1024, BUFFERS * (BYTES / 1024), glGetError());
    return 0;
}

int main(int argc, char **argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 120;
    int lock = argc > 2 ? atoi(argv[2]) : 72;
    int flush_every = argc > 3 ? atoi(argv[3]) : 8;
    if (lock < (int)(6 * sizeof(struct vertex))) lock = 6 * sizeof(struct vertex);
    lock = (lock + (int)sizeof(struct vertex) - 1) / (int)sizeof(struct vertex) * (int)sizeof(struct vertex);
    void *x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_GLOBAL);
    void *gl = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!x11 || !gl) {
        printf("glbuf32: %s\n", dlerror());
        return 1;
    }
    int ok = load(gl, "glXGetProcAddressARB", &glXGetProcAddressARB);
    ok &= load(x11, "XOpenDisplay", &XOpenDisplay) & load(x11, "XDefaultScreen", &XDefaultScreen) &
          load(x11, "XRootWindow", &XRootWindow) & load(x11, "XCreateColormap", &XCreateColormap) &
          load(x11, "XCreateWindow", &XCreateWindow) & load(x11, "XMapWindow", &XMapWindow) &
          load(x11, "XSync", &XSync);
    ok &= load(gl, "glXChooseVisual", &glXChooseVisual) & load(gl, "glXCreateContext", &glXCreateContext) &
          load(gl, "glXMakeCurrent", &glXMakeCurrent) & load(gl, "glXSwapBuffers", &glXSwapBuffers);
    if (!ok) return 1;
    void *display = XOpenDisplay(0);
    if (!display) {
        printf("glbuf32: no X display\n");
        return 1;
    }
    int screen = XDefaultScreen(display);
    int attributes[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, 0};
    struct visual_info *visual = glXChooseVisual(display, screen, attributes);
    if (!visual) {
        printf("glbuf32: no GLX visual\n");
        return 1;
    }
    unsigned long root = XRootWindow(display, screen);
    // XSetWindowAttributes on i386: 15 words, the border pixel 4th, the colormap 14th.
    unsigned long set[15];
    memset(set, 0, sizeof(set));
    set[13] = XCreateColormap(display, root, visual->visual, 0);
    unsigned long window = XCreateWindow(display, root, 0, 0, WIDTH, HEIGHT, 0, visual->depth, 1 /* InputOutput */,
                                         visual->visual, 1ul << 3 | 1ul << 13, set);
    XMapWindow(display, window);
    XSync(display, 0);
    void *context = glXCreateContext(display, visual, 0, 1);
    if (!context || !glXMakeCurrent(display, window, context)) {
        printf("glbuf32: no GLX context\n");
        return 1;
    }
    ok = load(gl, "glGetString", &glGetString) & load(gl, "glGenBuffers", &glGenBuffers) &
         load(gl, "glBindBuffer", &glBindBuffer) & load(gl, "glBufferData", &glBufferData) &
         load(gl, "glBufferSubData", &glBufferSubData) & load(gl, "glEnableClientState", &glEnableClientState) &
         load(gl, "glVertexPointer", &glVertexPointer) & load(gl, "glColorPointer", &glColorPointer) &
         load(gl, "glDrawArrays", &glDrawArrays) & load(gl, "glDrawElements", &glDrawElements) &
         load(gl, "glViewport", &glViewport) &
         load(gl, "glClearColor", &glClearColor) & load(gl, "glClear", &glClear) & load(gl, "glFlush", &glFlush) &
         load(gl, "glPixelStorei", &glPixelStorei) & load(gl, "glReadPixels", &glReadPixels) &
         load(gl, "glGetError", &glGetError);
    if (!ok) return 1;
    printf("glbuf32: %s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    const char *modes = argc > 4 ? argv[4] : "";
    if (strchr(modes, 'm')) return left_mapped(gl);
    int append = strchr(modes, 'a') != 0, indexed = strchr(modes, 'i') != 0, rewrite = strchr(modes, 'r') != 0;
    int shorts = strchr(modes, 's') != 0, batch = strchr(modes, 'b') != 0, over = strchr(modes, 'o') != 0;
    struct { int first, at, base; } drawn[CELLS];
    if (shorts && !load(gl, "glDrawElementsBaseVertex", &glDrawElementsBaseVertex)) return 1;
    const int index_bytes = shorts ? 4096 : INDEX_BYTES, quad_bytes = shorts ? 12 : 24;
    int child = 0;
    if (strchr(modes, 'f')) {
        child = fork();
        if (child == 0) {
            // Until the parent ends it: a little work on its own memory, then a millisecond's sleep.
            volatile unsigned char *mine = malloc(1 << 20);
            const struct timespec32 ms = {0, 1000000};
            for (unsigned turn = 0;; turn++) {
                for (int i = 0; i < (1 << 20); i += 4096) mine[i] = (unsigned char)(turn + i);
                nanosleep(&ms, 0);
            }
            _exit(0);
        }
        printf("glbuf32: forked %d\n", child);
    }

    GLuint buffer, indices;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, BUFFER_BYTES, 0, GL_DYNAMIC_DRAW);
    glGenBuffers(1, &indices);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_bytes, 0, GL_DYNAMIC_DRAW);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glVertexPointer(2, GL_FLOAT, sizeof(struct vertex), (const void *)0);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(struct vertex), (const void *)8);
    glViewport(0, 0, WIDTH, HEIGHT);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    // ToGL's own memory for a lock, handed over by glBufferSubData at unlock.
    struct vertex *staging = malloc((size_t)lock);
    unsigned char *pixels = malloc(WIDTH * HEIGHT * 4);
    unsigned wrong = 0, shown = 0, orphans = 0;
    int offset = 0, index_offset = 0;
    for (int frame = 0; frame < frames; frame++) {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (over) {
            offset = index_offset = 0;
        } else if (!append) {
            // The discard lock at each frame: new storage for the whole buffer.
            glBufferData(GL_ARRAY_BUFFER, BUFFER_BYTES, 0, GL_DYNAMIC_DRAW);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_bytes, 0, GL_DYNAMIC_DRAW);
            offset = index_offset = 0;
            orphans++;
        }
        if (batch && offset + CELLS * lock > BUFFER_BYTES) {
            glBufferData(GL_ARRAY_BUFFER, BUFFER_BYTES, 0, GL_DYNAMIC_DRAW);
            offset = 0;
            orphans++;
        }
        if (batch && index_offset + CELLS * quad_bytes > index_bytes) {
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_bytes, 0, GL_DYNAMIC_DRAW);
            index_offset = 0;
        }
        for (int cell = 0; cell < CELLS; cell++) {
            if (offset + lock > BUFFER_BYTES) {
                // The discard lock once full.
                glBufferData(GL_ARRAY_BUFFER, BUFFER_BYTES, 0, GL_DYNAMIC_DRAW);
                offset = 0;
                orphans++;
            }
            if (index_offset + quad_bytes > index_bytes) {
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, index_bytes, 0, GL_DYNAMIC_DRAW);
                index_offset = 0;
            }
            int column = cell % COLUMNS, row = cell / COLUMNS;
            float x0 = -1.0f + 2.0f * (float)(column * CELL + 4) / WIDTH;
            float x1 = -1.0f + 2.0f * (float)(column * CELL + CELL - 4) / WIDTH;
            float y0 = -1.0f + 2.0f * (float)(row * CELL + 4) / HEIGHT;
            float y1 = -1.0f + 2.0f * (float)(row * CELL + CELL - 4) / HEIGHT;
            unsigned c = colour(frame, cell);
            // Six vertices of two triangles, or the four corners drawn through six indices.
            const float triangles[6][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y0}, {x1, y1}, {x0, y1}};
            const float corners[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
            int count = lock / (int)sizeof(struct vertex), used = indexed ? 4 : 6;
            for (int i = 0; i < count; i++) {
                const float *at = indexed ? corners[i < used ? i : 0] : triangles[i < used ? i : 0];
                staging[i].x = at[0], staging[i].y = at[1];
                staging[i].r = c & 255, staging[i].g = c >> 8 & 255, staging[i].b = c >> 16 & 255, staging[i].a = 255;
            }
            hand_over(GL_ARRAY_BUFFER, offset, lock, staging);
            int first = offset / (int)sizeof(struct vertex);
            if (indexed && shorts) {
                // From a base vertex a multiple of 4096 below the quad's, so that its indices differ from its
                // neighbours' and a draw reading another quad's indices draws in the wrong cell.
                int base = first & ~4095, k = first - base;
                unsigned short quad[6] = {(unsigned short)k,       (unsigned short)(k + 1), (unsigned short)(k + 2),
                                          (unsigned short)k,       (unsigned short)(k + 2), (unsigned short)(k + 3)};
                int at = rewrite ? (int)sizeof(quad) : index_offset;
                hand_over(GL_ELEMENT_ARRAY_BUFFER, at, sizeof(quad), quad);
                drawn[cell].first = first, drawn[cell].at = at, drawn[cell].base = base;
                if (!batch) glDrawElementsBaseVertex(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const void *)(long)at, base);
                if (!rewrite) index_offset += sizeof(quad);
            } else if (indexed) {
                unsigned quad[6] = {first, first + 1, first + 2, first, first + 2, first + 3};
                int at = rewrite ? (int)sizeof(quad) : index_offset;
                hand_over(GL_ELEMENT_ARRAY_BUFFER, at, sizeof(quad), quad);
                drawn[cell].first = first, drawn[cell].at = at, drawn[cell].base = -1;
                if (!batch) glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, (const void *)(long)at);
                if (!rewrite) index_offset += sizeof(quad);
            } else {
                drawn[cell].first = first, drawn[cell].at = -1, drawn[cell].base = -1;
                if (!batch) glDrawArrays(GL_TRIANGLES, first, 6);
            }
            offset += lock;
            if (flush_every > 0 && cell % flush_every == flush_every - 1) glFlush();
        }
        for (int cell = 0; batch && cell < CELLS; cell++) {
            if (drawn[cell].at < 0)
                glDrawArrays(GL_TRIANGLES, drawn[cell].first, 6);
            else if (drawn[cell].base >= 0)
                glDrawElementsBaseVertex(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const void *)(long)drawn[cell].at,
                                         drawn[cell].base);
            else
                glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, (const void *)(long)drawn[cell].at);
        }
        glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        for (int cell = 0; cell < CELLS; cell++) {
            int x = (cell % COLUMNS) * CELL + CELL / 2, y = (cell / COLUMNS) * CELL + CELL / 2;
            const unsigned char *p = pixels + (y * WIDTH + x) * 4;
            unsigned got = p[0] | p[1] << 8 | p[2] << 16, want = colour(frame, cell);
            if (got != want) {
                wrong++;
                if (shown++ < 8) printf("glbuf32: frame %d cell %d is %06x, not %06x\n", frame, cell, got, want);
            }
        }
        glXSwapBuffers(display, window);
    }
    GLenum error = glGetError();
    if (child > 0) {
        kill(child, 9);
        waitpid(child, 0, 0);
    }
    printf("glbuf32: %d frames of %d quads, locks of %d bytes, a flush every %d, modes \"%s\", %u orphans, %u wrong, "
           "error 0x%x\n", frames, CELLS, lock, flush_every, modes, orphans, wrong, error);
    return 0;
}

// What crt1.o does for a program linked without it (glibc's sysdeps/i386/start.S, position dependent).
__asm__(".globl _start\n"
        "_start:\n"
        "  xorl %ebp, %ebp\n"
        "  popl %esi\n"
        "  movl %esp, %ecx\n"
        "  andl $-16, %esp\n"
        "  pushl %eax\n"
        "  pushl %esp\n"
        "  pushl %edx\n"
        "  pushl $0\n"
        "  pushl $0\n"
        "  pushl %ecx\n"
        "  pushl %esi\n"
        "  pushl $main\n"
        "  call __libc_start_main\n"
        "  hlt\n");
