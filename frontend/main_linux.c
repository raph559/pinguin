// pinguin-linux --root DIR [--env K=V]... [--cwd DIR] [--wait-unix PATH] [--export-unix GUEST=HOST]...
//         [--serve-unix GUEST=HOST]... -- PROGRAM ARGS... [::: PROGRAM ARGS...]...
// Programs after the first start once a guest socket is bound at the --wait-unix path, each on its own thread in
// this process, the way an app runs an X server and its clients. --export-unix relays a host socket to a guest one.
// --serve-unix serves guest connections at GUEST (pinguin_native_serve_unix), each relayed to a new one to host HOST.
// PINGUIN_TEST_GL=DIR serves the guest GLES/EGL libraries from DIR/libEGL.so.1 and DIR/libGLESv2.so.2, and
// PINGUIN_TEST_VK=FILE the guest libvulkan from that Vulkan library. PINGUIN_TEST_DEVICES=FILE presses A and moves the left
// stick of the virtual controller, again and again, and appends what guests play to FILE. PINGUIN_TEST_GPU_PAUSE=SECONDS
// starts with guest graphics submissions paused and resumes them after that long. PINGUIN_TEST_PRESENTER=1 takes the
// frames of Vulkan windows that fill the X screen as an app shows them (pinguin_native_set_presenter), and counts them;
// with PINGUIN_TEST_DEPTH=1 it also asks for their depth, as frame generation does, and says whether it came.
// PINGUIN_TEST_SESSION_ACTIVITY=1 reads the first session's activity (pinguin_native_session_activity) and FEX's
// compiler report again and again while the programs run, as the app does, and then says which FEX block counts it saw.
// PINGUIN_TEST_FOLLOW=WxH: with it, once 60 frames came, the X screen is made WxH as an app makes it
// (pinguin_native_x11_resize), and what pinguin_native_set_follow_watcher answers is printed; =watch prints the
// answers alone; =WxH,WxH... makes each next size 6 s after the one before.
#include "pinguin.h"
#include "dispatch.h"
#include "host.h"
#include "host_gl.h"
#include "host_vk.h"
#include "jitpool.h"
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char *root, *cwd;

static void *record_audio(void *argument) {
    int fd = (int)(intptr_t)argument;
    FILE *out = fopen(getenv("PINGUIN_TEST_DEVICES"), "a");
    char chunk[4096];
    for (ssize_t n; out && (n = read(fd, chunk, sizeof(chunk))) > 0;) {
        fwrite(chunk, 1, (size_t)n, out);
        fflush(out);
    }
    if (out) fclose(out);
    close(fd);
    return NULL;
}

static void *resume_gpu(void *argument) {
    sleep((unsigned)(intptr_t)argument);
    if (getenv("PINGUIN_TEST_GLOBAL_GATE")) {
        for (int i = 0; i < 3000 && !pinguin_gpu_waiters(); i++) usleep(10000);
        pinguin_native_set_paused(1);
        pinguin_native_set_paused(1);
        pinguin_native_set_gpu_paused(0);
        pinguin_session_activity activity;
        pinguin_native_session_activity(1, &activity);
        pinguin_native_set_pace(60);
        usleep(50000);
        fprintf(stderr, "pinguin-linux: global pause, %d waiting submissions\n", pinguin_gpu_waiters());
        if (getenv("PINGUIN_TEST_PAUSE_KILL")) {
            pinguin_native_kill_all();
            return NULL;
        }
    }
    fprintf(stderr, "pinguin-linux: graphics work resumes\n");
    if (getenv("PINGUIN_TEST_GLOBAL_GATE")) pinguin_native_set_paused(0);
    else pinguin_native_set_gpu_paused(0);
    return NULL;
}

static uint64_t self_cpu_us(void) {
    struct rusage u;
    if (getrusage(RUSAGE_SELF, &u)) return 0;
    return (uint64_t)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000ull +
           (uint64_t)(u.ru_utime.tv_usec + u.ru_stime.tv_usec);
}

