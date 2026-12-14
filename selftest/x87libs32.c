// For tests/test_native_x86.py: FEX's per-library x87 precision (X87ReducedPrecisionLibraries). The program itself
// keeps 80 bits; it loads selftest/x87lib32.c built twice, as a library whose code moves no 80-bit value, which FEX
// computes in double, and with one 80-bit load, which keeps 80 bits. Prints "ok ..." or "FAIL ..." for each check, then
// how long the same x87 loop took in each:
//     x87libs32 DOUBLE-LIBRARY EIGHTY-BIT-LIBRARY
// It links to the Steam runtime's i386 libc, without i386 headers.
typedef __SIZE_TYPE__ size_t;
struct timespec32 { long sec, nsec; };
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int printf(const char *, ...);
extern int clock_gettime(int, struct timespec32 *);

struct library {
    const char *name;
    void (*tiny)(double *);
    double (*one_and_a_bit)(void);
    void (*minus_one)(double (*)(void), double *);
    void (*move64)(const long long *, long long *);
    void (*casts)(int *, int *);
    void (*third_up)(double *);
    void (*work)(unsigned, double *);
};

static int failed;
static void check(const char *what, const char *where, int ok) {
    printf("%s %s: %s\n", ok ? "ok" : "FAIL", where, what);
    failed |= !ok;
}

static unsigned long long bits(double d) {
    union { double d; unsigned long long u; } v = {d};
    return v.u;
}

static int load(const char *path, const char *name, struct library *l) {
    void *h = dlopen(path, 2 /* RTLD_NOW */);
    if (!h) return printf("x87libs32: no %s: %s\n", path, dlerror()), 0;
    l->name = name;
    l->tiny = (void (*)(double *))dlsym(h, "tiny");
    l->one_and_a_bit = (double (*)(void))dlsym(h, "one_and_a_bit");
    l->minus_one = (void (*)(double (*)(void), double *))dlsym(h, "minus_one");
    l->move64 = (void (*)(const long long *, long long *))dlsym(h, "move64");
    l->casts = (void (*)(int *, int *))dlsym(h, "casts");
    l->third_up = (void (*)(double *))dlsym(h, "third_up");
    l->work = (void (*)(unsigned, double *))dlsym(h, "work");
    return l->tiny && l->one_and_a_bit && l->minus_one && l->move64 && l->casts && l->third_up && l->work;
}

static unsigned now_ms(void) {
    struct timespec32 t;
    clock_gettime(1 /* CLOCK_MONOTONIC */, &t);
    return (unsigned)t.sec * 1000u + (unsigned)t.nsec / 1000000u;
}

int main(int argc, char **argv) {
    struct library d, e;
    if (argc < 3 || !load(argv[1], "the double library", &d) || !load(argv[2], "the 80-bit library", &e)) return 2;
    struct library *both[2] = {&d, &e};
    for (int i = 0; i < 2; i++) {
        struct library *l = both[i];
        double r = -1;
        l->tiny(&r);
        check(i ? "(1 + 2^-60) - 1 is 2^-60" : "(1 + 2^-60) - 1 is 0", l->name, i ? r == 0x1p-60 : r == 0);
        const long long value = (long long)0xfedcba9876543210ull;
        long long moved = 0;
        l->move64(&value, &moved);
        check("fild m64 and fistp m64 move 0xfedcba9876543210 whole", l->name, moved == value);
        int chopped = 0, rounded = 0;
        l->casts(&chopped, &rounded);
        check("2.75 is 2 chopped and 3 rounded", l->name, chopped == 2 && rounded == 3);
        l->third_up(&r);
        check("1/3 rounded up is 0x3fd5555555555556", l->name, bits(r) == 0x3fd5555555555556ull);
    }
    // A value crossing between the libraries in st(0): it keeps 80 bits only from the 80-bit one into itself.
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 2; k++) {
            double r = -1;
            both[i]->minus_one(both[k]->one_and_a_bit, &r);
            char where[96];
            const char *names[2] = {"double", "80-bit"};
            int at = 0;
            for (const char *s = names[k]; *s;) where[at++] = *s++;
            for (const char *s = " into "; *s;) where[at++] = *s++;
            for (const char *s = names[i]; *s;) where[at++] = *s++;
            where[at] = 0;
            int whole = i == 1 && k == 1;
            check(whole ? "1 + 2^-60 less 1 is 2^-60" : "1 + 2^-60 less 1 is 0", where, whole ? r == 0x1p-60 : r == 0);
        }
    unsigned took[2];
    for (int i = 0; i < 2; i++) {
        double r;
        unsigned began = now_ms();
        both[i]->work(2000000, &r);
        took[i] = now_ms() - began;
    }
    printf("x87libs32: the loop took %u ms in double, %u ms at 80 bits\n", took[0], took[1]);
    printf("x87libs32: %s\n", failed ? "FAIL" : "ok");
    return failed;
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
