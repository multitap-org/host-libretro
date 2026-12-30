@ Test content for a Game Boy Advance core's cartridge clock (the S-3511A on
@ the cartridge's pins), for tools/link_measure.cpp: it reads date and time
@ over and over, and every reading goes into its RAM with its own pad, so two
@ devices whose clocks or time zones differ, or a frame played again a second
@ later, end with other RAM. It never uses the cable. Its game code is one that
@ cores know has a clock (BPEE). Written for this repository. With clang and
@ llvm-objcopy:
@   clang --target=armv4t-none-eabi -c -o c.o gba_clock.s
@   llvm-objcopy -O binary -j .text c.o gba_clock.gba
@
@ Work RAM: 0x02000000 the readings, +4 the mix, +8 the last reading (year,
@ month, day, weekday, hour, minute, second), +0x100 up a ring of the mix.
    .syntax unified
    .arm
    .text
    b start
    .space 0xAC - 4
    .ascii "BPEE"
    .space 0xB2 - 0xB0
    .byte 0x96
    .space 0xE0 - 0xB3          @ 0xC4: the pins, 0xC6 which go out, 0xC8 readable
start:
    mov r8, #0x04000000
    mov r9, #0x02000000
    ldr r10, =0x080000C4
    mov r0, #0
    mov r1, #0x400
clear:
    subs r1, r1, #4
    str r0, [r9, r1]
    bne clear
    mov r0, #1
    strh r0, [r10, #4]          @ the pins can be read
    ldr r7, =0x9E3779B9         @ the mix
    mov r11, #0                 @ the readings
next:
    mov r0, #1
    strh r0, [r10]              @ clock line high, then chip select
    mov r0, #5
    strh r0, [r10]
    mov r0, #7
    strh r0, [r10, #2]          @ all three go out
    mov r1, #0x65               @ read date and time, the high bit first
    mov r2, #8
command:
    sub r2, r2, #1
    mov r0, r1, lsr r2
    and r0, r0, #1
    mov r0, r0, lsl #1
    orr r0, r0, #4
    strh r0, [r10]
    strh r0, [r10]
    orr r0, r0, #1
    strh r0, [r10]
    cmp r2, #0
    bne command
    mov r0, #5
    strh r0, [r10, #2]          @ the data line comes in
    mov r3, #0                  @ seven bytes, the low bit first
byte:
    mov r1, #0
    mov r2, #8
bit:
    mov r0, #4
    strh r0, [r10]
    strh r0, [r10]
    mov r0, #5
    strh r0, [r10]
    ldrh r0, [r10]
    and r0, r0, #2
    mov r1, r1, lsr #1
    orr r1, r1, r0, lsl #6
    subs r2, r2, #1
    bne bit
    add r0, r9, #8
    strb r1, [r0, r3]
    add r7, r1, r7, ror #25
    add r3, r3, #1
    cmp r3, #7
    bne byte
    mov r0, #1
    strh r0, [r10]              @ done with it
    add r4, r8, #0x130
    ldrh r4, [r4]               @ the pad
    eor r7, r7, r4
    str r7, [r9, #4]
    add r11, r11, #1
    str r11, [r9]
    and r0, r11, #0x3F
    add r1, r9, #0x100
    str r7, [r1, r0, lsl #2]
    b next
    .ltorg