static void *test_pause(void *argument) {
    unsigned ms = (unsigned)(intptr_t)argument;
    usleep(100 * 1000);
    // PINGUIN_TEST_PAUSE_WHEN=path: the pause starts once that file exists (a test makes it when the program draws).
    const char *when = getenv("PINGUIN_TEST_PAUSE_WHEN");
    for (int i = 0; when && i < 60000 && access(when, F_OK) != 0; i++) usleep(10 * 1000);
    pinguin_native_set_paused(1);
    usleep(100 * 1000);
    uint64_t c0 = self_cpu_us();
    usleep(ms * 1000);
    uint64_t c1 = self_cpu_us();
    fprintf(stderr, "pinguin-linux: paused %u ms, cpu used %llu us\n", ms, (unsigned long long)(c1 - c0));
    if (getenv("PINGUIN_TEST_PAUSE_KILL")) pinguin_native_kill_all();
    else pinguin_native_set_paused(0);
    return NULL;
}

static void audio_opened(int fd, void *context) {
    pthread_t thread;
    pthread_create(&thread, NULL, record_audio, (void *)(intptr_t)fd);
    pthread_detach(thread);
}

static void rumble_played(uint16_t strong, uint16_t weak, void *context) {
    (void)context;
    fprintf(stderr, "pinguin-linux: rumble strong %u weak %u\n", strong, weak);
}

static void *move_controller(void *unused) {
    for (;;) {
        pinguin_native_gamepad state = {0};
        pinguin_native_set_gamepad(&state);
        usleep(20 * 1000);
        state.buttons = PINGUIN_PAD_A | PINGUIN_PAD_BACK | PINGUIN_PAD_START | PINGUIN_PAD_GUIDE;
        state.lx = 1000;
        pinguin_native_set_gamepad(&state);
        usleep(20 * 1000);
    }
    return NULL;
}

// SIGUSR2 to pinguin-linux logs every guest thread and its syscall, to find what a hung program waits for. SIGUSR1 kills
// every guest process, as an embedding app's stop button does.
// PINGUIN_NATIVE_PROFILE=1: the per-thread CPU and sampling report the app logs every 10 s (pinguin_native_thread_report),
// or every PINGUIN_TEST_REPORT_SECONDS for the tests.
static void *report_threads(void *unused) {
    (void)unused;
    const char *every = getenv("PINGUIN_TEST_REPORT_SECONDS");
    unsigned seconds = every && atoi(every) > 0 ? (unsigned)atoi(every) : 10;
    for (;;) {
        sleep(seconds);
        pinguin_native_thread_report();
        fprintf(stderr, "PINGUIN report blocks=%llu x18_insns=%llu resets=%llu last_reset_wait_us=%llu\n",
                (unsigned long long)pinguin_stats.blocks_translated, (unsigned long long)pinguin_stats.x18_insns,
                (unsigned long long)pinguin_stats.resets, (unsigned long long)pinguin_stats.reset_wait_us);
        char jit[600];
        pinguin_jit_report(jit, sizeof(jit));
        if (jit[0]) fprintf(stderr, "PINGUIN %s\n", jit);
        pinguin_jit_compiler_report(jit, sizeof(jit));
        if (jit[0]) fprintf(stderr, "PINGUIN %s\n", jit);
    }
    return NULL;
}

// PINGUIN_TEST_VK_CALLS=1: the app's per-second Vulkan report (pinguin_vk_call_report), the split report and the
// store report every 2 s, for the tests.
static void *report_vk_calls(void *unused) {
    (void)unused;
    for (;;) {
        sleep(2);
        char hc[256], line[1536];
        pinguin_native_hostcall_report(hc, sizeof(hc), pinguin_vk_host_call_name);
        pinguin_vk_call_report(line, sizeof(line), 2);
        if (line[0]) fprintf(stderr, "PINGUIN vulkan: %s\n", line);
        pinguin_vk_split_report(line, sizeof(line), 2);
        if (line[0]) fprintf(stderr, "PINGUIN vulkan: %s\n", line);
        pinguin_vk_store_report(line, sizeof(line), 2);
        if (line[0]) fprintf(stderr, "PINGUIN vulkan: %s\n", line);
        pinguin_vk_memory_report(line, sizeof(line));
        if (line[0] && getenv("PINGUIN_VK_STATS")) fprintf(stderr, "PINGUIN %s\n", line);
    }
    return NULL;
}

static void *dump_on_signal(void *arg) {
    sigset_t *set = arg;
    for (int sig; !sigwait(set, &sig);) {
        if (sig == SIGUSR1) pinguin_native_kill_all();
        else pinguin_native_dump();
    }
    return NULL;
}

static unsigned long presented;  // count_frame's frames
static unsigned long depth_seen, depth_missed;  // frames that came with depth, and without it after one did

