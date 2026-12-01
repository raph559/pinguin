// Static guest without libc: calls through a null function pointer, as a library tearing down does when a hook was
// never set. Linux kills it with SIGSEGV at pc 0; nothing else may be harmed.
void _start(void) {
    void (*volatile fn)(void) = 0;
    fn();
    for (;;) {}
}
