// Static guest without libc: stores through a null pointer.
void _start(void) {
    *(volatile int *)0 = 1;
    for (;;) {}
}
