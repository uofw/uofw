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
 * @return 0 on success, or 0x8021101D for a selective request
 *         (flags != SCE_ATA_CLKIO_ALL) that does not include SCE_ATA_CLKIO_BUS_CLOCK.
 */
s32 sceAtaEnableClkIo(s32 flags);

/**
 * Disable the ATA controller clocks and I/O lines.
 *
 * @param flags One or more SCE_ATA_CLKIO_* bits, or SCE_ATA_CLKIO_ALL.
 *
 * @return 0 on success, or 0x8021101D for a selective request
 *         (flags != SCE_ATA_CLKIO_ALL) that does not include SCE_ATA_CLKIO_IO.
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
 * @return 0 once the bus is ready, 0x8021100F if the drive latched an error
 *         (ERR bit set), or < 0 on timeout.
 */
s32 sceAtaWaitBusBusy1(void);

/**
 * Wait until the ATA bus leaves the busy state (polls the command/status register).
 *
 * @return 0 once the bus is ready, 0x8021100F if the drive latched an error
 *         (ERR bit set), or < 0 on timeout.
 */
s32 sceAtaWaitBusBusy2(void);

/* ------------------------------------------------------------------------- */
/* ATA/ATAPI command engine                                                  */
/* ------------------------------------------------------------------------- */

/**
 * A single data-transfer descriptor referenced from a SceAtaCtx. The command
 * layer fills in the task-file image; the PIO data-port movers read or write
 * the caller's buffer at offset 0x0C and advance that pointer as bytes move.
 * Only the buffer pointer is part of the public contract.
 */
typedef struct {
    u8    taskFile[8];      /* 0x00 - ATA task-file register image              */
    u8    reserved08[4];    /* 0x08                                             */
    void *buf;              /* 0x0C - current data buffer (advanced by movers)  */
} SceAtaCmdDesc;

/**
 * Per-command transfer context. It is allocated and populated by the caller
 * (the UMD manager) and threaded through every command-engine entry point as
 * the first argument; it is distinct from the driver's single global state.
 * Only the members the driver itself reads are described here - the caller owns
 * the object and may carry further members of its own after them.
 */
typedef struct {
    u8    device;           /* 0x00 - ATA device index (0 or 1)                 */
    u8    reserved01[0x0B]; /* 0x01                                             */
    s32   packetClass;      /* 0x0C - transfer-class selector (DMA/PIO/queued)  */
    u8    reserved10[4];    /* 0x10                                             */
    s32   chunk;            /* 0x14 - per-iteration transfer byte limit         */
    u8    reserved18[4];    /* 0x18                                             */
    SceAtaCmdDesc *desc1;   /* 0x1C - descriptor used when subMode == 1         */
    SceAtaCmdDesc *desc2;   /* 0x20 - descriptor used when subMode == 2         */
} SceAtaCtx;

/**
 * Issue an ATAPI PACKET command (ATA command 0xA0).
 *
 * Builds the task-file image into a descriptor stored at ctx->desc1, then runs
 * the registered packet-executor callback and waits for completion. The task-
 * file bytes are derived from the arguments as follows: the device-control
 * byte is (devCtl << 1) | 8, the FEATURES byte from @p feature, the sector-
 * count/reason byte is (secCount << 3), the byte-count limit from @p lenBytes
 * (clamped by sceAtaGetByteLimitCount) and the device/head byte from
 * ctx->device. @p arg6 and @p arg7 are forwarded unchanged to the executor.
 *
 * @param ctx      Caller-owned transfer context.
 * @param devCtl   Source of the device-control byte.
 * @param lenBytes Requested transfer length in bytes.
 * @param feature  Source of the FEATURES byte.
 * @param secCount Source of the sector-count / interrupt-reason byte.
 * @param arg6     Forwarded to the registered packet executor.
 * @param arg7     Forwarded to the registered packet executor.
 *
 * @return 0 on success, < 0 on error.
 */
s32 sceAtaExecPacketCmd(SceAtaCtx *ctx, s32 devCtl, s32 lenBytes, s32 feature,
    s32 secCount, s32 arg6, s32 arg7);

/** Interrupt-enabled variant of sceAtaExecPacketCmd (same arguments). */
s32 sceAtaExecPacketCmdIE(SceAtaCtx *ctx, s32 devCtl, s32 lenBytes, s32 feature,
    s32 secCount, s32 arg6, s32 arg7);

/** Thread-switching variant of sceAtaExecPacketCmd (same arguments). */
s32 sceAtaExecPacketCmdTS(SceAtaCtx *ctx, s32 devCtl, s32 lenBytes, s32 feature,
    s32 secCount, s32 arg6, s32 arg7);

