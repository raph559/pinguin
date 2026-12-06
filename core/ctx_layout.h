#pragma once
// Byte offsets into pinguin_ctx, shared by C (checked with static asserts) and the entry assembly.
#define CTX_X 0
#define CTX_X16 128
#define CTX_X18 144
#define CTX_SP 248
#define CTX_PC 256
#define CTX_NZCV 264
#define CTX_TPIDR 272
#define CTX_ENTRY 280
#define CTX_V 288
#define CTX_FPCR 800
#define CTX_FPSR 804
#define CTX_EXIT_REASON 808
#define CTX_TERMINATE 812
#define CTX_EXIT_REC 816
#define CTX_HOST_SP 824
#define CTX_HOST_TPIDR 832
#define CTX_TMP_S 840
#define CTX_TMP_C 848
#define CTX_THREAD 856
#define CTX_EXIT_REQUEST 864
#define CTX_RUNNING 868
#define CTX_CACHE_GEN 872
#define CTX_SIZE 880

// Exit record written next to each exit stub: [0] handler, [8] reason, [16] guest pc, [24] patch site (rx),
// [32] guest pc of the block that owns the stub.
#define REC_HANDLER 0
#define REC_REASON 8
#define REC_PC 16
#define REC_PATCH 24
#define REC_SOURCE 32
#define REC_SIZE 40

#define PINGUIN_EXIT_SYSCALL 1
#define PINGUIN_EXIT_LOOKUP 2
#define PINGUIN_EXIT_UNDEFINED 3
#define PINGUIN_EXIT_SIGNAL_CHECK 4
#define PINGUIN_EXIT_SYSREG 5
#define PINGUIN_EXIT_FAULT 6
#define PINGUIN_EXIT_BAD_PC 7
#define PINGUIN_EXIT_STALE 8  // a block that checks its guest code found it changed
#define PINGUIN_EXIT_ICACHE 9  // ic ivau: the guest wrote code at a cache line (pinguin_proc_trusts_ic)
#define PINGUIN_EXIT_NATIVE 10  // left FEX's code run as it is with every register saved: asked to, or it jumped out
