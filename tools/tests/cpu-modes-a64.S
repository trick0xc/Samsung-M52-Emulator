// A64 half of the cpu-modes test kernel (tools/test-cpu-modes.py). Booted with --samsung-rkp on
// the interpreter, it checks that the kernel starts at EL1 and that HVC reaches the host's PSCI
// and RKP services, then runs cpu-modes-a32.S in AArch32 user mode and records every exception it
// takes from there, and finally checks that HVC and SMC are undefined in AArch64 user mode.
// Results go to RESULTS; the checker reads them from a RAM dump.
//
// Handlers use x15-x28 only: AArch32 code sees x0-x14 as r0-r14, so those must survive an
// exception unless the handler means to change them.

    .equ RAM_BASE,      0x64000000
    .equ A32_ENTRY,     RAM_BASE + 0x2000
    .equ A32_RECOVER,   A32_ENTRY + 0x200
    .equ RESULTS,       RAM_BASE + 0x3000
    .equ DATA32,        RESULTS + 0x800
    .equ GICD_BASE,     0x17100000
    .equ GICR_BASE,     0x17180000
    .equ GICR_SGI,      0x10000
    .equ TIMER_PPI,     27
    .equ TIMER_TICKS,   20000

    // Result offsets, shared with tools/test-cpu-modes.py.
    .equ R_CURRENT_EL,  0x000
    .equ R_HVC_PSCI,    0x008
    .equ R_SMC_PSCI,    0x010
    .equ R_HVC_RKP,     0x018
    .equ R_SVC_ESR,     0x020
    .equ R_SVC_ELR,     0x028
    .equ R_SVC_SPSR,    0x030
    .equ R_SVC_REGS,    0x040
    .equ R_SVC_D4,      0x0b8
    .equ R_UDF_ESR,     0x0c0
    .equ R_UDF_ELR,     0x0c8
    .equ R_UDF_SPSR,    0x0d0
    .equ R_IABT_ESR,    0x0d8
    .equ R_IABT_FAR,    0x0e0
    .equ R_IABT_ELR,    0x0e8
    .equ R_IABT_SPSR,   0x0f0
    .equ R_IRQ_ID,      0x100
    .equ R_IRQ_ELR,     0x108
    .equ R_IRQ_SPSR,    0x110
    .equ R_END_ESR,     0x118
    .equ R_END_REGS,    0x120
    .equ R_SVC_COUNT,   0x160
    .equ R_EL0_HVC_ESR, 0x168
    .equ R_EL0_HVC_ELR, 0x170
    .equ R_EL0_SMC_ESR, 0x178
    .equ R_EL0_SMC_ELR, 0x180
    .equ R_BAD_ESR,     0x1e0
    .equ R_BAD_ELR,     0x1e8
    .equ R_DONE,        0x1f8
    .equ DONE_MARKER,   0x600d

    .text
    .global _head
_head:
    b       start
    .word   0
    .quad   0                       // text_offset
    .quad   0x10000                 // image_size
    .quad   0xa                     // little endian, 4K pages, anywhere in RAM
    .quad   0, 0, 0
    .ascii  "ARM\x64"
    .word   0

