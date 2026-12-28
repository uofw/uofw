/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * lowio, DDR controller: the hand-written assembly part. The block 0x13F0-0x1630 is also copied to 0xBFC00C00 and
 * run from there by sceDdrChangePllClock (ddr_pll.c).
 *
 * These functions don't follow the ABI: they call each other with bal and keep $ra in $t7, $t9 or $at.
 */

    .set noreorder
    .set noat

    /* The original's move is addu; the current assembler's is or. */
    .macro move rd, rs
    addu    \rd, \rs, $zero
    .endm

/* bal goes to the local ddr_XXXXXXXX labels: a branch to a global symbol leaves an R_MIPS_PC16 relocation. */

    /* A named section: .text itself would be aligned on 16 bytes, but this file starts at 0x1218. */
    .section .text.ddr_sp, "ax", @progbits
    .p2align 2

    .globl sceDdr_driver_95B9A692
    .globl sceDdr_driver_77CD1FB3
    .globl sceDdr_driver_9F882141
    .globl sceDdr_driver_3D50DEC9
    .globl sceDdr_driver_2AA39A80
    .globl sceDdr_driver_397756C0
    .globl sceDdr_driver_0BAAE4C5
    .globl sceDdr_driver_6DE74D80
    .globl sceDdr_driver_4F30BFE8
    .globl sceDdr_driver_F1005384
    .globl ddrChangePllStub
    .globl ddrChangePllStubEnd

/* Subroutine sceDdr_driver_95B9A692 - Address 0x00001218 */
    .ent sceDdr_driver_95B9A692
sceDdr_driver_95B9A692:
    lui     $v0, %hi(ddrCmd2BLoop)
    addiu   $v0, $v0, %lo(ddrCmd2BLoop)
    cache   0xA, 0($v0)
    cache   0xA, 64($v0)
    li      $v0, 1
    lui     $t0, 0xBD00
    li      $t1, 64
    li      $t2, 43
ddrCmd2BLoop:
    sw      $t2, 64($t0)
    lw      $t3, 64($t0)
    lw      $t3, 64($t0)
    andi    $t3, $t3, 0x100
    bnez    $t3, 1f
    addiu   $t1, $t1, -1
    bnezl   $t1, ddrCmd2BLoop
    addiu   $v0, $v0, 1
1:
    addiu   $t1, $v0, 1
    li      $t2, 42
2:
    sw      $t2, 64($t0)
    lw      $zero, 64($t0)
    addiu   $t1, $t1, -1
    bnez    $t1, 2b
    nop
    li      $t1, 32
    sw      $t1, 64($t0)
    jr      $ra
    sync
    .end sceDdr_driver_95B9A692

/* Subroutine sceDdr_driver_77CD1FB3 - Address 0x00001284 */
    .ent sceDdr_driver_77CD1FB3
sceDdr_driver_77CD1FB3:
ddr_77CD1FB3:
    lui     $t0, 0xBD00
1:
    lw      $t1, 32($t0)
    ext     $t1, $t1, 16, 1
    bnez    $t1, 1b
    nop
    andi    $t1, $a0, 0x1
    sll     $t1, $t1, 10
    sll     $t2, $a1, 16
    or      $t1, $t1, $t2
    andi    $t2, $a2, 0x7BFF
    or      $t1, $t1, $t2
    sw      $t1, 36($t0)
    sync
    ori     $t1, $a0, 0x8000
    sw      $t1, 32($t0)
    sync
2:
    lw      $t1, 32($t0)
    ext     $t1, $t1, 16, 1
    bnez    $t1, 2b
    nop
    jr      $ra
    nop
    .end sceDdr_driver_77CD1FB3

/* Subroutine sceDdr_driver_9F882141 - Address 0x000012DC */
    .ent sceDdr_driver_9F882141
sceDdr_driver_9F882141:
    move    $t6, $a0
    move    $t7, $a1
    move    $t8, $a3
    move    $t9, $ra
    bal     ddr_3D50DEC9
    move    $a0, $a2
    jal     sceDdr_driver_6DE74D80
    nop
    bgez    $t8, 1f
    move    $a1, $t8
    li      $a1, 1
1:
    bal     ddr_397756C0
    move    $a0, $t7
    jr      $t9
    nop
    .end sceDdr_driver_9F882141

/* Subroutine sceDdr_driver_3D50DEC9 - Address 0x00001318 */
    .ent sceDdr_driver_3D50DEC9
