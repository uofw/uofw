/* Copyright (C) 2011, 2012, 2013, 2014, 2015 The uOFW team
   See the file COPYING for copying permission.
*/

/**
 * ata.h
 *    Low-level ATA/ATAPI driver for the PSP UMD drive (module sceATA_ATAPI_driver).
 */

#ifndef ATA_H
#define ATA_H

#include "common_header.h"

/**
 * Clock/IO enable bits used by sceAtaEnableClkIo()/sceAtaDisableClkIo().
 * The special value 0x80 enables/disables every block at once.
 */
#define SCE_ATA_CLKIO_BUS_CLOCK   0x10
#define SCE_ATA_CLKIO_CLOCK       0x20
#define SCE_ATA_CLKIO_IO          0x40
#define SCE_ATA_CLKIO_ALL         0x80

/**
 * Enable the ATA controller clocks and I/O lines.
 *
 * @param flags One or more SCE_ATA_CLKIO_* bits, or SCE_ATA_CLKIO_ALL.
 *
 * @return 0 on success.
 */
s32 sceAtaEnableClkIo(s32 flags);

/**
 * Disable the ATA controller clocks and I/O lines.
 *
 * @param flags One or more SCE_ATA_CLKIO_* bits, or SCE_ATA_CLKIO_ALL.
 *
 * @return 0 on success.
 */
s32 sceAtaDisableClkIo(s32 flags);

/**
 * Select the active ATA device (master/slave) on the bus.
 *
 * @param device The device index (0 or 1).
 *
 * @return 0 on success, < 0 on error.
 */
s32 sceAtaSelectDevice(s32 device);

/**
 * Wait until the ATA bus leaves the busy state (polls the alternate status register).
 *
 * @return 0 once the bus is ready, < 0 on timeout.
 */
s32 sceAtaWaitBusBusy1(void);

/**
 * Wait until the ATA bus leaves the busy state (polls the command/status register).
 *
 * @return 0 once the bus is ready, < 0 on timeout.
 */
s32 sceAtaWaitBusBusy2(void);

#endif /* ATA_H */
