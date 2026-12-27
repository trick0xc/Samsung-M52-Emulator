@ AArch32 half of the cpu-modes test kernel, entered at A32_ENTRY in user mode by
@ cpu-modes-a64.S. It starts in ARM state, switches to Thumb, and leaves through SVC, an
@ undefined instruction, a branch to an address without RAM and a timer interrupt, each handled
@ at EL1.

    .syntax unified
    .arch   armv7-a
    .fpu    neon
    .equ    DATA32, 0x64003800
    .equ    NO_RAM, 0x08000000

    .text
    .global a32_entry
    .arm
a32_entry:
    add     r0, r0, r1              @ 0x100 + 0x101
    mrc     p15, 0, r2, c13, c0, 3  @ TPIDRURO, set by EL1
    vadd.i32 d4, d2, d3             @ {1, 2} + {3, 4}
    ldr     r3, =DATA32
    ldr     r4, [r3]                @ written by EL1 before the ERET
    str     r0, [r3, #4]
    adr     r12, thumb_part
    orr     r12, r12, #1
    bx      r12
    .ltorg

    .thumb
    .thumb_func
thumb_part:
    movs    r5, #77
    adds    r6, r5, r0
    svc     #0x42                   @ EL1 records the registers and returns 1000 in r0
    adds    r7, r0, #1
    udf     #0                      @ EL1 steps over it
    ldr     r1, =NO_RAM + 1
    bx      r1                      @ instruction abort: nothing to fetch there
    b       .
    .ltorg

    .org    0x200
    .thumb
    .thumb_func
recover:                            @ A32_RECOVER: EL1 resumes here after the abort
    ldr     r3, =DATA32
1:  ldr     r2, [r3, #8]            @ set by the timer interrupt handler
    cmp     r2, #0
    beq     1b
    movw    r8, #5000
2:  svc     #0x44                   @ a long run of system calls, as busy userspace makes
    subs    r8, r8, #1
    bne     2b
    adds    r6, r6, #1
    svc     #0x43                   @ done
    b       .
    .ltorg
