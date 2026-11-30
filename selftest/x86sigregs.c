// An x86-64 program that faults on purpose many times from several threads and checks that every register comes
// back from the signal handler as it was: the general registers, the vector registers, the flags and MXCSR. Java
// faults like this all the time (safepoint polls, its serialization page), and under FEX under Pinguin its memory got
// corrupted at random: a register changed by a fault on the way through either one would do that.
//
// Each round loads random values, reads a page with no access (3-byte `mov (%r15), %rax`), then writes a read-only
// page (7-byte `mov %al, 4096(%r15)`); the handler skips the faulting instruction, so neither changes a register.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

struct state {
    uint64_t gpr[16];       // rax rbx rcx rdx rsi rdi rbp r8..r15 in this order: see the offsets below
    uint8_t xmm[16][16];    // at 128
    uint64_t flags;         // at 384
    uint32_t mxcsr, pad;    // at 392
};
_Static_assert(__builtin_offsetof(struct state, xmm) == 128, "layout");
_Static_assert(__builtin_offsetof(struct state, flags) == 384, "layout");
_Static_assert(__builtin_offsetof(struct state, mxcsr) == 392, "layout");

// run_round(in, out): rdi = in, rsi = out. The general registers in `in` are, in order, rax rbx rcx rdx rsi rdi rbp
// r8 r9 r10 r11 r12 r13 r14 r15; r15 must hold the page to fault on.
__asm__(
    ".text\n"
    ".globl run_round\n"
    "run_round:\n"
    "  push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
    "  push %rsi\n"                       // out, at (%rsp)
    "  ldmxcsr 392(%rdi)\n"
    "  movdqu 128(%rdi), %xmm0\n  movdqu 144(%rdi), %xmm1\n  movdqu 160(%rdi), %xmm2\n  movdqu 176(%rdi), %xmm3\n"
    "  movdqu 192(%rdi), %xmm4\n  movdqu 208(%rdi), %xmm5\n  movdqu 224(%rdi), %xmm6\n  movdqu 240(%rdi), %xmm7\n"
    "  movdqu 256(%rdi), %xmm8\n  movdqu 272(%rdi), %xmm9\n  movdqu 288(%rdi), %xmm10\n movdqu 304(%rdi), %xmm11\n"
    "  movdqu 320(%rdi), %xmm12\n movdqu 336(%rdi), %xmm13\n movdqu 352(%rdi), %xmm14\n movdqu 368(%rdi), %xmm15\n"
    "  pushq 384(%rdi)\n popfq\n"
    "  mov 0(%rdi), %rax\n  mov 8(%rdi), %rbx\n  mov 16(%rdi), %rcx\n  mov 24(%rdi), %rdx\n"
    "  mov 32(%rdi), %rsi\n  mov 48(%rdi), %rbp\n  mov 56(%rdi), %r8\n  mov 64(%rdi), %r9\n"
    "  mov 72(%rdi), %r10\n  mov 80(%rdi), %r11\n  mov 88(%rdi), %r12\n  mov 96(%rdi), %r13\n"
    "  mov 104(%rdi), %r14\n  mov 112(%rdi), %r15\n  mov 40(%rdi), %rdi\n"
    "  .byte 0x49, 0x8b, 0x07\n"                         // mov (%r15), %rax: no access
    "  .byte 0x41, 0x88, 0x87, 0x00, 0x10, 0x00, 0x00\n" // mov %al, 4096(%r15): read only
    "  pushfq\n"
    "  xchg %rax, 8(%rsp)\n"              // rax = out; the saved out slot now holds rax
    "  mov %rbx, 8(%rax)\n  mov %rcx, 16(%rax)\n  mov %rdx, 24(%rax)\n  mov %rsi, 32(%rax)\n"
    "  mov %rdi, 40(%rax)\n  mov %rbp, 48(%rax)\n  mov %r8, 56(%rax)\n  mov %r9, 64(%rax)\n"
    "  mov %r10, 72(%rax)\n  mov %r11, 80(%rax)\n  mov %r12, 88(%rax)\n  mov %r13, 96(%rax)\n"
    "  mov %r14, 104(%rax)\n  mov %r15, 112(%rax)\n"
    "  pop %rbx\n  mov %rbx, 384(%rax)\n"
    "  pop %rbx\n  mov %rbx, 0(%rax)\n"
    "  stmxcsr 392(%rax)\n"
    "  movdqu %xmm0, 128(%rax)\n  movdqu %xmm1, 144(%rax)\n  movdqu %xmm2, 160(%rax)\n  movdqu %xmm3, 176(%rax)\n"
    "  movdqu %xmm4, 192(%rax)\n  movdqu %xmm5, 208(%rax)\n  movdqu %xmm6, 224(%rax)\n  movdqu %xmm7, 240(%rax)\n"
    "  movdqu %xmm8, 256(%rax)\n  movdqu %xmm9, 272(%rax)\n  movdqu %xmm10, 288(%rax)\n movdqu %xmm11, 304(%rax)\n"
    "  movdqu %xmm12, 320(%rax)\n movdqu %xmm13, 336(%rax)\n movdqu %xmm14, 352(%rax)\n movdqu %xmm15, 368(%rax)\n"
    "  pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
    "  ret\n");
