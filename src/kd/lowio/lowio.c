/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * sceLowIO_Driver: the low-level I/O drivers of the PSP in one module: system registers and clocks (sysreg, clkc),
 * DDR, GPIO, PWM, I2C, DMAC / DMACplus, LCDC and NAND.
 */

#include <common_imp.h>

#include "lowio_int.h"

/* Subroutine module_start - Address 0x00001630 */
s32 module_start(SceSize argSize __attribute__((unused)), const void *argp __attribute__((unused)))
{
    sysregInit();
    gpioInit();
    pwmInit();
    i2cInit();
    dmacplusInit();
    lcdcInit();
    nandInit();
    ddrInit();
    return SCE_KERNEL_RESIDENT;
}

/* Subroutine module_reboot_before - Address 0x000016B8 */
s32 module_reboot_before(SceSize argSize __attribute__((unused)), const void *argp __attribute__((unused)))
{
    ddrEnd();
    nandEnd();
    lcdcEnd();
    dmacplusEnd();
    i2cEnd();
    pwmEnd();
    gpioEnd();
    sysregEnd();
    return SCE_KERNEL_STOP_SUCCESS;
}