static int count_frame(void *texture, unsigned width, unsigned height, void *context) {
    unsigned long n = __atomic_add_fetch(&presented, 1, __ATOMIC_RELAXED);
    usleep(2000);  // as long as a GPU copy and its wait might take
    if (n == 1 || n % 50 == 0) fprintf(stderr, "pinguin-linux: the presenter got %lu frames of %ux%u\n", n, width, height);
    // PINGUIN_TEST_DEPTH: the depth that came with each frame (pinguin_native_present_depth), as frame generation asks,
    // and how many frames came without it once one had come with it.
    if (!getenv("PINGUIN_TEST_DEPTH")) return texture != NULL;
    void *depth = NULL;
    unsigned flags = 0;
    int with = pinguin_native_present_depth(&depth, &flags);
    if (with) __atomic_add_fetch(&depth_seen, 1, __ATOMIC_RELAXED);
    else if (__atomic_load_n(&depth_seen, __ATOMIC_RELAXED)) __atomic_add_fetch(&depth_missed, 1, __ATOMIC_RELAXED);
    if (n == 1 || n % 50 == 0) {
        fprintf(stderr, "pinguin-linux: by frame %lu, %lu frames came without depth after one came with it\n", n,
                __atomic_load_n(&depth_missed, __ATOMIC_RELAXED));
        fprintf(stderr, "pinguin-linux: frame %lu %s%s%s\n", n, with ? "came with its depth" : "came without depth",
                depth && (flags & 1) ? ", reversed" : "", depth && (flags & 2) ? ", upside down" : "");
    }
    return texture != NULL;
}

static void said_follow(int followed, unsigned width, unsigned height, void *context) {
    (void)context;
    fprintf(stderr, "pinguin-linux: the program %s, rendering at %ux%u\n",
            followed ? "follows the screen" : "keeps a size of its own", width, height);
}

static void *resize_for_follow(void *sizes) {
    while (__atomic_load_n(&presented, __ATOMIC_RELAXED) < 60) usleep(100000);
    int opened = pinguin_native_x11_input_open("/tmp/.X11-unix/X0");
    for (const char *size = sizes; size; size = strchr(size, ',') ? strchr(size, ',') + 1 : NULL) {
        if (size != sizes) sleep(6);
        int width = 0, height = 0;
        sscanf(size, "%dx%d", &width, &height);
        int failed = opened || pinguin_native_x11_resize(width, height);
        fprintf(stderr, "pinguin-linux: the X screen made %dx%d%s\n", width, height, failed ? ": failed" : "");
    }
    return NULL;
}

static double test_mixed(int8_t a, uint8_t b, int16_t c, uint16_t d, int32_t e, uint32_t f, int64_t g, int8_t h,
                         int16_t i, float j, double k) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + (double)f * 6 + (double)g * 7 + h * 8 + i * 9 + j * 10 + k * 11;
}

static float test_halve(float x) { return x / 2; }

// Registered when PINGUIN_TEST_HOSTCALLS is set, for tests/guest/hostcall.c.
static const pinguin_native_hostcall test_hostcalls[] = {
    {(const void *)test_mixed, "dcbhHiulchfd"},
    {(const void *)test_halve, "ff"},
};
static const char *env[256];

// Calls pinguin_fast_hostcall made from translated code, per index: {calls, counter ticks} (core/hostcall.c).
extern uint64_t pinguin_fast_hostcall_stats[4096][2];

// PINGUIN_TEST_SESSION_ACTIVITY: the counts of FEX blocks read, each distinct value with how often it came.
static struct { uint64_t value, times; } seen_blocks[8];
static uint64_t activity_reads;
static volatile bool activity_stop;
static int activity_sid;  // the first process's pid, which names its session

static void *read_activity(void *unused) {
    (void)unused;
    while (!activity_stop) {
        pinguin_session_activity activity;
        pinguin_native_session_activity(__atomic_load_n(&activity_sid, __ATOMIC_ACQUIRE), &activity);
        char report[400];
        pinguin_jit_compiler_report(report, sizeof(report));
        activity_reads++;
        for (int i = 0; i < 8; i++) {
            if (seen_blocks[i].times && seen_blocks[i].value != activity.fex_blocks) continue;
            seen_blocks[i].value = activity.fex_blocks;
            seen_blocks[i].times++;
            break;
        }
        usleep(50);
    }
    return NULL;
}

