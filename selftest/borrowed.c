// A fault in an instruction that uses x18 must leave every other register alone. The translator runs such an
// instruction with two registers borrowed (iOS keeps x18 to itself), and a fault inside it once left them holding its
// values: Java, which faults on purpose all the time, then crashed at random in its own compiled code.
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <ucontext.h>

static uint8_t *page;
static volatile int faults;
static uint64_t seen[31], seen_sp;

static void opened(int signal, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    for (int i = 0; i < 31; i++) seen[i] = u->uc_mcontext.regs[i];
    seen_sp = u->uc_mcontext.sp;
    faults++;
    mprotect(page, 4096, PROT_READ | PROT_WRITE);
}

static int expect(const char *what, int ok) {
    printf("borrowed: %s: %s\n", what, ok ? "yes" : "NO");
    return !ok;
}

static const uint64_t VALUES[7] = {0x909, 0xa0a, 0xb0b, 0xc0c, 0xd0d, 0xe0e, 0xf0f};

int main(void) {
    page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return 2;
    struct sigaction action = {.sa_sigaction = opened, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    uint64_t after[8] = {0};
    __asm__ volatile(
        "ldp x9, x10, [%[values]]\n"
        "ldp x11, x12, [%[values], #16]\n"
        "ldp x13, x14, [%[values], #32]\n"
        "ldr x15, [%[values], #48]\n"
        "mov x18, %[page]\n"
        "ldr x0, [x18]\n"
        "stp x9, x10, [%[after]]\n"
        "stp x11, x12, [%[after], #16]\n"
        "stp x13, x14, [%[after], #32]\n"
        "stp x15, x18, [%[after], #48]\n"
        :
        : [values] "r"(VALUES), [after] "r"(after), [page] "r"(page)
        : "x0", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x18", "memory");
    int handler_saw = faults == 1 && seen[18] == (uint64_t)page;
    for (int i = 0; i < 7; i++) handler_saw &= seen[9 + i] == VALUES[i];
    int kept = after[7] == (uint64_t)page;
    for (int i = 0; i < 7; i++) kept &= after[i] == VALUES[i];
    int failed = expect("the handler sees the registers as they were", handler_saw);
    failed |= expect("they are still so after it returns", kept);
    return failed;
}