/**
 * Move data to or from the ATAPI data port in chunks of ctx->chunk bytes.
 *
 * @param ctx      Caller-owned transfer context.
 * @param mode     Direction / access: 2 = read, 4 = write, 128 = single locked
 *                 write (interrupts suspended); any other value is rejected.
 * @param subMode  Selects the active descriptor: 1 = ctx->desc1, 2 = ctx->desc2.
 *                 Also used as the wait mode handed to sceAtaCheckXferReady.
 * @param lenBytes Total number of bytes to transfer.
 *
 * @return 0 on success, < 0 on error.
 */
s32 sceAtaAccessDataPort(SceAtaCtx *ctx, s32 mode, s32 subMode, s32 lenBytes);

/** Interrupt-enabled variant of sceAtaAccessDataPort (same arguments). */
s32 sceAtaAccessDataPortIE(SceAtaCtx *ctx, s32 mode, s32 subMode, s32 lenBytes);

/** Thread-switching variant of sceAtaAccessDataPort (same arguments). */
s32 sceAtaAccessDataPortTS(SceAtaCtx *ctx, s32 mode, s32 subMode, s32 lenBytes);

/**
 * Wait for an in-flight ATAPI PACKET command to complete, polling the interrupt
 * reason and status registers under a fixed 60 second timeout.
 *
 * @param ctx    Caller-owned transfer context.
 * @param unused Reserved. The 6.60 body ignores it, but the original Sony
 *               interface is two-argument (retail callers still pass a value
 *               in a1), so it is kept in the signature for ABI fidelity.
 *
 * @return 0 on success, < 0 on error.
 */
s32 sceAtaCheckPacketCmdComplete(SceAtaCtx *ctx, s32 unused);

/**
 * Issue an ATA SET FEATURES command (ATA command 0xEF), retrying on a busy
 * drive up to twenty times.
 *
 * @param ctx     Caller-owned transfer context.
 * @param feature The FEATURES sub-command code.
 * @param arg3    Command-specific parameter.
 * @param arg4    Command-specific parameter.
 * @param arg5    Command-specific parameter.
 *
 * @return 0 on success, < 0 on error.
 */
s32 sceAtaExecSetFeaturesCmd(SceAtaCtx *ctx, s32 feature, s32 arg3, s32 arg4,
    s32 arg5);

/* ------------------------------------------------------------------------- */
/* Transfer-ready / soft reset                                               */
/* ------------------------------------------------------------------------- */

/**
 * Wait until the drive is ready to transfer a data chunk: polls the interrupt
 * reason and status registers, validating the data-direction and command/data
 * phase against the requested transfer.
 *
 * @param device   Device index (0).
 * @param waitMode Poll/timeout selector.
 * @param xferKind Expected transfer direction/phase.
 *
 * @return 0 when ready, < 0 on error.
 */
s32 sceAtaCheckXferReady(s32 device, s32 waitMode, s32 xferKind);

/** Interrupt-enabled companion to sceAtaCheckXferReady (same arguments). */
s32 sceAtaCheckXferReadyIE(s32 device, s32 waitMode, s32 xferKind);

/**
 * Pulse the soft-reset (SRST) bit in the device-control register to reset the
 * ATA bus. Takes no arguments.
 *
 * @return 0.
 */
s32 sceAtaDoSoftResetBit(void);

/* ------------------------------------------------------------------------- */
/* AHB host-bridge helpers                                                   */
/*                                                                           */
/* These two exports are still unnamed in the public NID databases           */
/* (psplibdoc 6.60 lists them as sceAta_driver_<NID>), so the placeholder     */
/* names are kept here; their signatures were recovered from the retail      */
/* module. They touch the AHB bridge register block at 0xBD600000, not the    */
/* ATA task-file block.                                                       */
/* ------------------------------------------------------------------------- */

/**
 * Program the fixed AHB bridge configuration word: writes 0x00010100 to the
 * AHB control register at 0xBD600038. Takes no arguments.
 */
void sceAtaAhbSetAHBMasterCtl(void);

/**
 * Enable or disable the AHB host bridge run bit (bit 0 of the AHB control
 * register at 0xBD600040), gated on the bridge-ready bit (bit 1). When
 * disabling it spins until the bridge reports idle.
 *
 * @param enable Non-zero to set the run bit, zero to clear it.
 *
 * @return 0.
 */
s32 sceAtaAhbSetAHBusMaster(s32 enable);

#endif /* ATA_H */
