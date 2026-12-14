// For tests/test_native_x86.py: what handing work to a waiting thread costs under FEX, as Feral's OpenGL ring does
// with its dispatch thread. The waiter blocks in sem_wait; every 200 us the poster stamps the time, posts (a
// FUTEX_WAKE, since the waiter sleeps in the kernel) and stamps it again, for 11 s. Prints
//     semwake32: N posts in S us, sem_post P ns in all, the waiter running again after W ns in all, half within M us
// sums and not averages: the program links no 64-bit division (libgcc), without i386 headers.
struct timespec32 { long sec, nsec; };
typedef struct { int words[4]; } sem32;
extern int printf(const char *, ...);
extern int clock_gettime(int, struct timespec32 *);
extern int nanosleep(const struct timespec32 *, struct timespec32 *);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
extern int prctl(int, ...);
extern int sem_init(sem32 *, int, unsigned);
extern int sem_post(sem32 *);
extern int sem_wait(sem32 *);

// Nanoseconds in 32 bits, which wrap every 4.3 s: only differences of a few milliseconds are taken.
static unsigned now_ns(void) {
    struct timespec32 t;
    clock_gettime(1 /* CLOCK_MONOTONIC */, &t);
    return (unsigned)t.sec * 1000000000u + (unsigned)t.nsec;
}

static sem32 go;
static volatile unsigned posted_at, stop;
static unsigned long long woken_sum;
static unsigned woken_by_us[1024];  // how long the waiter took, by microsecond (the last: 1023 or more)

static void *waiter(void *arg) {
    (void)arg;
    prctl(15 /* PR_SET_NAME */, "semwaiter");
    for (;;) {
        sem_wait(&go);
        unsigned took = now_ns() - posted_at;
        if (stop) break;
        woken_sum += took;
        unsigned us = took >> 10;  // 1.024 us
        woken_by_us[us < 1023 ? us : 1023]++;
    }
    return 0;
}

int main(void) {
    sem_init(&go, 0, 0);
    unsigned long thread;
    pthread_create(&thread, 0, waiter, 0);
    const struct timespec32 gap = {0, 200000};
    unsigned long long post_sum = 0;
    unsigned posts = 0, began = now_ns(), elapsed_us = 0, last = began;
    while (elapsed_us < 11000000u) {
        nanosleep(&gap, 0);
        unsigned t0 = now_ns();
        posted_at = t0;
        sem_post(&go);
        unsigned t1 = now_ns();
        post_sum += t1 - t0;
        posts++;
        elapsed_us += (t1 - last) / 1000u;
        last = t1;
    }
    stop = 1;
    posted_at = now_ns();
    sem_post(&go);
    pthread_join(thread, 0);
    unsigned half = 0, seen = 0;
    while (half < 1023 && (seen += woken_by_us[half]) * 2 < posts) half++;
    printf("semwake32: %u posts in %u us, sem_post %llu ns in all, the waiter running again after %llu ns in all, half "
           "within %u us\n", posts, elapsed_us, post_sum, woken_sum, half + 1);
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
