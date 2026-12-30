; Test content for a Game Boy core's cartridge clock (MBC3), for
; tools/link_measure.cpp: it reads the clock over and over, and every reading
; goes into its RAM with its own pad, so two devices whose clocks differ, or a
; frame played again a second later, end with other RAM. It never uses the
; cable. Written for this repository. Assemble with rgbds:
;   rgbasm -o c.o gb_clock.asm && rgblink -o gb_clock.gb c.o
;   rgbfix -v -p 0xFF -t CLOCK -m 0x10 -r 2 gb_clock.gb
;
; Work RAM: $C000-$C004 seconds, minutes, hours, days, days' high bits as last
; read, $C005 the mix, $C100 up a ring of it.

SECTION "entry", ROM0[$100]
    nop
    jp start
    ds $150 - @, 0

SECTION "main", ROM0[$150]
start:
    di
    ld sp, $DFFF
    ld a, $0A
    ld [$0000], a           ; the clock's registers on
    ld a, $5A
    ld [$C005], a
    ld e, 0
next:
    xor a
    ld [$6000], a           ; latch the time
    inc a
    ld [$6000], a
    ld hl, $C000
    ld c, $08               ; the first register
.register:
    ld a, c
    ld [$4000], a
    ld a, [$A000]
    ld [hl+], a
    ld b, a
    ld a, [$C005]
    rlca
    add a, b
    ld [$C005], a
    inc c
    ld a, c
    cp $0D
    jr nz, .register
    ld a, $10               ; the buttons
    ldh [$FF00], a
    ldh a, [$FF00]
    ldh a, [$FF00]
    cpl
    and $0F
    ld b, a
    ld a, [$C005]
    xor b
    ld [$C005], a
    ld h, $C1
    ld l, e
    ld [hl], a
    inc e
    jr next