void run_round(const struct state *in, struct state *out);

static uint8_t *pages;
static int no_faults;
static volatile uint64_t faults;
static const char *const NAMES[16] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8", "r9", "r10", "r11",
                                       "r12", "r13", "r14", "r15", "?"};

static void handler(int signal, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    uint8_t *at = info->si_addr;
    __atomic_add_fetch(&faults, 1, __ATOMIC_RELAXED);
    // Use the vector unit and the flags in the handler, as Java's does.
    volatile double x = 1.0;
    for (int i = 0; i < 8; i++) x = x * 1.5 + (double)i / 3.0;
    char scratch[256];
    memset(scratch, (int)x, sizeof scratch);
    __asm__ volatile("" : : "r"(scratch) : "memory");
    u->uc_mcontext.gregs[REG_RIP] += at == pages ? 3 : 7;
}

static uint64_t next(uint64_t *s) {
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

static volatile int failed;

static void *worker(void *arg) {
    uint64_t seed = 0x9e3779b97f4a7c15ull * ((uintptr_t)arg + 1);
    int rounds = atoi(getenv("SIGREGS_ROUNDS") ? getenv("SIGREGS_ROUNDS") : "3000");
    for (int round = 0; round < rounds && !failed; round++) {
        struct state in, out;
        for (int i = 0; i < 16; i++) in.gpr[i] = next(&seed);
        in.gpr[14] = (uint64_t)(uintptr_t)pages;  // r15
        for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j += 8) {
            uint64_t v = next(&seed);
            memcpy(&in.xmm[i][j], &v, 8);
        }
        // CF PF AF ZF SF OF at random, the reserved bit 1 set, IF as the process has it.
        in.flags = (next(&seed) & 0x8d5) | 0x202;
        // Exceptions masked, rounding mode and flush-to-zero at random.
        in.mxcsr = 0x1f80 | (uint32_t)(next(&seed) & 0x6000) | (uint32_t)(next(&seed) & 0x8000);
        in.pad = 0;
        memset(&out, 0, sizeof out);
        run_round(&in, &out);
        // Without faults the read runs: rax then holds the zeroed page's first word.
        if (no_faults) in.gpr[0] = 0;
        for (int i = 0; i < 15; i++)
            if (in.gpr[i] != out.gpr[i]) {
                printf("x86sigregs: thread %lu round %d: %s was %#llx, came back %#llx\n", (unsigned long)(uintptr_t)arg,
                       round, NAMES[i], (unsigned long long)in.gpr[i], (unsigned long long)out.gpr[i]);
                failed = 1;
            }
        for (int i = 0; i < 16; i++)
            if (memcmp(in.xmm[i], out.xmm[i], 16)) {
                uint64_t a[2], b[2];
                memcpy(a, in.xmm[i], 16);
                memcpy(b, out.xmm[i], 16);
                printf("x86sigregs: thread %lu round %d: xmm%d was %016llx%016llx, came back %016llx%016llx\n",
                       (unsigned long)(uintptr_t)arg, round, i, (unsigned long long)a[1], (unsigned long long)a[0],
                       (unsigned long long)b[1], (unsigned long long)b[0]);
                failed = 1;
            }
        if ((in.flags & 0x8d5) != (out.flags & 0x8d5)) {
            printf("x86sigregs: thread %lu round %d: flags were %#llx, came back %#llx\n", (unsigned long)(uintptr_t)arg,
                   round, (unsigned long long)in.flags, (unsigned long long)out.flags);
            failed = 1;
        }
        if ((in.mxcsr & 0xffc0) != (out.mxcsr & 0xffc0)) {
            printf("x86sigregs: thread %lu round %d: mxcsr was %#x, came back %#x\n", (unsigned long)(uintptr_t)arg, round,
                   in.mxcsr, out.mxcsr);
            failed = 1;
        }
    }
    return NULL;
}

int main(void) {
    // SIGREGS_NOFAULT=1: both pages readable and writable, so nothing faults (separates the signal path from the rest).
    no_faults = getenv("SIGREGS_NOFAULT") != NULL;
    pages = mmap(NULL, 8192, no_faults ? PROT_READ | PROT_WRITE : PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED || (!no_faults && mprotect(pages + 4096, 4096, PROT_READ))) return 2;
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    int threads = atoi(getenv("SIGREGS_THREADS") ? getenv("SIGREGS_THREADS") : "4");
    pthread_t ids[16];
    for (int i = 0; i < threads && i < 16; i++) pthread_create(&ids[i], NULL, worker, (void *)(uintptr_t)i);
    for (int i = 0; i < threads && i < 16; i++) pthread_join(ids[i], NULL);
    printf("x86sigregs: %llu faults, registers %s\n", (unsigned long long)faults, failed ? "CHANGED" : "all kept");
    return failed;
}