static int run(const char *const *argv) {
    pinguin_native_config cfg = {
        .root = root, .argv = argv, .envp = env, .cwd = cwd, .stdio = {0, 1, 2}, .log_fd = 2, .jit_bytes = 0,
        .x18_raw = getenv("PINGUIN_NATIVE_X18") && !strcmp(getenv("PINGUIN_NATIVE_X18"), "raw"),
    };
    pthread_t reader;
    bool reading = getenv("PINGUIN_TEST_SESSION_ACTIVITY") && !pthread_create(&reader, NULL, read_activity, NULL);
    if (reading) cfg.pid = &activity_sid;
    int status = pinguin_native_run(&cfg);
    if (reading) {
        activity_stop = true;
        pthread_join(reader, NULL);
        fprintf(stderr, "PINGUIN test: session activity read %llu times; FEX blocks", (unsigned long long)activity_reads);
        for (int i = 0; i < 8 && seen_blocks[i].times; i++)
            fprintf(stderr, " %llu x %llu", (unsigned long long)seen_blocks[i].value, (unsigned long long)seen_blocks[i].times);
        fprintf(stderr, "\n");
    }
    // For tests: how many host calls were made without leaving translated code.
    if (getenv("PINGUIN_TEST_HOSTCALLS") || getenv("PINGUIN_TEST_VK")) {
        uint64_t fast = 0;
        for (int i = 0; i < 4096; i++) fast += __atomic_load_n(&pinguin_fast_hostcall_stats[i][0], __ATOMIC_RELAXED);
        fprintf(stderr, "PINGUIN fast host calls: %llu\n", (unsigned long long)fast);
    }
    // With the periodic report too (PINGUIN_NATIVE_PROFILE): a last one covers what ran since the one before, a program
    // shorter than an interval included.
    if (getenv("PINGUIN_NATIVE_STATS") || getenv("PINGUIN_NATIVE_PROFILE")) {
        char jit[600];
        pinguin_jit_report(jit, sizeof(jit));
        if (jit[0]) fprintf(stderr, "PINGUIN %s\n", jit);
        pinguin_jit_compiler_report(jit, sizeof(jit));
        if (jit[0]) fprintf(stderr, "PINGUIN %s\n", jit);
    }
    return status;
}

static void *run_thread(void *argv) {
    run(argv);
    return NULL;
}

static int connect_guest(const char *path, int attempts) {
    for (int i = 0; i < attempts; i++) {
        int fd = pinguin_native_connect_unix(path);
        if (fd >= 0) return fd;
        usleep(100 * 1000);
    }
    return -1;
}

struct relay { int from, to; };

static void *copy(void *arg) {
    struct relay *r = arg;
    char buffer[65536];
    ssize_t n;
    while ((n = read(r->from, buffer, sizeof(buffer))) > 0)
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(r->to, buffer + off, (size_t)(n - off));
            if (w <= 0) { n = -1; break; }
            off += w;
        }
    shutdown(r->to, SHUT_WR);
    free(r);
    return NULL;
}

static void start_copy(int from, int to) {
    struct relay *r = malloc(sizeof(*r));
    pthread_t t;
    r->from = from;
    r->to = to;
    pthread_create(&t, NULL, copy, r);
    pthread_detach(t);
}

static void *export(void *arg) {
    char *spec = arg, *host = strchr(spec, '=');
    *host++ = '\0';
    int guest = connect_guest(spec, 1200);
    if (guest < 0) { fprintf(stderr, "pinguin-linux: nothing listens at %s\n", spec); return NULL; }
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", host);
    unlink(host);
    if (bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 8)) {
        perror("pinguin-linux: export");
        return NULL;
    }
    for (;;) {
        int client = accept(listener, NULL, NULL);
        if (client < 0) continue;
        if (guest < 0) guest = connect_guest(spec, 1);
        if (guest < 0) { close(client); continue; }
        start_copy(client, guest);
        start_copy(guest, dup(client));
        guest = -1;
    }
}

static void serve(int fd, void *arg) {
    int host = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", (const char *)arg);
    if (host < 0 || connect(host, (struct sockaddr *)&address, sizeof(address))) {
        perror("pinguin-linux: serve");
        if (host >= 0) close(host);
        close(fd);
        return;
    }
    start_copy(fd, host);
    start_copy(host, dup(fd));
}

