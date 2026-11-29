// An x86-64 library preloaded into PC programs, so that one that dies says where: FEX gives no x86 backtrace. On a
// fatal signal it writes the faulting instruction, the address, the return address on top of the stack (the caller of
// a call to address 0) and the stack's callers, each as module+offset, then lets the signal kill the program as
// before. A program that installs its own handlers for these signals replaces this one.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

// Not async-signal-safe, which does not matter for a program that is about to die.
static void place(const char *what, uintptr_t at) {
    Dl_info info;
    if (at && dladdr((void *)at, &info) && info.dli_fname) {
        const char *slash = strrchr(info.dli_fname, '/');
        dprintf(2, "x86 crash: %s 0x%lx = %s+0x%lx%s%s\n", what, (unsigned long)at,
                slash ? slash + 1 : info.dli_fname, (unsigned long)(at - (uintptr_t)info.dli_fbase),
                info.dli_sname ? " " : "", info.dli_sname ? info.dli_sname : "");
    } else {
        dprintf(2, "x86 crash: %s 0x%lx, in no module\n", what, (unsigned long)at);
    }
}

// Whether the bytes before `at` are a call instruction, in one of its usual forms.
static int after_a_call(const uint8_t *at) {
    return at[-5] == 0xe8 || (at[-2] == 0xff && (at[-1] & 0xf8) == 0xd0) || (at[-6] == 0xff && at[-5] == 0x15) ||
           (at[-3] == 0xff && (at[-2] & 0xf8) == 0x50) || (at[-6] == 0xff && (at[-5] & 0xf8) == 0x90);
}

// Return addresses on the stack, for callers backtrace() cannot reach: after a call to address 0, or without unwind
// tables. Some may be left over from earlier calls.
static void scan(const uintptr_t *sp) {
    int shown = 0;
    for (int i = 0; i < 512 && shown < 12; i++) {
        uintptr_t value = sp[i];
        Dl_info info;
        if (value < 4096 || !dladdr((void *)value, &info) || value - 16 < (uintptr_t)info.dli_fbase) continue;
        if (!after_a_call((const uint8_t *)value)) continue;
        place("on the stack", value);
        shown++;
    }
}

static void crashed(int signal_number, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    uintptr_t pc = (uintptr_t)u->uc_mcontext.gregs[REG_RIP], sp = (uintptr_t)u->uc_mcontext.gregs[REG_RSP];
    dprintf(2, "x86 crash: signal %d in process %d, address %p\n", signal_number, (int)getpid(), info->si_addr);
    place("at", pc);
    void *frames[24];
    int count = backtrace(frames, 24);
    for (int i = 0; i < count; i++) place("frame", (uintptr_t)frames[i]);
    // A stack overflow leaves nothing to read at sp.
    if (signal_number != SIGSEGV || (uintptr_t)info->si_addr - (sp - 4096) >= 8192) {
        place("top of stack", *(const uintptr_t *)sp);
        scan((const uintptr_t *)sp);
    }
    signal(signal_number, SIG_DFL);
    // A fault happens again on return and kills; a sent signal (abort) has to be sent again.
    if (info->si_code <= 0) raise(signal_number);
}

__attribute__((constructor)) static void install(void) {
    static char stack[64 * 1024];
    stack_t alternate = {.ss_sp = stack, .ss_size = sizeof(stack)};
    sigaltstack(&alternate, NULL);
    struct sigaction action = {.sa_sigaction = crashed, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    static const int fatal[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
    for (size_t i = 0; i < sizeof(fatal) / sizeof(fatal[0]); i++) sigaction(fatal[i], &action, NULL);
    // backtrace() loads its unwinder on first use, which a handler should not have to.
    void *frame[1];
    backtrace(frame, 1);
}
