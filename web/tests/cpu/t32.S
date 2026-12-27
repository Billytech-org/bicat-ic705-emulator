@ SPDX-License-Identifier: GPL-2.0-or-later
@ Thumb-2 sequences, called from ARM: void thumb_asm_tests(uint32_t *out)
    .syntax unified
    .thumb
    .text
    .global thumb_asm_tests
    .thumb_func
thumb_asm_tests:
    push {r4-r7, lr}
    ldr r1, =0x12345678
    movw r2, #0xbeef
    movt r2, #0xdead
    adds r3, r1, r2
    str r3, [r0], #4
    mrs r3, apsr
    str r3, [r0], #4
    movs r4, #5
    cmp r4, #5
    ite eq
    addeq r3, r1, #1
    subne r3, r1, #1
    str r3, [r0], #4
    itt ne
    movne r3, #0
    addne r3, r3, #9
    str r3, [r0], #4
    cmp r4, #3
    itete gt
    addgt r5, r4, r4
    addle r5, r4, #100
    lslgt r5, r5, #2
    lslle r5, r5, #3
    str r5, [r0], #4
    adds r6, r4, r4       @ 16-bit outside IT: sets flags
    it mi
    movmi r6, #77
    str r6, [r0], #4
    orn r3, r1, r2, lsr #3
    str r3, [r0], #4
    bic r3, r1, #0xff00
    str r3, [r0], #4
    eor r3, r1, #0x00ab00ab
    str r3, [r0], #4
    add r3, r1, #0xab000000
    str r3, [r0], #4
    rsb r3, r1, r2, ror #7
    str r3, [r0], #4
    adc r3, r1, r2, asr #31
    str r3, [r0], #4
    ubfx r3, r2, #3, #17
    str r3, [r0], #4
    sbfx r3, r2, #13, #7
    str r3, [r0], #4
    bfi r3, r1, #4, #5
    str r3, [r0], #4
    clz r3, r1
    str r3, [r0], #4
    rbit r3, r1
    str r3, [r0], #4
    mul r3, r1, r2
    str r3, [r0], #4
    mla r3, r1, r2, r1
    str r3, [r0], #4
    smull r3, r4, r1, r2
    str r3, [r0], #4
    str r4, [r0], #4
    umlal r3, r4, r1, r2
    str r3, [r0], #4
    str r4, [r0], #4
    smlabt r3, r1, r2, r1
    str r3, [r0], #4
    uxtb16 r3, r2
    str r3, [r0], #4
    sxth r3, r2
    str r3, [r0], #4
    lsl r3, r1, r4
    str r3, [r0], #4
    asrs r3, r2, #7
    str r3, [r0], #4
    ldr r5, =table
    movs r4, #2
    tbb [r5, r4]
1:  movs r3, #1
    b 4f
2:  movs r3, #2
    b 4f
3:  movs r3, #3
4:  str r3, [r0], #4
    adr r4, table
    ldrb r3, [r4, #1]
    str r3, [r0], #4
    ldrsh r3, [r5, #2]
    str r3, [r0], #4
    ldrd r6, r7, [r5]
    str r6, [r0], #4
    str r7, [r0], #4
    strd r6, r7, [r0], #8
    ldr r3, [r5], #4
    str r3, [r0], #4
    ldr r3, [r5, #-4]!
    str r3, [r0], #4
    cbz r3, 5f
    movs r3, #0x55
5:  str r3, [r0], #4
    movs r3, #0
    cbnz r3, 6f
    movs r3, #0x66
6:  str r3, [r0], #4
    stmdb r0!, {r1, r2}
    ldmia r0!, {r6, r7}
    str r6, [r0], #4
    ssat r3, #10, r2
    str r3, [r0], #4
    usat r3, #5, r1, lsl #2
    str r3, [r0], #4
    pop {r4-r7, pc}
    .align 2
table: .byte (1b - 1b) / 2 + 0, (2b - 1b) / 2, (3b - 1b) / 2, 0x80
       .word 0xcafef00d