int main(int argc, char **argv) {
    pinguin_host_start(argv);  // first: above 47 bits of address space, it may start pinguin-linux again
    const char *wait_unix = NULL;
    char *exports[16];
    int envc = 0, nexports = 0, i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(argv[i], "--cwd") && i + 1 < argc) cwd = argv[++i];
        else if (!strcmp(argv[i], "--env") && i + 1 < argc && envc < 250) env[envc++] = argv[++i];
        else if (!strcmp(argv[i], "--wait-unix") && i + 1 < argc) wait_unix = argv[++i];
        else if (!strcmp(argv[i], "--export-unix") && i + 1 < argc && nexports < 16 && strchr(argv[i + 1], '='))
            exports[nexports++] = argv[++i];
        else if (!strcmp(argv[i], "--serve-unix") && i + 1 < argc && strchr(argv[i + 1], '=')) {
            char *spec = argv[++i], *host = strchr(spec, '=');
            *host++ = '\0';
            if (pinguin_native_serve_unix(spec, serve, host)) { perror("pinguin-linux: --serve-unix"); return 2; }
        }
        else if (!strcmp(argv[i], "--family-probe")) return pinguin_native_family_probe(2);
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else break;
    }
    if (!root || i >= argc) {
        fprintf(stderr, "usage: pinguin-linux --root DIR [--env K=V]... [--cwd DIR] [--wait-unix PATH] "
                        "[--export-unix GUEST=HOST]... [--serve-unix GUEST=HOST]... -- PROGRAM ARGS... "
                        "[::: PROGRAM ARGS...]...\n");
        return 2;
    }
    static const char *const defaults[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                                           "HOME=/home/deck", "USER=deck", "LANG=C.UTF-8", "TERM=dumb"};
    for (size_t k = 0; k < sizeof(defaults) / sizeof(defaults[0]); k++) {
        size_t key = strchr(defaults[k], '=') - defaults[k];
        int seen = 0;
        for (int j = 0; j < envc; j++) seen |= !strncmp(env[j], defaults[k], key + 1);
        if (!seen) env[envc++] = defaults[k];
    }
    env[envc] = NULL;
    const char **programs[16];
    int nprograms = 0;
    programs[nprograms++] = (const char **)&argv[i];
    for (int j = i; j < argc && nprograms < 16; j++)
        if (!strcmp(argv[j], ":::")) {
            argv[j] = NULL;
            programs[nprograms++] = (const char **)&argv[j + 1];
        }
    static sigset_t dump_set;
    sigemptyset(&dump_set);
    sigaddset(&dump_set, SIGUSR2);
    sigaddset(&dump_set, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &dump_set, NULL);
    pthread_t dumper;
    pthread_create(&dumper, NULL, dump_on_signal, &dump_set);
    pthread_detach(dumper);
    if (getenv("PINGUIN_NATIVE_PROFILE")) {
        pthread_t reporter;
        pthread_create(&reporter, NULL, report_threads, NULL);
        pthread_detach(reporter);
    }
    if (getenv("PINGUIN_TEST_HOSTCALLS")) {
        // Both marked fast: test_halve is made from translated code, test_mixed (narrow integers) still leaves it.
        static const uint8_t test_fast[] = {1, 1};
        pinguin_native_set_hostcalls(test_hostcalls, 2);
        if (!getenv("PINGUIN_TEST_SLOW_HOSTCALLS")) pinguin_native_set_fast_hostcalls(test_fast, 2);
        if (getenv("PINGUIN_TEST_UNTIMED_HOSTCALLS")) pinguin_native_set_fast_hostcall_timing(0);
    }
    if (getenv("PINGUIN_TEST_DEVICES")) {
        pinguin_native_set_audio_sink(audio_opened, NULL);
        pinguin_native_set_rumble_sink(rumble_played, NULL);
        pthread_t mover;
        pthread_create(&mover, NULL, move_controller, NULL);
        pthread_detach(mover);
    }
    const pinguin_native_hostcall *gpu = NULL;
    size_t gpu_count = 0;
    if (getenv("PINGUIN_TEST_GL")) {
        char egl_path[4096], gles_path[4096];
        snprintf(egl_path, sizeof(egl_path), "%s/libEGL.so.1", getenv("PINGUIN_TEST_GL"));
        snprintf(gles_path, sizeof(gles_path), "%s/libGLESv2.so.2", getenv("PINGUIN_TEST_GL"));
        void *egl = dlopen(egl_path, RTLD_NOW | RTLD_LOCAL), *gles = dlopen(gles_path, RTLD_NOW | RTLD_LOCAL);
        if (!egl || !gles) {
            fprintf(stderr, "pinguin-linux: %s\n", dlerror());
        } else {
            gpu = pinguin_gl_host_table(egl, gles, &gpu_count);
        }
    }
    bool vk = false;
    if (getenv("PINGUIN_TEST_VK")) {
        void *vulkan = dlopen(getenv("PINGUIN_TEST_VK"), RTLD_NOW | RTLD_LOCAL);
        if (!vulkan) fprintf(stderr, "pinguin-linux: %s\n", dlerror());
        else gpu = pinguin_vk_host_table(vulkan, gpu, gpu_count, &gpu_count), vk = true;
    }
    if (gpu) pinguin_native_set_hostcalls(gpu, gpu_count);
    // PINGUIN_TEST_SLOW_HOSTCALLS=1: every call leaves translated code, as before the fast ones.
    if (vk && !getenv("PINGUIN_TEST_SLOW_HOSTCALLS")) pinguin_native_set_fast_hostcalls(pinguin_vk_fast_hostcalls(), gpu_count);
    if (getenv("PINGUIN_TEST_PRESENTER")) pinguin_native_set_presenter(count_frame, NULL);
    if (getenv("PINGUIN_TEST_PRESENTER") && getenv("PINGUIN_TEST_DEPTH")) pinguin_native_want_depth(1);
    if (getenv("PINGUIN_TEST_PRESENTER") && getenv("PINGUIN_TEST_FOLLOW")) {
        pinguin_native_set_follow_watcher(said_follow, NULL);
        pthread_t resizer;
        if (strcmp(getenv("PINGUIN_TEST_FOLLOW"), "watch") &&
            !pthread_create(&resizer, NULL, resize_for_follow, getenv("PINGUIN_TEST_FOLLOW")))
            pthread_detach(resizer);
    }
    // PINGUIN_TEST_DUMP_FRAME=<directory>: dumps frames shown from the GPU there from the second, as many as
    // PINGUIN_TEST_DUMP_FRAMES says (1 without it; pinguin_native_dump_frames).
    if (getenv("PINGUIN_TEST_DUMP_FRAME"))
        pinguin_native_dump_frames(getenv("PINGUIN_TEST_DUMP_FRAME"),
                                   getenv("PINGUIN_TEST_DUMP_FRAMES") ? (unsigned)atoi(getenv("PINGUIN_TEST_DUMP_FRAMES")) : 1);
    if (getenv("PINGUIN_TEST_VK_CALLS")) {
        pthread_t reporter;
        if (!pthread_create(&reporter, NULL, report_vk_calls, NULL)) pthread_detach(reporter);
    }
    if (getenv("PINGUIN_TEST_GPU_PAUSE")) {
        pinguin_native_set_gpu_paused(1);
        pthread_t resumer;
        pthread_create(&resumer, NULL, resume_gpu, (void *)(intptr_t)atoi(getenv("PINGUIN_TEST_GPU_PAUSE")));
        pthread_detach(resumer);
    }
    if (getenv("PINGUIN_TEST_PAUSE")) {
        pthread_t pauser;
        pthread_create(&pauser, NULL, test_pause, (void *)(intptr_t)atoi(getenv("PINGUIN_TEST_PAUSE")));
        pthread_detach(pauser);
    }
    for (int k = 0; k < nexports; k++) {
        pthread_t t;
        pthread_create(&t, NULL, export, exports[k]);
        pthread_detach(t);
    }
    if (nprograms == 1) {
        int status = run(programs[0]);
        if (status & 0x7f) return 128 + (status & 0x7f);
        return (status >> 8) & 0xff;
    }
    pthread_t first;
    pthread_create(&first, NULL, run_thread, programs[0]);
    if (wait_unix) {
        int probe = connect_guest(wait_unix, 1200);
        if (probe < 0) fprintf(stderr, "pinguin-linux: nothing listens at %s\n", wait_unix);
        else close(probe);
    }
    pthread_t others[16];
    for (int k = 1; k < nprograms; k++) pthread_create(&others[k], NULL, run_thread, programs[k]);
    pthread_join(first, NULL);
    return 0;
}
