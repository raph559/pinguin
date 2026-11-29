// Calls a null function pointer, as a program does with a function it did not get: checks that selftest/x86crash.c
// names the caller.
#include <stdio.h>

static void (*volatile missing)(void);

__attribute__((noinline)) static void call_the_missing_function(void) {
    missing();
    puts("x86nullcall: still here");
}

int main(void) {
    puts("x86nullcall: calling a function that is not there");
    fflush(stdout);
    call_the_missing_function();
    return 0;
}
