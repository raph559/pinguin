// The library x87libs32 loads (tests/test_native_x86.py): built as is, none of its instructions moves an 80-bit value,
// so FEX computes its x87 in double (X87ReducedPrecisionLibraries); built with -DEIGHTY_BITS, one function loads an
// 80-bit value and the whole library keeps 80 bits; built with -DSPARSE_X87, integer code leaves x87 under the share
// of its instructions the rule needs, and it keeps 80 bits too. Freestanding: values go through memory and st(0) only.
// i386, no libc.

static const double one = 1, tiny_part = 0x1p-60, three = 3;

// (1 + 2^-60) - 1 at the precision the library computes at: 2^-60 at 80 bits, 0 in double.
void tiny(double *out) {
    __asm__ volatile("fld1\n\t"
                     "faddl %1\n\t"
                     "fsubl %2\n\t"
                     "fstpl %0\n\t"
                     : "=m"(*out)
                     : "m"(tiny_part), "m"(one));
}

// 1 + 2^-60 left in st(0), computed at the library's precision.
double one_and_a_bit(void) {
    double result;
    __asm__ volatile("fld1\n\t"
                     "faddl %1\n\t"
                     : "=t"(result)
                     : "m"(tiny_part));
    return result;
}

// One less than what `get` (another library's function) leaves in st(0), here: the value crosses into this library as
// it is held between the two.
void minus_one(double (*get)(void), double *out) {
    __asm__ volatile("call *%1\n\t"
                     "fsubl %2\n\t"
                     "fstpl %0\n\t"
                     : "=m"(*out)
                     : "S"(get), "m"(one)
                     : "eax", "ecx", "edx", "memory");
}

// A 64-bit integer moved as compilers move 64-bit atomics without SSE2: fild m64 then fistp m64.
void move64(const long long *from, long long *to) {
    __asm__ volatile("fildll %1\n\t"
                     "fistpll %0\n\t"
                     : "=m"(*to)
                     : "m"(*from));
}

// 2.75 to an integer as C casts do it (the rounding control set to chop around fistp), and as fistp rounds by default.
void casts(int *chopped, int *rounded) {
    static const double value = 2.75;
    unsigned short saved, chop;
    __asm__ volatile("fnstcw %2\n\t"
                     "movzwl %2, %%eax\n\t"
                     "orl $0xc00, %%eax\n\t"
                     "movw %%ax, %3\n\t"
                     "fldl %4\n\t"
                     "fldcw %3\n\t"
                     "fistpl %0\n\t"
                     "fldcw %2\n\t"
                     "fldl %4\n\t"
                     "fistpl %1\n\t"
                     : "=m"(*chopped), "=m"(*rounded), "=m"(saved), "=m"(chop)
                     : "m"(value)
                     : "eax");
}

// 1/3 under the rounding control "up": one ulp over the nearest double.
void third_up(double *out) {
    unsigned short saved, up;
    __asm__ volatile("fnstcw %1\n\t"
                     "movzwl %1, %%eax\n\t"
                     "andl $0xf3ff, %%eax\n\t"
                     "orl $0x800, %%eax\n\t"
                     "movw %%ax, %2\n\t"
                     "fldcw %2\n\t"
                     "fldl %3\n\t"
                     "fdivl %4\n\t"
                     "fstpl %0\n\t"
                     "fldcw %1\n\t"
                     : "=m"(*out), "=m"(saved), "=m"(up)
                     : "m"(one), "m"(three)
                     : "eax");
}

// x87 arithmetic in a loop, as a mixer does: `count` times a multiply and an add.
void work(unsigned count, double *out) {
    static const double scale = 0.999999, step = 0.25;
    __asm__ volatile("fldz\n\t"
                     "1:\n\t"
                     "fmull %2\n\t"
                     "faddl %3\n\t"
                     "decl %1\n\t"
                     "jnz 1b\n\t"
                     "fstpl %0\n\t"
                     : "=m"(*out), "+r"(count)
                     : "m"(scale), "m"(step));
}

#ifdef SPARSE_X87
// Never called: integer code that leaves x87 under 5% of the library's instructions, as in the system libraries a
// program loads beside an x87 mixer.
void integers(unsigned *p) {
    __asm__ volatile(".rept 4000\n\t"
                     "addl $1, (%0)\n\t"
                     ".endr\n\t"
                     :
                     : "r"(p)
                     : "memory");
}
#endif

#ifdef EIGHTY_BITS
// Never called: its 80-bit load keeps the library at 80 bits.
void load80(const void *p, double *out) {
    __asm__ volatile("fldt %1\n\t"
                     "fstpl %0\n\t"
                     : "=m"(*out)
                     : "m"(*(const char(*)[10])p));
}
#endif
