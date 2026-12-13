// A 32-bit program that generates thousands of x86 functions of its own and runs them, so that FEX compiles a lot:
// before it forks, then in each of its fork children and in itself after the forks, while they take turns with the
// memory (family mode, tests/test_native_x86.py). Each process times its rounds over its functions: the first compiles
// them, the next find them compiled unless FEX had to drop its code. Arguments: children (1), functions (3000), rounds
// (4). Each must get the sums of its own functions.
static int call(int nr, int a, int b, int c) {
    int r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b), "d"(c) : "memory");
    return r;
}

static void say(const char *s) {
    int n = 0;
    while (s[n]) n++;
    call(4, 1, (int)s, n);
}

static void done(int status) {
    call(1, status, 0, 0);
    for (;;) {}
}

static char *text(char *at, const char *s) {
    while (*s) *at++ = *s++;
    return at;
}

static char *number(char *at, unsigned v) {
    char digits[12];
    int n = 0;
    do digits[n++] = (char)('0' + v % 10); while (v /= 10);
    while (n) *at++ = digits[--n];
    return at;
}

static unsigned parse(const char *s, unsigned fallback) {
    if (!s) return fallback;
    unsigned v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (unsigned)(*s++ - '0');
    return v ? v : fallback;
}

static unsigned now_ms(void) {
    struct { int sec, nsec; } t;
    call(265, 1, (int)&t, 0);  // clock_gettime(CLOCK_MONOTONIC)
    return (unsigned)t.sec * 1000u + (unsigned)t.nsec / 1000000u;
}

enum { ADDS = 32, STRIDE = 176 };  // xor eax, eax; 32 x add eax, imm32; ret: 163 bytes, 16-aligned

typedef unsigned (*fn)(void);

static unsigned char *region_for(unsigned functions) {
    int args[] = {0, (int)(functions * STRIDE + 4096), 7, 0x22, -1, 0};  // rwx, private anonymous
    int r = call(90, (int)args, 0, 0);
    if ((unsigned)r >= (unsigned)-4095) done(2);
    return (unsigned char *)r;
}

// Writes the functions of batch `seed`; returns the sum of the sums they give.
static unsigned generate(unsigned char *code, unsigned functions, unsigned seed) {
    unsigned all = 0;
    for (unsigned k = 0; k < functions; k++) {
        unsigned char *at = code + k * STRIDE;
        *at++ = 0x31, *at++ = 0xc0;  // xor eax, eax
        unsigned sum = 0;
        for (unsigned m = 0; m < ADDS; m++) {
            unsigned imm = (seed * 2654435761u) ^ (k * ADDS + m) * 40503u;
            *at++ = 0x05;  // add eax, imm32
            *at++ = (unsigned char)imm, *at++ = (unsigned char)(imm >> 8);
            *at++ = (unsigned char)(imm >> 16), *at++ = (unsigned char)(imm >> 24);
            sum += imm;
        }
        *at = 0xc3;  // ret
        all += sum;
    }
    return all;
}

static unsigned run(unsigned char *code, unsigned functions) {
    unsigned all = 0;
    for (unsigned k = 0; k < functions; k++) all += ((fn)(unsigned long)(code + k * STRIDE))();
    return all;
}

static void work(int who, unsigned functions, unsigned rounds, unsigned seed) {
    unsigned char *code = region_for(functions);
    unsigned want = generate(code, functions, seed);
    char line[160];
    char *at = text(line, "codefork32: process ");
    at = number(at, (unsigned)who);
    at = text(at, " rounds, ms:");
    for (unsigned r = 0; r < rounds; r++) {
        unsigned t0 = now_ms();
        if (run(code, functions) != want) {
            at = number(text(at, " wrong sums at round "), r);
            *at++ = '\n';
            *at = 0;
            say(line);
            done(3);
        }
        at = number(text(at, " "), now_ms() - t0);
    }
    *at++ = '\n';
    *at = 0;
    say(line);
}

__asm__(".globl _start\n_start:\n  mov %esp, %eax\n  and $-16, %esp\n  sub $12, %esp\n  push %eax\n  call start_c\n");

void start_c(unsigned *sp) {
    char **argv = (char **)(sp + 1);
    unsigned argc = sp[0];
    unsigned children = parse(argc > 1 ? argv[1] : 0, 1), functions = parse(argc > 2 ? argv[2] : 0, 3000);
    unsigned rounds = parse(argc > 3 ? argv[3] : 0, 4);
    if (children > 8) children = 8;
    work(0, functions, 1, 1000);  // compiled before the forks: the buffer the children take over
    int pid[8];
    for (unsigned k = 0; k < children; k++) {
        pid[k] = call(2, 0, 0, 0);
        if (pid[k] < 0) done(4);
        if (!pid[k]) {
            work((int)k + 1, functions, rounds, k + 1);
            done(0);
        }
    }
    work(0, functions, rounds, 100);
    int bad = 0;
    for (unsigned k = 0; k < children; k++) {
        int status = -1;
        if (call(7, pid[k], (int)&status, 0) != pid[k] || status) bad = 1;
    }
    say(bad ? "codefork32: failed\n" : "codefork32: ok\n");
    done(bad);
}
