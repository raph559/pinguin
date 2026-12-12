// Asks the layer for the file and offset of one of its own code addresses (the private system call 0x4d46(7), which
// Pinguin's FEX uses to name the host library of a fault outside its own code), and prints the answer.
static long call(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

void _start(void) {
    char name[256];
    long here;
    __asm__ volatile("adr %0, ." : "=r"(here));
    long r = call(0x4d46, 7, here, (long)name);
    if (r) {
        call(64, 1, (long)"describe: refused\n", 18);
        call(94, 1, 0, 0);
    }
    long n = 0;
    while (n < 255 && name[n]) n++;
    name[n] = '\n';
    call(64, 1, (long)name, n + 1);
    // An address in no file, and a name buffer the program cannot write, are refused.
    char other[256];
    long none = call(0x4d46, 7, 8, (long)other), fault = call(0x4d46, 7, here, 16);
    call(64, 1, none == -2 && fault == -14 ? (long)"describe: refusals ok\n" : (long)"describe: wrong refusals\n",
         none == -2 && fault == -14 ? 22 : 25);
    call(94, 0, 0, 0);
    for (;;) {}
}
