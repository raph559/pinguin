// Static guest without libc: points sp at unmapped memory, then faults. The layer must end this process with
// SIGSEGV without touching the guest stack itself (an iOS fault on a misaligned sp took the whole app down).
void _start(void) {
    __asm__ volatile(
        "mov x9, #0x1008\n"  // unmapped and not 16-byte aligned
        "mov sp, x9\n"
        "mov x10, #0\n"
        "ldr x11, [x10]\n"
        : : : "x9", "x10", "x11", "memory");
    for (;;) {}
}
