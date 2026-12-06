#define HOSTCALL_SYMBOL pinguin_hostcall_invoke
// void pinguin_hostcall_invoke(const void *fn, const struct pinguin_call_frame *frame, uint64_t ret[2])
// Frame layout: x[8] at 0, d[8] at 64, stack[256] at 128, stack_bytes at 384.
    .text
    .p2align 2
    .globl HOSTCALL_SYMBOL
HOSTCALL_SYMBOL:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]
    mov x19, x2
    mov x16, x0
    mov x17, x1
    ldr x9, [x17, #384]
    add x9, x9, #15
    and x9, x9, #~15
    sub sp, sp, x9
    mov x10, #0
1:  cmp x10, x9
    b.ge 2f
    add x11, x17, #128
    ldr x12, [x11, x10]
    str x12, [sp, x10]
    add x10, x10, #8
    b 1b
2:  ldp d0, d1, [x17, #64]
    ldp d2, d3, [x17, #80]
    ldp d4, d5, [x17, #96]
    ldp d6, d7, [x17, #112]
    ldp x0, x1, [x17, #0]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    blr x16
    str x0, [x19]
    str d0, [x19, #8]
    mov sp, x29
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
    .section .note.GNU-stack,"",%progbits