start:
    ldr     x28, =RESULTS
    mov     x27, #0                 // undefined exceptions seen from AArch64 EL0
    mrs     x15, CurrentEL
    str     x15, [x28, #R_CURRENT_EL]

    // PSCI_VERSION over HVC and over SMC must agree.
    movz    w0, #0x8400, lsl #16
    hvc     #0
    str     x0, [x28, #R_HVC_PSCI]
    movz    w0, #0x8400, lsl #16
    smc     #0
    str     x0, [x28, #R_SMC_PSCI]

    // RKP_START without kernel data: the host's RKP model answers -EINVAL.
    movz    x0, #0xc001
    movk    x0, #0xc300, lsl #16
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    hvc     #0
    str     x0, [x28, #R_HVC_RKP]

    adr     x15, vectors
    msr     vbar_el1, x15
    mov     x15, #(3 << 20)         // CPACR_EL1.FPEN: no FP traps at EL0
    msr     cpacr_el1, x15
    ldr     x15, =0x5a5a1234
    msr     tpidrro_el0, x15
    ldr     x15, =DATA32
    ldr     w16, =0xcafef00d
    str     w16, [x15]
    str     wzr, [x15, #8]
    isb

    // The virtual timer interrupt, to be taken while AArch32 code runs.
    ldr     x15, =GICD_BASE
    mov     w16, #0x12              // ARE | EnableGrp1
    str     w16, [x15]
    ldr     x15, =GICR_BASE
    ldr     w16, [x15, #0x14]       // GICR_WAKER: wake the redistributor
    bic     w16, w16, #2
    str     w16, [x15, #0x14]
    add     x15, x15, #GICR_SGI
    mov     w16, #(1 << TIMER_PPI)
    str     w16, [x15, #0x80]       // GICR_IGROUPR0: group 1
    mov     w17, #0x80
    strb    w17, [x15, #(0x400 + TIMER_PPI)]
    str     w16, [x15, #0x100]      // GICR_ISENABLER0
    // ICC_SRE_EL1.SRE reads as 1 here, so, like Linux, leave it alone.
    mov     x15, #0xff
    msr     s3_0_c4_c6_0, x15       // ICC_PMR_EL1
    mov     x15, #1
    msr     s3_0_c12_c12_7, x15     // ICC_IGRPEN1_EL1
    isb
    mov     x15, #TIMER_TICKS
    msr     cntv_tval_el0, x15
    mov     x15, #1
    msr     cntv_ctl_el0, x15

    // r0-r14 = 0x100 + n. The top halves must not reach AArch32 or come back from it.
    movz    x0,  #0x100
    movz    x1,  #0x101
    movz    x2,  #0x102
    movz    x3,  #0x103
    movz    x4,  #0x104
    movz    x5,  #0x105
    movz    x6,  #0x106
    movz    x7,  #0x107
    movz    x8,  #0x108
    movz    x9,  #0x109
    movz    x10, #0x10a
    movz    x11, #0x10b
    movz    x12, #0x10c
    movz    x13, #0x10d
    movz    x14, #0x10e
    movk    x0,  #0xdead, lsl #48
    movk    x1,  #0xdead, lsl #48
    movk    x7,  #0xdead, lsl #48
    movk    x14, #0xdead, lsl #48

    // V1 = D2:D3 for the AArch32 NEON add: {1, 2} and {3, 4}.
    ldr     x15, =0x0000000200000001
    fmov    d1, x15
    ldr     x15, =0x0000000400000003
    mov     v1.d[1], x15

    mov     x15, #0x10              // AArch32 user mode, ARM state, interrupts unmasked
    msr     spsr_el1, x15
    ldr     x15, =A32_ENTRY
    msr     elr_el1, x15
    eret

a32_sync:
    mrs     x20, esr_el1
    mrs     x21, elr_el1
    mrs     x22, spsr_el1
    lsr     x23, x20, #26
    cmp     x23, #0x11
    b.eq    a32_svc
    cmp     x23, #0x00
    b.eq    a32_undefined
    cmp     x23, #0x20
    b.eq    a32_instruction_abort
    b       unexpected

a32_svc:
    and     x24, x20, #0xffff
    cmp     x24, #0x44
    b.eq    a32_counted_call
    cmp     x24, #0x42
    b.ne    a32_finish
    str     x20, [x28, #R_SVC_ESR]
    str     x21, [x28, #R_SVC_ELR]
    str     x22, [x28, #R_SVC_SPSR]
    add     x25, x28, #R_SVC_REGS
    stp     x0, x1, [x25, #0x00]
    stp     x2, x3, [x25, #0x10]
    stp     x4, x5, [x25, #0x20]
    stp     x6, x7, [x25, #0x30]
    stp     x8, x9, [x25, #0x40]
    stp     x10, x11, [x25, #0x50]
    stp     x12, x13, [x25, #0x60]
    str     x14, [x25, #0x70]
    fmov    x26, d2                 // AArch32 D4
    str     x26, [x28, #R_SVC_D4]
    mov     x0, #1000               // the call's result, in r0
    eret

a32_counted_call:                   // thousands of these in a row are no fault loop
    ldr     x25, [x28, #R_SVC_COUNT]
    add     x25, x25, #1
    str     x25, [x28, #R_SVC_COUNT]
    eret

a32_finish:
    str     x20, [x28, #R_END_ESR]
    add     x25, x28, #R_END_REGS
    stp     x0, x1, [x25, #0x00]
    stp     x2, x3, [x25, #0x10]
    stp     x4, x5, [x25, #0x20]
    stp     x6, x7, [x25, #0x30]
    msr     spsr_el1, xzr           // on to AArch64 EL0
    adr     x25, el0_code
    msr     elr_el1, x25
    eret

el0_code:                           // AArch64 user mode: HVC and SMC are undefined here
    hvc     #0
    smc     #0
    svc     #0

el0_sync:
    mrs     x20, esr_el1
    mrs     x21, elr_el1
    lsr     x23, x20, #26
    cmp     x23, #0x15
    b.eq    el0_done
    cbnz    x23, unexpected
    cbnz    x27, 1f
    str     x20, [x28, #R_EL0_HVC_ESR]
    str     x21, [x28, #R_EL0_HVC_ELR]
    b       2f
1:  str     x20, [x28, #R_EL0_SMC_ESR]
    str     x21, [x28, #R_EL0_SMC_ELR]
2:  add     x27, x27, #1
    add     x21, x21, #4
    msr     elr_el1, x21
    eret

el0_done:
    mov     x26, #DONE_MARKER
    str     x26, [x28, #R_DONE]
    hlt     #0

a32_undefined:
    str     x20, [x28, #R_UDF_ESR]
    str     x21, [x28, #R_UDF_ELR]
    str     x22, [x28, #R_UDF_SPSR]
    add     x21, x21, #2            // step over the 16-bit Thumb UDF
    msr     elr_el1, x21
    eret

a32_instruction_abort:
    str     x20, [x28, #R_IABT_ESR]
    mrs     x26, far_el1
    str     x26, [x28, #R_IABT_FAR]
    str     x21, [x28, #R_IABT_ELR]
    str     x22, [x28, #R_IABT_SPSR]
    ldr     x21, =A32_RECOVER       // resume in Thumb state
    msr     elr_el1, x21
    orr     x22, x22, #0x20
    msr     spsr_el1, x22
    eret

a32_irq:
    mrs     x20, s3_0_c12_c12_0     // ICC_IAR1_EL1
    str     x20, [x28, #R_IRQ_ID]
    mrs     x21, elr_el1
    str     x21, [x28, #R_IRQ_ELR]
    mrs     x22, spsr_el1
    str     x22, [x28, #R_IRQ_SPSR]
    msr     cntv_ctl_el0, xzr
    msr     s3_0_c12_c12_1, x20     // ICC_EOIR1_EL1
    ldr     x23, =DATA32
    mov     w24, #1
    str     w24, [x23, #8]          // the flag the AArch32 code waits for
    eret

unexpected:
    mrs     x20, esr_el1
    str     x20, [x28, #R_BAD_ESR]
    mrs     x21, elr_el1
    str     x21, [x28, #R_BAD_ELR]
    hlt     #1

    .ltorg

    .macro  vector label
    .balign 0x80
    b       \label
    .endm

    .balign 2048
vectors:
    vector  unexpected              // current EL, SP0
    vector  unexpected
    vector  unexpected
    vector  unexpected
    vector  unexpected              // current EL, SPx
    vector  unexpected
    vector  unexpected
    vector  unexpected
    vector  el0_sync                // lower EL, AArch64
    vector  unexpected
    vector  unexpected
    vector  unexpected
    vector  a32_sync                // lower EL, AArch32
    vector  a32_irq
    vector  unexpected
    vector  unexpected