sceDdr_driver_3D50DEC9:
ddr_3D50DEC9:
    lui     $t0, 0xBD00
    lui     $t1, %hi(g_ddrTimingTable)
    addiu   $t1, $t1, %lo(g_ddrTimingTable)
    sll     $t2, $a0, 3
    addu    $t1, $t1, $t2
    lw      $t2, 0($t1)
    lw      $t3, 4($t1)
    lw      $t1, 48($t0)
    ori     $t1, $t1, 0x31
    xori    $t1, $t1, 0x31
    or      $t1, $t1, $t2
    sw      $t1, 48($t0)
    sw      $t3, 56($t0)
    jr      $ra
    sync
    .end sceDdr_driver_3D50DEC9

/* Subroutine sceDdr_driver_2AA39A80 - Address 0x00001354 */
    .ent sceDdr_driver_2AA39A80
sceDdr_driver_2AA39A80:
    lui     $t0, 0xBD00
    lw      $t1, 48($t0)
    srl     $v0, $t1, 3
    andi    $t1, $t1, 0x1
    andi    $v0, $v0, 0x6
    or      $v0, $t1, $v0
    jr      $ra
    addiu   $v0, $v0, -1
    .end sceDdr_driver_2AA39A80

/* Subroutine sceDdr_driver_397756C0 - Address 0x00001374 */
    .ent sceDdr_driver_397756C0
sceDdr_driver_397756C0:
ddr_397756C0:
    move    $a3, $a0
    move    $t6, $a1
    move    $t7, $ra
    li      $a0, 37
    move    $a1, $zero
    bal     ddr_77CD1FB3
    move    $a2, $zero
    li      $a0, 34
    move    $a1, $zero
    bal     ddr_77CD1FB3
    move    $a2, $zero
    li      $a0, 34
    move    $a1, $zero
    bal     ddr_77CD1FB3
    move    $a2, $zero
    li      $a0, 32
    li      $a1, 0
    sll     $a2, $a3, 4
    bal     ddr_77CD1FB3
    ori     $a2, $a2, 0x1
    li      $a0, 32
    li      $a1, 2
    bal     ddr_77CD1FB3
    sll     $a2, $t6, 5
    jr      $t7
    nop
    .end sceDdr_driver_397756C0

/* Subroutine sceDdr_driver_0BAAE4C5 - Address 0x000013DC */
    .ent sceDdr_driver_0BAAE4C5
sceDdr_driver_0BAAE4C5:
    li      $a0, 32
    sll     $a2, $a1, 5
    j       sceDdr_driver_77CD1FB3
    li      $a1, 2
    nop
    .end sceDdr_driver_0BAAE4C5

/*
 * 0x000013F0: the start of the block run from 0xBFC00C00, so only PC-relative jumps in it.
 * Arguments: $a0, $a2, $a3, $t0, $t1 (see sceDdrChangePllClock).
 */
ddrChangePllStub:
    move    $t4, $a0
    move    $t5, $a2
    move    $t6, $a3
    move    $t7, $t0
    move    $t8, $t1
    move    $t9, $ra
    bal     ddr_6DE74D80
    nop
    bltz    $t5, 1f
    nop
    bal     ddr_4F30BFE8
    move    $a0, $t5
1:
    lui     $t0, 0xBC10
    ori     $t1, $t4, 0x80
    sw      $t1, 104($t0)
    sync
    bltz    $t6, 6f
    move    $a0, $t6
    bal     ddr_F1005384
    move    $a1, $t7
    lui     $t0, 0xBD00
    li      $t2, 2
    li      $t3, 350
2:
    lw      $t1, 64($t0)
    addiu   $t3, $t3, -1
    bltz    $t3, 4f
    andi    $t1, $t1, 0x100
    beqz    $t1, 2b
    nop
3:
    lw      $t1, 64($t0)
    addiu   $t3, $t3, -1
    bltz    $t3, 4f
    andi    $t1, $t1, 0x100
    bnez    $t1, 3b
    nop
    addiu   $t2, $t2, -1
    bgtz    $t2, 2b
    nop
4:
    beqz    $t8, 6f
    nop
5:
    cache   0x19, 0($t8)
    lw      $t0, 0($t8)
    lw      $t1, 4($t8)
    lw      $t2, 8($t8)
    lw      $t3, 12($t8)
    or      $v0, $t2, $t3
    and     $v0, $t1, $v0
    nor     $v0, $zero, $v0
    rotr    $t2, $t2, 1
    xor     $t2, $t2, $t3
    or      $t0, $t0, $t2
    or      $v0, $v0, $t0
    bnez    $v0, 5b
    nop
