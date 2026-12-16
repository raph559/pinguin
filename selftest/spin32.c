// For tests/test_native_x86.py: x86 spin waits on PAUSE, which FEX turns into a wait once a spin has gone on for a
// while (SpinPause). Results must not change, only timing. Three cases, one line each:
//     spin32 handoff: two threads hand a turn back and forth with `pause; cmpl; jne`: N round trips, ns each
//     spin32 ring: Feral's GL ring wait, `pause; mov %edx,%eax; xchg %al,(%esi)` until a worker clears the byte with
//                  mov and mfence after sleeping: wall and this thread's CPU time
//     spin32 ring entered past its pause: the same wait entered past its PAUSE, `jmp 2f; 1: pause; 2: mov %edx,%eax;
//                  xchg; test; jne 1b`, which FEX decodes with the PAUSE in a block of its own
//     spin32 ring as Tomb Raider's binary has it: its whole function (TombRaider 0x95cde20-0x95cde8d), the claim, the
//                  sem_post call, the slot count and the jump over 9 bytes of padding to the spin, instruction for
//                  instruction, on a structure with its offsets
//     spin32 timed: a spin whose watched memory never changes, ended by the clock: how long 5 ms took
// then "spin32: ok" or "spin32: FAIL ...", and stays 2.5 s more. It links to the Steam runtime's i386 libc, without i386 headers.
struct timespec32 { long sec, nsec; };
typedef struct { int words[4]; } sem32;
extern int printf(const char *, ...);
extern int clock_gettime(int, struct timespec32 *);
extern int nanosleep(const struct timespec32 *, struct timespec32 *);
extern int pthread_create(unsigned long *, const void *, void *(*)(void *), void *);
extern int pthread_join(unsigned long, void **);
extern int sem_init(sem32 *, int, unsigned);
extern int sem_post(sem32 *);
extern int sem_wait(sem32 *);

enum { ROUND_TRIPS = 20000, RING_WAITS = 40, RING_SLEEP_US = 2000 };

// Microseconds, in 32 bits: the program links no 64-bit division (libgcc).
static unsigned now_us(int clock) {
    struct timespec32 t;
    clock_gettime(clock, &t);
    return (unsigned)t.sec * 1000000u + (unsigned)t.nsec / 1000u;
}

// The turn the two threads hand back and forth.
static volatile int turn;

static void wait_turn(int want) {
    __asm__ volatile("1: pause\n\t"
                     "cmpl %1, %0\n\t"
                     "jne 1b\n\t"
                     :
                     : "m"(turn), "r"(want)
                     : "memory", "cc");
}

static void *other_side(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUND_TRIPS; i++) {
        wait_turn(1);
        turn = 0;
    }
    return 0;
}

// Feral's ring: the byte the waiter sets with xchg and the worker clears, and what each job hands back.
static volatile unsigned char busy;
static volatile int handed;
static sem32 go;

// The byte and the semaphore of one ring, for its worker.
struct ring_of { volatile unsigned char *busy; sem32 *go; };

static void *ring_worker(void *arg) {
    struct ring_of *ring = arg;
    const struct timespec32 pause_for = {0, RING_SLEEP_US * 1000};
    for (int k = 0; k < RING_WAITS; k++) {
        sem_wait(ring->go);
        nanosleep(&pause_for, 0);
        handed = k * 7 + 1;
        __asm__ volatile("movb $0, (%0)\n\t"
                         "mfence\n\t"
                         :
                         : "r"(ring->busy)
                         : "memory");
    }
    return 0;
}

// The structure Tomb Raider's ring function reads, at the offsets of its displacements: the slot count, the semaphore
// its GL thread waits on, and the byte that thread clears once a call that returns something has run.
static struct {
    char before[0x902bfc];
    int next;                     // 0x902bfc
    char gap[0x902c1c - 0x902c00];
    sem32 go;                     // 0x902c1c
    volatile unsigned char busy;  // 0x902c2c
} game;

// TombRaider 0x95cde20-0x95cde8d with the ring in eax, as the game calls it: claim the byte, post the semaphore, count
// the slot, then jump over the padding into the spin, which pauses only between tries. ring_game_pc stands for its
// __x86.get_pc_thunk.bx.
__asm__(".text\n"
        "ring_game_wait:\n"
        "  push %edi\n"
        "  mov %eax, %edi\n"
        "  push %esi\n"
        "  lea 0x902c2c(%eax), %esi\n"
        "  push %ebx\n"
        "  mov 0x902bfc(%eax), %eax\n"
        "  call ring_game_pc\n"
        "  add $0xe36a42, %ebx\n"
        "  shl $0x7, %eax\n"
        "  mov %esi, 0x4(%edi,%eax,1)\n"
        "  mov $0x1, %eax\n"
        "  xchg %al, (%esi)\n"
        "  lea 0x902c1c(%edi), %eax\n"
        "  sub $0xc, %esp\n"
        "  push %eax\n"
        "  call sem_post\n"
        "  mov 0x902bfc(%edi), %eax\n"
        "  add $0x10, %esp\n"
        "  mov $0x1, %edx\n"
        "  add $0x1, %eax\n"
        "  and $0x1fff, %eax\n"
        "  mov %eax, 0x902bfc(%edi)\n"
        "  jmp 2f\n"
        "  .byte 0x89, 0xf6, 0x8d, 0xbc, 0x27, 0x00, 0x00, 0x00, 0x00\n"
        "1: pause\n"
        "2: mov %edx, %eax\n"
        "  xchg %al, (%esi)\n"
        "  test %al, %al\n"
        "  jne 1b\n"
        "  pop %ebx\n"
        "  pop %esi\n"
        "  pop %edi\n"
        "  ret\n"
        "ring_game_pc:\n"
        "  mov (%esp), %ebx\n"
        "  ret\n");

