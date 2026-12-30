; Link cable test content for a Game Boy core, for tools/link_measure.cpp. Two
; consoles exchange bytes without a pause, and everything one receives goes
; into its next byte and its RAM, with its own pad: a byte lost, late or
; twice, or a pad on the wrong frame, changes everything after it. Written for
; this repository (no third-party ROM needed). Assemble with rgbds:
;   rgbasm -o m.o gb_link_mix.asm && rgblink -o gb_link_mix.gb m.o
;   rgbfix -v -p 0xFF -t LINKMIX gb_link_mix.gb
; For a Game Boy Color's fast serial port, -DFAST on rgbasm and -c on rgbfix.
;
; START held once it runs: this console clocks the transfers from then on;
; until then, and otherwise, it is clocked.
; Work RAM: $C000-$C001 the bytes exchanged, $C002 the last one received,
; $C003-$C006 the mix, $C010 up a ring of what was received.

SECTION "entry", ROM0[$100]
    nop
    jp start
    ds $150 - @, 0

SECTION "main", ROM0[$150]
start:
    di
    ld sp, $DFFF
    ld hl, $C000
    ld bc, $0200
.clear:
    xor a
    ld [hl+], a
    dec bc
    ld a, b
    or c
    jr nz, .clear
    ld a, $5A
    ld [$C003], a

; One byte at a time: whoever holds START now clocks it.
next:
    call read_pad
    ld b, a                 ; the pad, 1 = pressed: low half buttons, high half directions
    ld a, [$C003]
    xor b
    ldh [$FF01], a          ; SB: the byte to send
    bit 3, b                ; START
    jr nz, .clocks
    ld a, $80
    ldh [$FF02], a          ; armed, external clock
    ld de, 600              ; then wait, not forever: the roles may change
.wait_clocked:
    ldh a, [$FF02]
    bit 7, a
    jr z, .took
    dec de
    ld a, d
    or e
    jr nz, .wait_clocked
    xor a
    ldh [$FF02], a
    jr next
.clocks:
    ld a, 40                ; the other end arms again meanwhile
.delay:
    dec a
    jr nz, .delay
IF DEF(FAST)
    ld a, $83
ELSE
    ld a, $81
ENDC
    ldh [$FF02], a
.wait_clocks:
    ldh a, [$FF02]
    bit 7, a
    jr nz, .wait_clocks
.took:
    ldh a, [$FF01]
    ld [$C002], a
    ld c, a
    ; mix = rotate(mix) + received, then the pad
    ld a, [$C006]
    rlca
    ld hl, $C003
    ld a, [hl]
    rla
    add a, c
    ld [hl+], a
    ld a, [hl]
    rla
    xor c
    ld [hl+], a
    ld a, [hl]
    rla
    add a, b
    ld [hl+], a
    ld a, [hl]
    rla
    xor b
    ld [hl], a
    ; count, and the ring
    ld hl, $C000
    inc [hl]
    jr nz, .counted
    inc hl
    inc [hl]
.counted:
    ld a, [$C000]
    ld l, a
    ld h, $C1
    ld [hl], c
    jr next

read_pad:
    ld a, $20               ; directions
    ldh [$FF00], a
    ldh a, [$FF00]
    ldh a, [$FF00]
    cpl
    and $0F
    swap a
    ld b, a
    ld a, $10               ; buttons
    ldh [$FF00], a
    ldh a, [$FF00]
    ldh a, [$FF00]
    ldh a, [$FF00]
    cpl
    and $0F
    or b
    ret
