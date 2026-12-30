@ Link cable test content for a Game Boy Advance core, for
@ tools/link_measure.cpp: consoles in multiplayer mode (115200 baud) exchange
@ words without a pause, and everything one receives goes into its next word
@ and its RAM, with its own pad: a word lost, late or twice, or a pad on the
@ wrong frame, changes everything after it. Written for this repository (no
@ third-party ROM needed). With clang and llvm-objcopy:
@   clang --target=armv4t-none-eabi -c -o m.o gba_link_mix.s
@   llvm-objcopy -O binary -j .text m.o gba_link_mix.gba
@
@ Work RAM: 0x02000000 the words exchanged, +4 the mix, +8 the four last ones,
@ +0x100 up a ring of what was received.
    .syntax unified
    .arm
    .text
    b start
    .space 0xB2 - 4
    .byte 0x96
    .space 0xC0 - 0xB3
start:
    mov r8, #0x04000000
    mov r9, #0x02000000
    mov r0, #0
    mov r1, #0x400
clear:
    subs r1, r1, #4
    str r0, [r9, r1]
    bne clear
    ldr r7, =0x9E3779B9         @ the mix
    add r6, r8, #0x100          @ the serial registers: +0x20 data, +0x28 SIOCNT, +0x2A send
    strh r0, [r6, #0x34]        @ RCNT: the serial port
    ldr r0, =0x6003             @ multiplayer, 115200, an interrupt flag at each end
    strh r0, [r6, #0x28]
    add r5, r8, #0x200          @ +0 IE, +2 IF
next:
    add r4, r8, #0x130
    ldrh r4, [r4]               @ the pad
    eor r0, r7, r4
    strh r0, [r6, #0x2A]
    mov r0, #0x80
    strh r0, [r5, #2]           @ the serial flag, taken
    ldrh r1, [r6, #0x28]
    tst r1, #4                  @ SI: the first console clocks
    bne wait
    mov r2, #200                @ the others load their next word meanwhile
delay:
    subs r2, r2, #1
    bne delay
    ldrh r1, [r6, #0x28]
    tst r1, #8                  @ SD: everyone is ready
    beq next
    orr r1, r1, #0x80
    strh r1, [r6, #0x28]
wait:
    mov r2, #4096               @ not forever: the cable may not be in yet
waits:
    ldrh r0, [r5, #2]
    tst r0, #0x80
    bne took
    subs r2, r2, #1
    bne waits
    b next
took:
    ldr r0, [r6, #0x20]
    ldr r1, [r6, #0x24]
    add r2, r9, #8
    stmia r2, {r0, r1}
    eor r7, r7, r0
    add r7, r7, r7, lsl #5
    eor r7, r7, r7, lsr #7
    add r7, r7, r4
    str r7, [r9, #4]
    ldr r3, [r9]
    add r3, r3, #1
    str r3, [r9]
    and r3, r3, #0x3F
    add r2, r9, #0x100
    str r0, [r2, r3, lsl #2]
    b next
    .ltorg
