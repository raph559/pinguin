// An ARM64 program that faults on purpose many times from several threads and checks that every register comes back
// from the signal handler as it was: x0 to x30, v0 to v31, NZCV, FPCR and FPSR. x86 programs under FEX lost vector
// registers this way (selftest/x86sigregs.c); this shows whether Pinguin itself does, without FEX.
//
// Each round loads random values, reads a page with no access, then writes a read-only page; the handler skips the
// faulting instruction, so neither changes a register.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <asm/sigcontext.h>

struct state {
    uint64_t x[31];        // at 0; x28 must hold the page to fault on, x27 the read-only one after it
    uint64_t pad0;         // at 248
    uint8_t v[32][16];     // at 256
    uint64_t nzcv;         // at 768
    uint64_t fpcr;         // at 776
    uint64_t fpsr;         // at 784
};
_Static_assert(__builtin_offsetof(struct state, v) == 256, "layout");
_Static_assert(__builtin_offsetof(struct state, nzcv) == 768, "layout");

// run_round(in = x0, out = x1)
__asm__(
    ".text\n"
    ".globl run_round\n"
    ".type run_round, %function\n"
    "run_round:\n"
    "  stp x29, x30, [sp, #-176]!\n"
    "  stp x19, x20, [sp, #16]\n  stp x21, x22, [sp, #32]\n  stp x23, x24, [sp, #48]\n"
    "  stp x25, x26, [sp, #64]\n  stp x27, x28, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n  stp d12, d13, [sp, #128]\n  stp d14, d15, [sp, #144]\n"
    "  str x1, [sp, #160]\n"
    "  ldr x2, [x0, #776]\n  msr fpcr, x2\n"
    "  ldr x2, [x0, #784]\n  msr fpsr, x2\n"
    "  ldr x2, [x0, #768]\n  msr nzcv, x2\n"
    "  ldp q0, q1, [x0, #256]\n  ldp q2, q3, [x0, #288]\n  ldp q4, q5, [x0, #320]\n  ldp q6, q7, [x0, #352]\n"
    "  ldp q8, q9, [x0, #384]\n  ldp q10, q11, [x0, #416]\n  ldp q12, q13, [x0, #448]\n  ldp q14, q15, [x0, #480]\n"
    "  ldp q16, q17, [x0, #512]\n  ldp q18, q19, [x0, #544]\n  ldp q20, q21, [x0, #576]\n  ldp q22, q23, [x0, #608]\n"
    "  ldp q24, q25, [x0, #640]\n  ldp q26, q27, [x0, #672]\n  ldp q28, q29, [x0, #704]\n  ldp q30, q31, [x0, #736]\n"
    "  ldp x2, x3, [x0, #16]\n  ldp x4, x5, [x0, #32]\n  ldp x6, x7, [x0, #48]\n  ldp x8, x9, [x0, #64]\n"
    "  ldp x10, x11, [x0, #80]\n  ldp x12, x13, [x0, #96]\n  ldp x14, x15, [x0, #112]\n  ldp x16, x17, [x0, #128]\n"
    "  ldp x18, x19, [x0, #144]\n  ldp x20, x21, [x0, #160]\n  ldp x22, x23, [x0, #176]\n  ldp x24, x25, [x0, #192]\n"
    "  ldp x26, x27, [x0, #208]\n  ldp x28, x29, [x0, #224]\n  ldr x30, [x0, #240]\n"
    "  ldr x1, [x0, #8]\n  ldr x0, [x0]\n"
    "  ldr xzr, [x28]\n"               // no access
    "  strb wzr, [x27]\n"              // read only (x27 = the page after)
    "  str x0, [sp, #168]\n"
    "  ldr x0, [sp, #160]\n"
    "  str x1, [x0, #8]\n"
    "  stp x2, x3, [x0, #16]\n  stp x4, x5, [x0, #32]\n  stp x6, x7, [x0, #48]\n  stp x8, x9, [x0, #64]\n"
    "  stp x10, x11, [x0, #80]\n  stp x12, x13, [x0, #96]\n  stp x14, x15, [x0, #112]\n  stp x16, x17, [x0, #128]\n"
    "  stp x18, x19, [x0, #144]\n  stp x20, x21, [x0, #160]\n  stp x22, x23, [x0, #176]\n  stp x24, x25, [x0, #192]\n"
    "  stp x26, x27, [x0, #208]\n  stp x28, x29, [x0, #224]\n  str x30, [x0, #240]\n"
    "  mrs x1, nzcv\n  str x1, [x0, #768]\n"
    "  mrs x1, fpcr\n  str x1, [x0, #776]\n"
    "  mrs x1, fpsr\n  str x1, [x0, #784]\n"
    "  ldr x1, [sp, #168]\n  str x1, [x0]\n"
    "  stp q0, q1, [x0, #256]\n  stp q2, q3, [x0, #288]\n  stp q4, q5, [x0, #320]\n  stp q6, q7, [x0, #352]\n"
    "  stp q8, q9, [x0, #384]\n  stp q10, q11, [x0, #416]\n  stp q12, q13, [x0, #448]\n  stp q14, q15, [x0, #480]\n"
    "  stp q16, q17, [x0, #512]\n  stp q18, q19, [x0, #544]\n  stp q20, q21, [x0, #576]\n  stp q22, q23, [x0, #608]\n"
    "  stp q24, q25, [x0, #640]\n  stp q26, q27, [x0, #672]\n  stp q28, q29, [x0, #704]\n  stp q30, q31, [x0, #736]\n"
    "  msr fpcr, xzr\n"
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n  ldp d12, d13, [sp, #128]\n  ldp d14, d15, [sp, #144]\n"
    "  ldp x19, x20, [sp, #16]\n  ldp x21, x22, [sp, #32]\n  ldp x23, x24, [sp, #48]\n"
    "  ldp x25, x26, [sp, #64]\n  ldp x27, x28, [sp, #80]\n"
    "  ldp x29, x30, [sp], #176\n"
    "  ret\n");
void run_round(const struct state *in, struct state *out);

static uint8_t *pages;
static volatile uint64_t faults;
static __thread const struct state *current;
// 0, or what the first signal frame held wrongly: 1 no vector registers, 100 + n xn, 200 + n vn, 300 FPCR, 301 NZCV.
static volatile int frame_wrong;

static void handler(int signal, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    __atomic_add_fetch(&faults, 1, __ATOMIC_RELAXED);
    // The frame must hold the registers as Linux lays them out: FEX reads its guest's vector registers from there.
    const struct state *in = current;
    if (in && !frame_wrong) {
        for (int i = 0; i < 31; i++)
            if (u->uc_mcontext.regs[i] != in->x[i]) frame_wrong = 100 + i;
        const struct _aarch64_ctx *head = (const void *)u->uc_mcontext.__reserved;
        while (head->magic && head->magic != FPSIMD_MAGIC)
            head = (const void *)((const char *)head + head->size);
        if (head->magic != FPSIMD_MAGIC) {
            frame_wrong = 1;
        } else {
            const struct fpsimd_context *fp = (const void *)head;
            for (int i = 0; i < 32; i++)
                if (memcmp(&fp->vregs[i], in->v[i], 16)) { frame_wrong = 200 + i; break; }
            if (fp->fpcr != in->fpcr) frame_wrong = 300;
        }
        if (((u->uc_mcontext.pstate ^ in->nzcv) & 0xf0000000)) frame_wrong = 301;
    }
    volatile double x = 1.0;
    for (int i = 0; i < 8; i++) x = x * 1.5 + (double)i / 3.0;
    char scratch[256];
    memset(scratch, (int)x, sizeof scratch);
    __asm__ volatile("" : : "r"(scratch) : "memory");
    u->uc_mcontext.pc += 4;
}

static uint64_t next(uint64_t *s) {
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}

static volatile int failed;

static void *worker(void *arg) {
    unsigned long id = (unsigned long)(uintptr_t)arg;
    uint64_t seed = 0x9e3779b97f4a7c15ull * (id + 1);
    int rounds = atoi(getenv("SIGREGS_ROUNDS") ? getenv("SIGREGS_ROUNDS") : "3000");
    for (int round = 0; round < rounds && !failed; round++) {
        struct state in, out;
        memset(&in, 0, sizeof in);
        for (int i = 0; i < 31; i++) in.x[i] = next(&seed);
        in.x[28] = (uint64_t)(uintptr_t)pages;
        in.x[27] = (uint64_t)(uintptr_t)(pages + 4096);
        for (int i = 0; i < 32; i++) for (int j = 0; j < 16; j += 8) {
            uint64_t v = next(&seed);
            memcpy(&in.v[i][j], &v, 8);
        }
        in.nzcv = next(&seed) & 0xf0000000;
        in.fpcr = next(&seed) & 0x03c00000;  // rounding mode, flush to zero, default NaN
        in.fpsr = 0;
        memset(&out, 0, sizeof out);
        current = &in;
        run_round(&in, &out);
        current = NULL;
        for (int i = 0; i < 31; i++)
            if (in.x[i] != out.x[i]) {
                printf("sigregs: thread %lu round %d: x%d was %#llx, came back %#llx\n", id, round, i,
                       (unsigned long long)in.x[i], (unsigned long long)out.x[i]);
                failed = 1;
            }
        for (int i = 0; i < 32; i++)
            if (memcmp(in.v[i], out.v[i], 16)) {
                uint64_t a[2], b[2];
                memcpy(a, in.v[i], 16);
                memcpy(b, out.v[i], 16);
                printf("sigregs: thread %lu round %d: v%d was %016llx%016llx, came back %016llx%016llx\n", id, round, i,
                       (unsigned long long)a[1], (unsigned long long)a[0], (unsigned long long)b[1],
                       (unsigned long long)b[0]);
                failed = 1;
            }
        if (in.nzcv != out.nzcv || in.fpcr != out.fpcr || in.fpsr != out.fpsr) {
            printf("sigregs: thread %lu round %d: nzcv/fpcr/fpsr were %#llx/%#llx/%#llx, came back %#llx/%#llx/%#llx\n",
                   id, round, (unsigned long long)in.nzcv, (unsigned long long)in.fpcr, (unsigned long long)in.fpsr,
                   (unsigned long long)out.nzcv, (unsigned long long)out.fpcr, (unsigned long long)out.fpsr);
            failed = 1;
        }
    }
    return NULL;
}

int main(void) {
    pages = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED || mprotect(pages + 4096, 4096, PROT_READ)) return 2;
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    int threads = atoi(getenv("SIGREGS_THREADS") ? getenv("SIGREGS_THREADS") : "4");
    pthread_t ids[16];
    for (int i = 0; i < threads && i < 16; i++) pthread_create(&ids[i], NULL, worker, (void *)(uintptr_t)i);
    for (int i = 0; i < threads && i < 16; i++) pthread_join(ids[i], NULL);
    printf("sigregs: %llu faults, registers %s, signal frame %s (%d)\n", (unsigned long long)faults,
           failed ? "CHANGED" : "all kept", frame_wrong ? "WRONG" : "right", frame_wrong);
    return failed || frame_wrong;
}
