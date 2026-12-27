@ SPDX-License-Identifier: GPL-2.0-or-later
@ Startup for the CPU tests: stack, VFP on, main(), semihosting exit.
    .syntax unified
    .arm
    .section .text.start
    .global _start
_start:
    ldr sp, =0x20800000
    mrc p15, 0, r0, c1, c0, 2
    orr r0, r0, #(0xf << 20)
    mcr p15, 0, r0, c1, c0, 2
    isb
    mov r0, #0x40000000
    vmsr fpexc, r0
    bl main
    mov r1, #0x20000
    add r1, r1, #0x26          @ ADP_Stopped_ApplicationExit
    mov r0, #0x18
    svc 0x123456
1:  b 1b

    .global semi_write0
semi_write0:                   @ r0 = string
    mov r1, r0
    mov r0, #0x04
    svc 0x123456
    bx lr

    .global arm_asm_tests
@ void arm_asm_tests(uint32_t *out): v6/v7 instructions in ARM state
arm_asm_tests:
    push {r4-r8, lr}
    ldr r1, =0x12345678
    movw r2, #0xbeef
    movt r2, #0xdead
    str r2, [r0], #4
    ubfx r3, r1, #4, #12
    str r3, [r0], #4
    sbfx r3, r2, #8, #9
    str r3, [r0], #4
    mov r3, r1
    bfi r3, r2, #8, #12
    str r3, [r0], #4
    bfc r3, #0, #20
    str r3, [r0], #4
    rbit r3, r1
    str r3, [r0], #4
    rev16 r3, r1
    str r3, [r0], #4
    revsh r3, r2
    str r3, [r0], #4
    sxtab r3, r1, r2, ror #8
    str r3, [r0], #4
    uxtah r3, r1, r2
    str r3, [r0], #4
    ssat r3, #9, r2, asr #3
    str r3, [r0], #4
    usat r3, #7, r1
    str r3, [r0], #4
    pkhtb r3, r1, r2, asr #16
    str r3, [r0], #4
    mls r3, r1, r2, r1
    str r3, [r0], #4
    umaal r3, r4, r1, r2
    str r3, [r0], #4
    str r4, [r0], #4
    smmul r3, r1, r2
    str r3, [r0], #4
    smlad r3, r1, r2, r1
    str r3, [r0], #4
    mrs r3, cpsr
    and r3, r3, #0xf8000000
    str r3, [r0], #4
    ldr r5, =scratch
    ldr r3, =0x11223344
    str r3, [r5]
    ldr r3, =0x55667788
    str r3, [r5, #4]
    ldrex r3, [r5]
    add r3, r3, #7
    strex r4, r3, [r5]
    str r4, [r0], #4
    strex r4, r3, [r5]
    str r4, [r0], #4
    ldr r3, [r5]
    str r3, [r0], #4
    ldrexb r3, [r5]
    strexb r4, r1, [r5]
    str r4, [r0], #4
    ldrexd r6, r7, [r5]
    clrex
    strexd r4, r6, r7, [r5]
    str r4, [r0], #4
    dmb
    dsb
    isb
    sel r3, r1, r2
    str r3, [r0], #4
    usad8 r3, r1, r2
    str r3, [r0], #4
    smlald r3, r4, r1, r2
    str r3, [r0], #4
    str r4, [r0], #4
    pop {r4-r8, pc}

    .bss
    .align 3
    .global scratch
scratch: .space 8
