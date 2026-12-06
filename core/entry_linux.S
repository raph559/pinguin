// Entry to and exit from translated guest code, Linux backend: TPIDR_EL0 holds the guest context
// pointer while guest code runs, and the host's thread pointer is saved in the context.
#include "ctx_layout.h"

    .arch_extension lse  // stadd (pinguin_fast_hostcall's counters)
    .text
    .p2align 4
    .globl pinguin_enter
    .type pinguin_enter, %function
// uint32_t pinguin_enter(pinguin_ctx *ctx, void *rx_entry)
pinguin_enter:
    stp x29, x30, [sp, #-160]!
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x2, sp
    str x2, [x0, #CTX_HOST_SP]
    str x1, [x0, #CTX_ENTRY]
    mrs x2, tpidr_el0
    str x2, [x0, #CTX_HOST_TPIDR]
    msr tpidr_el0, x0
    // Translated block entries load guest x16/x17 from the context; the guest stack is never touched.
    ldr x2, [x0, #CTX_SP]
    mov sp, x2
    ldr x2, [x0, #CTX_NZCV]
    msr nzcv, x2
    ldr w2, [x0, #CTX_FPCR]
    msr fpcr, x2
    ldr w2, [x0, #CTX_FPSR]
    msr fpsr, x2
    add x2, x0, #CTX_V
    ldp q0, q1, [x2, #0]
    ldp q2, q3, [x2, #32]
    ldp q4, q5, [x2, #64]
    ldp q6, q7, [x2, #96]
    ldp q8, q9, [x2, #128]
    ldp q10, q11, [x2, #160]
    ldp q12, q13, [x2, #192]
    ldp q14, q15, [x2, #224]
    ldp q16, q17, [x2, #256]
    ldp q18, q19, [x2, #288]
    ldp q20, q21, [x2, #320]
    ldp q22, q23, [x2, #352]
    ldp q24, q25, [x2, #384]
    ldp q26, q27, [x2, #416]
    ldp q28, q29, [x2, #448]
    ldp q30, q31, [x2, #480]
    adrp x2, pinguin_x18_raw
    ldr w2, [x2, :lo12:pinguin_x18_raw]
    cbz w2, 1f
    ldr x18, [x0, #CTX_X18]
1:
    ldp x2, x3, [x0, #16]
    ldp x4, x5, [x0, #32]
    ldp x6, x7, [x0, #48]
    ldp x8, x9, [x0, #64]
    ldp x10, x11, [x0, #80]
    ldp x12, x13, [x0, #96]
    ldp x14, x15, [x0, #112]
    ldp x19, x20, [x0, #152]
    ldp x21, x22, [x0, #168]
    ldp x23, x24, [x0, #184]
    ldp x25, x26, [x0, #200]
    ldp x27, x28, [x0, #216]
    ldp x29, x30, [x0, #232]
    // Every block entry finds the context in x16 (its prologue reloads guest x16/x17 from there).
    ldr x1, [x0, #8]
    ldr x17, [x0, #CTX_ENTRY]
    mov x16, x0
    ldr x0, [x0, #0]
    br x17
    .size pinguin_enter, . - pinguin_enter

    .p2align 4
    .globl pinguin_native_resume
    .type pinguin_native_resume, %function
// uint32_t pinguin_native_resume(pinguin_ctx *ctx, void *trampoline_rx): FEX's code at ctx->pc, run as it is (core/jitpool.c),
// with every register the context holds. With a per-thread trampoline (x1 != 0), restores sp, nzcv and x2-x30 here and
// jumps to the trampoline (ldr x1, [x0,#8]; ldr x0, [x0,#0]; b target) with zero host signals. Without one (x1 == 0),
// falls back to the intentional fault at pinguin_native_resume_trap.
pinguin_native_resume:
    stp x29, x30, [sp, #-160]!
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x2, sp
    str x2, [x0, #CTX_HOST_SP]
    mrs x2, tpidr_el0
    str x2, [x0, #CTX_HOST_TPIDR]
    msr tpidr_el0, x0
    ldr w2, [x0, #CTX_FPCR]
    msr fpcr, x2
    ldr w2, [x0, #CTX_FPSR]
    msr fpsr, x2
    add x2, x0, #CTX_V
    ldp q0, q1, [x2, #0]
    ldp q2, q3, [x2, #32]
    ldp q4, q5, [x2, #64]
    ldp q6, q7, [x2, #96]
    ldp q8, q9, [x2, #128]
    ldp q10, q11, [x2, #160]
    ldp q12, q13, [x2, #192]
    ldp q14, q15, [x2, #224]
    ldp q16, q17, [x2, #256]
    ldp q18, q19, [x2, #288]
    ldp q20, q21, [x2, #320]
    ldp q22, q23, [x2, #352]
    ldp q24, q25, [x2, #384]
    ldp q26, q27, [x2, #416]
    ldp q28, q29, [x2, #448]
    ldp q30, q31, [x2, #480]
    cbz x1, 2f
    ldr x2, [x0, #CTX_SP]
    mov sp, x2
    ldr x2, [x0, #CTX_NZCV]
    msr nzcv, x2
    adrp x2, pinguin_x18_raw
    ldr w2, [x2, :lo12:pinguin_x18_raw]
    cbz w2, 1f
    ldr x18, [x0, #CTX_X18]
1:
    ldp x2, x3, [x0, #16]
    ldp x4, x5, [x0, #32]
    ldp x6, x7, [x0, #48]
    ldp x8, x9, [x0, #64]
    ldp x10, x11, [x0, #80]
    ldp x12, x13, [x0, #96]
    ldp x14, x15, [x0, #112]
    ldp x16, x17, [x0, #128]
    ldp x19, x20, [x0, #152]
    ldp x21, x22, [x0, #168]
    ldp x23, x24, [x0, #184]
    ldp x25, x26, [x0, #200]
    ldp x27, x28, [x0, #216]
    ldp x29, x30, [x0, #232]
    br x1
2:
    mov x1, x0
    mov x0, #0
    .globl pinguin_native_resume_trap
pinguin_native_resume_trap:
    ldr x0, [x0]
    brk #0

    .p2align 4
    .globl pinguin_common_exit
    .type pinguin_common_exit, %function
// Reached from an exit stub or pinguin_lookup: x16 is the context, which already holds guest x16/x17 and the exit
// record; for a record whose pc is ~0 (a lookup miss) the context's pc is the guest target. The guest stack
// may be misaligned, so nothing here uses it.
pinguin_common_exit:
    stp x0, x1, [x16, #0]
    mov x0, x16
    stp x2, x3, [x0, #16]
    stp x4, x5, [x0, #32]
    stp x6, x7, [x0, #48]
    stp x8, x9, [x0, #64]
    stp x10, x11, [x0, #80]
    stp x12, x13, [x0, #96]
    stp x14, x15, [x0, #112]
    adrp x2, pinguin_x18_raw
    ldr w2, [x2, :lo12:pinguin_x18_raw]
    cbz w2, 1f
    str x18, [x0, #CTX_X18]
1:
    stp x19, x20, [x0, #152]
    stp x21, x22, [x0, #168]
    stp x23, x24, [x0, #184]
    stp x25, x26, [x0, #200]
    stp x27, x28, [x0, #216]
    stp x29, x30, [x0, #232]
    mov x2, sp
    str x2, [x0, #CTX_SP]
    ldr x16, [x0, #CTX_EXIT_REC]
    ldr x17, [x0, #CTX_PC]
pinguin_saved_x0_sp:
    mrs x2, nzcv
    str x2, [x0, #CTX_NZCV]
    mrs x2, fpcr
    str w2, [x0, #CTX_FPCR]
    mrs x2, fpsr
    str w2, [x0, #CTX_FPSR]
    add x2, x0, #CTX_V
    stp q0, q1, [x2, #0]
    stp q2, q3, [x2, #32]
    stp q4, q5, [x2, #64]
    stp q6, q7, [x2, #96]
    stp q8, q9, [x2, #128]
    stp q10, q11, [x2, #160]
    stp q12, q13, [x2, #192]
    stp q14, q15, [x2, #224]
    stp q16, q17, [x2, #256]
    stp q18, q19, [x2, #288]
    stp q20, q21, [x2, #320]
    stp q22, q23, [x2, #352]
    stp q24, q25, [x2, #384]
    stp q26, q27, [x2, #416]
    stp q28, q29, [x2, #448]
    stp q30, q31, [x2, #480]
    ldr x2, [x16, #REC_REASON]
    str w2, [x0, #CTX_EXIT_REASON]
    ldr x3, [x16, #REC_PC]
    cmn x3, #1
    csel x3, x17, x3, eq
    str x3, [x0, #CTX_PC]
    str x16, [x0, #CTX_EXIT_REC]
    ldr x2, [x0, #CTX_HOST_TPIDR]
    msr tpidr_el0, x2
    ldr x2, [x0, #CTX_HOST_SP]
    mov sp, x2
    ldr w0, [x0, #CTX_EXIT_REASON]
    ldp x19, x20, [sp, #16]
    ldp x21, x22, [sp, #32]
    ldp x23, x24, [sp, #48]
    ldp x25, x26, [sp, #64]
    ldp x27, x28, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    ldp x29, x30, [sp], #160
    ret
    .size pinguin_common_exit, . - pinguin_common_exit

    .p2align 4
    .globl pinguin_fault_exit
// Reached from the fault handler, which leaves the guest stack alone: it may be misaligned. x0 is the
// context, which already holds guest x0, x1, x16, x17 and sp; x16 points to the exit record.
pinguin_fault_exit:
    stp x2, x3, [x0, #16]
    stp x4, x5, [x0, #32]
    stp x6, x7, [x0, #48]
    stp x8, x9, [x0, #64]
    stp x10, x11, [x0, #80]
    stp x12, x13, [x0, #96]
    stp x14, x15, [x0, #112]
    adrp x2, pinguin_x18_raw
    ldr w2, [x2, :lo12:pinguin_x18_raw]
    cbz w2, 2f
    str x18, [x0, #CTX_X18]
2:
    stp x19, x20, [x0, #152]
    stp x21, x22, [x0, #168]
    stp x23, x24, [x0, #184]
    stp x25, x26, [x0, #200]
    stp x27, x28, [x0, #216]
    stp x29, x30, [x0, #232]
    b pinguin_saved_x0_sp

    .p2align 4
    .globl pinguin_lookup
    .type pinguin_lookup, %function
// Indirect branch: x16 is the context, which holds guest x16/x17 and, as its pc, the guest target. A hit enters
// the block's prologue, which reloads x16/x17.
pinguin_lookup:
    stp x0, x1, [x16, #0]
    ldr x17, [x16, #CTX_PC]
    adrp x0, pinguin_lookup_table
    add x0, x0, :lo12:pinguin_lookup_table
    // Slot (((pc ^ pc >> 20) >> 2) & 0xfffff), as lookup_slot() in translate.c computes it.
    eor x1, x17, x17, lsr #20
    ubfx x1, x1, #2, #20
    add x0, x0, x1, lsl #4
    ldp x1, x0, [x0]
    eor x1, x1, x17
    cbnz x1, 1f
    // An empty slot is {0, 0}: a jump to guest address 0 (a call through a null pointer) matches its pc and must
    // not enter host address 0, which ended the whole app; the miss path gives the guest its SIGSEGV.
    cbz x0, 1f
    // A thread asked to leave translated code takes the miss path.
    ldr w1, [x16, #CTX_EXIT_REQUEST]
    cbnz w1, 1f
    mov x17, x0
    ldp x0, x1, [x16, #0]
    br x17
1:
    ldp x0, x1, [x16, #0]
    adrp x17, pinguin_lookup_miss_rec
    add x17, x17, :lo12:pinguin_lookup_miss_rec
    str x17, [x16, #CTX_EXIT_REC]
    b pinguin_common_exit
    .size pinguin_lookup, . - pinguin_lookup

    .p2align 4
    .globl pinguin_lookup_ret
    .type pinguin_lookup_ret, %function
// A guest ret: as pinguin_lookup, but it enters with a ret. The slot of a return address holds the landing after the host bl
// of its call (emit_call in translate.c), which the host's return predictor expects; one indirect branch shared by
// every return was mispredicted most of the time.
pinguin_lookup_ret:
    stp x0, x1, [x16, #0]
    ldr x17, [x16, #CTX_PC]
    adrp x0, pinguin_lookup_table
    add x0, x0, :lo12:pinguin_lookup_table
    eor x1, x17, x17, lsr #20
    ubfx x1, x1, #2, #20
    add x0, x0, x1, lsl #4
    ldp x1, x0, [x0]
    eor x1, x1, x17
    cbnz x1, 1f
    cbz x0, 1f
    ldr w1, [x16, #CTX_EXIT_REQUEST]
    cbnz w1, 1f
    mov x17, x0
    ldp x0, x1, [x16, #0]
    ret x17
1:
    ldp x0, x1, [x16, #0]
    adrp x17, pinguin_lookup_miss_rec
    add x17, x17, :lo12:pinguin_lookup_miss_rec
    str x17, [x16, #CTX_EXIT_REC]
    b pinguin_common_exit
    .size pinguin_lookup_ret, . - pinguin_lookup_ret

    .p2align 4
    .globl pinguin_fast_hostcall
    .type pinguin_fast_hostcall, %function
// A host call from a generated guest stub (`mov x8, #0x4d44; svc #0`), made from translated code (emit_fast_hostcall
// in translate.c) when the host marked it fast (pinguin_native_set_fast_hostcalls): x16 is the context, which holds guest
// x16 (the call's index) and x17; the arguments are in x0-x7 and d0-d7 as the guest left them. It runs on the host's
// stack with the host's thread pointer (TPIDR_EL0 holds the context in guest code) and x18 kept, and returns
// w17 = 0, the result in x0 or d0, x16 still the context. Any other call returns w17 = 1 and changes nothing else: the
// block then exits to the dispatcher as for any svc. With timing enabled each call is counted with its elapsed ticks.
pinguin_fast_hostcall:
    ldr x17, [x16, #CTX_X16]
    adrp x9, pinguin_hostcall_count
    ldr x9, [x9, :lo12:pinguin_hostcall_count]
    cmp x17, x9
    b.hs 1f
    adrp x9, pinguin_hostcall_fast
    ldr x9, [x9, :lo12:pinguin_hostcall_fast]
    cbz x9, 1f
    ldrb w10, [x9, x17]
    cbz w10, 1f
    adrp x9, pinguin_hostcall_table
    ldr x9, [x9, :lo12:pinguin_hostcall_table]
    lsl x10, x17, #4
    ldr x9, [x9, x10]
    cbz x9, 1f
    mov x10, sp
    ldr x11, [x16, #CTX_HOST_SP]
    sub x11, x11, #48
    mov sp, x11
    stp x10, x30, [sp]
    stp x16, x17, [sp, #16]
    adrp x11, pinguin_fast_hostcall_timing
    ldrb w11, [x11, :lo12:pinguin_fast_hostcall_timing]
    cbz w11, .Lfast_untimed
    mrs x10, cntvct_el0
    stp x10, x18, [sp, #32]
    ldr x10, [x16, #CTX_HOST_TPIDR]
    msr tpidr_el0, x10
    blr x9
    ldp x16, x17, [sp, #16]
    msr tpidr_el0, x16
    ldp x11, x18, [sp, #32]
    mrs x10, cntvct_el0
    sub x10, x10, x11
    adrp x11, pinguin_fast_hostcall_stats
    add x11, x11, :lo12:pinguin_fast_hostcall_stats
    add x11, x11, x17, lsl #4
    mov x12, #1
    stadd x12, [x11]
    add x11, x11, #8
    stadd x10, [x11]
.Lfast_restore:
    ldp x10, x30, [sp]
    mov sp, x10
    mov w17, #0
    ret
.Lfast_untimed:
    str x18, [sp, #40]
    ldr x10, [x16, #CTX_HOST_TPIDR]
    msr tpidr_el0, x10
    blr x9
    ldr x16, [sp, #16]
    msr tpidr_el0, x16
    ldr x18, [sp, #40]
    b .Lfast_restore
1:
    mov w17, #1
    ret
    .size pinguin_fast_hostcall, . - pinguin_fast_hostcall

    .p2align 4
    .globl pinguin_lookup_br
    .type pinguin_lookup_br, %function
// A guest br or blr: as pinguin_lookup, but FEX's code run as it is (a slot whose entry is the guest pc itself) is not jumped to
// from here, where x16/x17 hold the context and the target: FEX keeps x86 registers in x16/x17 when its code (in
// memory of its own, translated) jumps to its dispatcher or calls its routines. It and every miss leave through
// pinguin_lookup_exact_rec, and the loop enters with every register as the guest left it.
pinguin_lookup_br:
    stp x0, x1, [x16, #0]
    ldr x17, [x16, #CTX_PC]
    adrp x0, pinguin_lookup_table
    add x0, x0, :lo12:pinguin_lookup_table
    eor x1, x17, x17, lsr #20
    ubfx x1, x1, #2, #20
    add x0, x0, x1, lsl #4
    ldp x1, x0, [x0]
    eor x1, x1, x17
    cbnz x1, 1f
    cbz x0, 1f
    eor x1, x0, x17
    cbz x1, 1f
    ldr w1, [x16, #CTX_EXIT_REQUEST]
    cbnz w1, 1f
    mov x17, x0
    ldp x0, x1, [x16, #0]
    br x17
1:
    ldp x0, x1, [x16, #0]
    adrp x17, pinguin_lookup_exact_rec
    add x17, x17, :lo12:pinguin_lookup_exact_rec
    str x17, [x16, #CTX_EXIT_REC]
    b pinguin_common_exit
    .size pinguin_lookup_br, . - pinguin_lookup_br

    .section .note.GNU-stack, "", %progbits
