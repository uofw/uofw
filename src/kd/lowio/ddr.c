/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, DDR controller (0xBD000000): the C functions. */

#include <common_imp.h>
#include <lowio_ddr.h>

#include "lowio_int.h"

/* Subroutine ddrSetup - Address 0x00001194 */
s32 ddrSetup(void)
{
    return 0;
}

/* Subroutine ddrRelease - Address 0x0000119C */
s32 ddrRelease(void)
{
    return 0;
}

/* Subroutine ddrUnk11A4 - Address 0x000011A4 */
s32 ddrUnk11A4(void)
{
    return 0;
}

/* Subroutine ddrUnk11AC - Address 0x000011AC */
s32 ddrUnk11AC(void)
{
    return 0;
}

/* Subroutine sceDdrFlush - Address 0x000011B4 */
int sceDdrFlush(int mask)
{
    pspSync();
    mask &= 0xF;
    HW(0xBD000004) = mask;
    while (HW(0xBD000004) & mask)
        ;
    return 0;
}

/* Subroutine sceDdrSetPowerDownCounter - Address 0x000011DC */
int sceDdrSetPowerDownCounter(s32 counter)
{
    u32 val = counter | 0x80000000;

    if (counter <= 0)
        val = 0;
    HW(0xBD00002C) = val;
    pspSync();
    return 0;
}

/* Subroutine sceDdrGetPowerDownCounter - Address 0x00001200 */
int sceDdrGetPowerDownCounter(void)
{
    s32 val = HW(0xBD00002C);

    return val & ((u32)(val >> 31) >> 1);
}