6:
    jr      $t9
    move    $v0, $zero

/* Subroutine sceDdr_driver_6DE74D80 - Address 0x000014D0 */
    .ent sceDdr_driver_6DE74D80
sceDdr_driver_6DE74D80:
ddr_6DE74D80:
    move    $at, $ra
    bal     ddrWriteTimingByIndex
    nop
    .end sceDdr_driver_6DE74D80

/* Subroutine ddrWriteTimingByIndex - Address 0x000014DC */
/* Entered with $ra = its own address (the table is at $ra + 212 = 0x15B0); returns through $at. */
    .ent ddrWriteTimingByIndex
ddrWriteTimingByIndex:
    addiu   $t0, $ra, 212
    sll     $t1, $a0, 3
    addu    $t0, $t0, $t1
    lw      $v0, 0($t0)
    lw      $v1, 4($t0)
    addiu   $t0, $a1, -3
    sll     $t0, $t0, 12
    or      $v0, $v0, $t0
    lui     $t0, 0xBD00
    lw      $t1, 48($t0)
    andi    $t1, $t1, 0x31
    or      $t1, $t1, $v0
    sw      $t1, 48($t0)
    andi    $t1, $v1, 0xFFFF
    sw      $t1, 68($t0)
    srl     $t1, $v1, 16
    sw      $t1, 52($t0)
    jr      $at
    sync
    .end ddrWriteTimingByIndex

/* Subroutine sceDdr_driver_4F30BFE8 - Address 0x00001528 */
    .ent sceDdr_driver_4F30BFE8
sceDdr_driver_4F30BFE8:
ddr_4F30BFE8:
    lui     $t0, 0xBD00
    li      $t1, 64
    li      $t2, 43
1:
    sw      $t2, 64($t0)
    lw      $zero, 64($t0)
    addiu   $t1, $t1, -1
    bnez    $t1, 1b
    nop
    addiu   $t1, $a0, 1
    li      $t2, 42
2:
    sw      $t2, 64($t0)
    lw      $zero, 64($t0)
    addiu   $t1, $t1, -1
    bnez    $t1, 2b
    nop
    jr      $ra
    move    $v0, $zero
    .end sceDdr_driver_4F30BFE8

/* Subroutine sceDdr_driver_F1005384 - Address 0x0000156C */
    .ent sceDdr_driver_F1005384
sceDdr_driver_F1005384:
ddr_F1005384:
    lui     $t0, 0xBD00
    ori     $t1, $a1, 0x10
    sw      $t1, 64($t0)
    lw      $zero, 64($t0)
    ori     $t1, $a0, 0x10
    sw      $t1, 64($t0)
    lw      $zero, 64($t0)
    li      $t1, 32
    sw      $t1, 64($t0)
    sync
    jr      $ra
    move    $v0, $zero
    .end sceDdr_driver_F1005384

    /* 0x0000159C */
    .word 0, 0, 0, 0, 0

    /*
     * 0x000015B0: the values written by ddrWriteTimingByIndex, inside the copied block. Pairs of
     * {bits for 0xBD000030, 0xBD000044 (low half) and 0xBD000034 (high half)}: 6 entries, 2 empty, 6 entries.
     */
    .word 0x11110000, 0x0006000F
    .word 0x11110000, 0x0007000F
    .word 0x11110000, 0x0007000F
    .word 0x11110400, 0x00070000
    .word 0x11110400, 0x00070008
    .word 0x11110400, 0x0007000A
    .word 0, 0
    .word 0, 0
    .word 0x11110000, 0x0005000F
    .word 0x11110000, 0x0007000F
    .word 0x11110000, 0x0007000F
    .word 0x11110000, 0x0007000F
    .word 0x11110000, 0x0007000F
    .word 0x11110000, 0x0007000F

    /* 0x00001620: end of the copied block. */
    .word 0, 0, 0, 0
ddrChangePllStubEnd:

    .section .rodata.ddr_sp, "a", @progbits
    .p2align 2

/* 0x0000C174: per index {bits for 0xBD000030, value of 0xBD000038}, used by sceDdr_driver_3D50DEC9. */
g_ddrTimingTable:
    .word 0x01, 0
    .word 0x10, 0
    .word 0x11, 0
    .word 0x20, 0
    .word 0x21, 0
    .word 0x30, 0