static void ring_game(void) {
    void *ring = &game;
    __asm__ volatile("call ring_game_wait" : "+a"(ring) : : "ecx", "edx", "memory", "cc");
}

static void ring_wait(void) {
    __asm__ volatile("movl $1, %%eax\n\t"
                     "xchgb %%al, %0\n\t"
                     :
                     : "m"(busy)
                     : "eax", "memory");
}

static void ring_spin(void) {
    __asm__ volatile("movl $1, %%edx\n\t"
                     "1: pause\n\t"
                     "movl %%edx, %%eax\n\t"
                     "xchgb %%al, %0\n\t"
                     "testb %%al, %%al\n\t"
                     "jne 1b\n\t"
                     :
                     : "m"(busy)
                     : "eax", "edx", "memory", "cc");
}

// Tomb Raider's binary tries the byte first and pauses only between tries: the loop is entered past its PAUSE.
static void ring_spin_entered(void) {
    __asm__ volatile("movl $1, %%edx\n\t"
                     "jmp 2f\n\t"
                     "1: pause\n\t"
                     "2: movl %%edx, %%eax\n\t"
                     "xchgb %%al, %0\n\t"
                     "testb %%al, %%al\n\t"
                     "jne 1b\n\t"
                     :
                     : "m"(busy)
                     : "eax", "edx", "memory", "cc");
}

// Read right after each PAUSE and never written: the spin ends by the clock alone.
static volatile int never_written;

int main(void) {
    int failed = 0;

    unsigned long thread;
    pthread_create(&thread, 0, other_side, 0);
    unsigned began = now_us(1);
    for (int i = 0; i < ROUND_TRIPS; i++) {
        turn = 1;
        wait_turn(0);
    }
    unsigned took = now_us(1) - began;
    pthread_join(thread, 0);
    printf("spin32 handoff: %d round trips in %u us, %u ns each\n", ROUND_TRIPS, took, took / (ROUND_TRIPS / 1000));

    sem_init(&go, 0, 0);
    sem_init(&game.go, 0, 0);
    for (int kind = 0; kind < 3; kind++) {
        struct ring_of ring = {kind == 2 ? &game.busy : &busy, kind == 2 ? &game.go : &go};
        pthread_create(&thread, 0, ring_worker, &ring);
        unsigned wall = now_us(1), cpu = now_us(3);  // CLOCK_MONOTONIC, CLOCK_THREAD_CPUTIME_ID
        int right = 0;
        for (int k = 0; k < RING_WAITS; k++) {
            if (kind == 2) {
                ring_game();
            } else {
                ring_wait();
                sem_post(&go);
                if (kind) ring_spin_entered();
                else ring_spin();
            }
            right += handed == k * 7 + 1;
        }
        wall = now_us(1) - wall;
        cpu = now_us(3) - cpu;
        pthread_join(thread, 0);
        const char *which = kind == 2 ? "ring as Tomb Raider's binary has it" : kind ? "ring entered past its pause" : "ring";
        printf("spin32 %s: %d waits of %d us: wall %u ms, this thread's CPU %u ms, %d handed right\n", which,
               RING_WAITS, RING_SLEEP_US, wall / 1000, cpu / 1000, right);
        if (right != RING_WAITS) failed = printf("spin32: FAIL the %s handed %d of %d right\n", which, right, RING_WAITS);
    }

    began = now_us(1);
    do {
        __asm__ volatile("pause\n\t"
                         "cmpl $1, %0\n\t"
                         :
                         : "m"(never_written)
                         : "memory", "cc");
    } while (now_us(1) - began < 5000);
    took = now_us(1) - began;
    printf("spin32 timed: a 5 ms spin on the clock took %u us\n", took);

    printf("spin32: %s\n", failed ? "FAIL" : "ok");
    // Alive a while longer, for the host's report to read what FEX counted of the spins (once a second in the test).
    const struct timespec32 linger = {2, 500000000};
    nanosleep(&linger, 0);
    return failed != 0;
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
