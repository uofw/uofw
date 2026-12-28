/* Copyright (C) 2011, 2012, 2013, 2014, 2015 The uOFW team
   See the file COPYING for copying permission.
*/

/**
 * ata.c
 *    Reverse engineered ATA/ATAPI driver (module sceATA_ATAPI_driver) of the
 *    SCE PSP system. This is the low-level driver that drives the ATA host
 *    controller used by the UMD disc drive.
 * Version: 6.60
 */

#include <common_header.h>
#include <common/hardware.h>
#include <interruptman.h>
#include <threadman_kernel.h>
#include <lowio_sysreg.h>
#include <ata.h>

/* Kprintf / sceKernelDipsw live in the KDebugForKernel library. */
void Kprintf(const char *format, ...);

SCE_MODULE_INFO("sceATA_ATAPI_driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP |
    SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 4);
SCE_SDK_VERSION(SDK_VERSION);

/*
 * ATA host-controller task-file registers (byte wide), based at 0xBD700000.
 * Offsets confirmed from the retail driver's accesses.
 */
#define ATA_HW_BASE             0xBD700000
#define ATA_AHB_BASE            0xBD600000

#define ATA_REG_ERROR           0x01    /* error register (read)                 */
#define ATA_REG_DEVICE          0x06    /* device / head select                  */
#define ATA_REG_STATUS          0x07    /* primary command / status register     */
#define ATA_REG_ALT_STATUS      0x0E    /* alternate status / device control     */

#define ATA_HW8(off)            (*(volatile u8 *)(ATA_HW_BASE + (off)))

/* ATA status register bits. */
#define ATA_STATUS_ERR          0x01    /* error                                 */
#define ATA_STATUS_BSY          0x80    /* busy                                  */

/*
 * Driver-specific error codes (facility 0x80211xxx). These are not part of the
 * public UMD error set in umd_error.h; names are inferred from usage.
 */
#define SCE_ATA_ERROR_NOT_ACTIVE        0x8021101C  /* clk/io not acquired       */

/* clk/io enable selector bits (see ata.h). */

/**
 * The global driver context. It lives in a single ~0xF8 byte data object; the
 * field offsets below match the retail layout. Many members are still being
 * reverse engineered and are kept as reserved padding so the offsets line up.
 */
typedef struct {
    s32 unk00;              /* 0x00 - initialised to -1                          */
    u8  reserved04[0x3C];   /* 0x04                                              */
    u8  drive[0x40];        /* 0x40 - per-drive block (sceAta_driver_D225B43E)   */
    s32 clkIoRefCount;      /* 0x80 - clk/io acquisition count                   */
    s32 unk84;              /* 0x84                                              */
    u8  reserved88[0x3C];   /* 0x88                                              */
    s32 unkC4;              /* 0xC4                                              */
    s32 unkC8;              /* 0xC8                                              */
    u32 ahbCmd;             /* 0xCC - AHB bus-setup descriptor                   */
    u32 ahbD0;              /* 0xD0                                              */
    u32 ahbD4;              /* 0xD4                                              */
    u32 ahbD8;              /* 0xD8                                              */
    u32 ahbDC;              /* 0xDC                                              */
    u32 ahbE0;              /* 0xE0                                              */
    u32 ahbE4;              /* 0xE4                                              */
    u8  reservedE8[0x0C];   /* 0xE8                                              */
    s32 unkF4;              /* 0xF4                                              */
} SceAtaContext;

static SceAtaContext g_ata = { .unk00 = -1 };

/*
 * Progressive back-off delays (in microseconds) used while polling the busy
 * bit. The retail driver indexes this table by (iteration / divisor), clamping
 * to the last entry.
 */
static const s32 g_ataBusyDelay[14] = {
    10, 10, 50, 10000, 30000, 10000, 20000, 50000, 80000, 100000, 100000,
    200000, 500000, 800000,
};

/* ------------------------------------------------------------------------- */
/* Clock / I/O bring-up                                                      */
/* ------------------------------------------------------------------------- */

s32 sceAtaEnableClkIo(s32 flags)
{
    sceSysregAtaResetDisable();

    if (flags == SCE_ATA_CLKIO_ALL) {
        sceSysregAtaBusClockEnable();
        sceSysregAtaClkEnable();
        sceSysregAtaIoEnable();
        return 0;
    }
    if (flags & SCE_ATA_CLKIO_BUS_CLOCK) {
        sceSysregAtaBusClockEnable();
        if (flags & SCE_ATA_CLKIO_CLOCK) {
            sceSysregAtaClkEnable();
            if (flags & SCE_ATA_CLKIO_IO)
                sceSysregAtaIoEnable();
        }
    }
    return 0;
}

s32 sceAtaDisableClkIo(s32 flags)
{
    if (flags == SCE_ATA_CLKIO_ALL) {
        sceSysregAtaIoDisable();
        sceSysregAtaClkDisable();
        sceSysregAtaBusClockDisable();
        return 0;
    }
    if (flags & SCE_ATA_CLKIO_IO) {
        sceSysregAtaIoDisable();
        if (flags & SCE_ATA_CLKIO_CLOCK) {
            sceSysregAtaClkDisable();
            if (flags & SCE_ATA_CLKIO_BUS_CLOCK)
                sceSysregAtaBusClockDisable();
        }
    }
    return 0;
}

/**
 * Return the per-drive context block for the given device, or NULL for any
 * device other than 0.
 */
void *sceAta_driver_D225B43E(s32 device)
{
    if (device == 0)
        return &g_ata.drive;
    return NULL;
}

/**
 * Acquire the ATA controller: if it was not already powered, enable every
 * clock/I/O block and hand back the drive context.
 */
void *sceAta_driver_93380AE8(s32 device)
{
    void *drive = NULL;

    if (g_ata.clkIoRefCount <= 0) {
        g_ata.clkIoRefCount++;
        if (sceAtaEnableClkIo(SCE_ATA_CLKIO_ALL) == 0)
            drive = sceAta_driver_D225B43E(device);
    }
    return drive;
}

/**
 * Release the ATA controller: on the final release the clocks/I/O are disabled.
 */
s32 sceAta_driver_59FCB60A(s32 flags)
{
    s32 count = g_ata.clkIoRefCount;

    if (count - 1 < 0)
        return SCE_ATA_ERROR_NOT_ACTIVE;
    if (count - 1 == 0) {
        g_ata.clkIoRefCount = count - 1;
        return sceAtaDisableClkIo(flags);
    }
    g_ata.clkIoRefCount = count - 1;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Bus busy polling                                                          */
/* ------------------------------------------------------------------------- */

s32 sceAtaWaitBusBusy1(void)
{
    s32 i;

    for (i = 0; i < 200; i++) {
        s8 status = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

        if (status >= 0)                            /* BSY clear */
            return 0;
        if (status & ATA_STATUS_ERR)
            return status;

        sceKernelDelayThread(g_ataBusyDelay[i / 15]);
    }

    Kprintf("%s: %s: TIMEOUT: ASTAT_DCTL=0x%08x, ERR=0x%08x\n", "ata: ",
        "sceAtaWaitBusBusy1", ATA_HW8(ATA_REG_ALT_STATUS) & 0xFF,
        ATA_HW8(ATA_REG_ERROR) & 0xFF);
    return SCE_ERROR_ERRNO_ETIMEDOUT;
}

s32 sceAtaWaitBusBusy2(void)
{
    s32 i;

    for (i = 0; i < 200; i++) {
        s8 status = (s8)ATA_HW8(ATA_REG_STATUS);

        if (status >= 0)                            /* BSY clear */
            return 0;
        if (status & ATA_STATUS_ERR)
            return status;

        sceKernelDelayThread(g_ataBusyDelay[i / 16]);
    }

    Kprintf("%s: %s: TIMEOUT: ASTAT_DCTL=0x%08x, ERR=0x%08x\n", "ata: ",
        "sceAtaWaitBusBusy2", ATA_HW8(ATA_REG_STATUS) & 0xFF,
        ATA_HW8(ATA_REG_ERROR) & 0xFF);
    return SCE_ERROR_ERRNO_ETIMEDOUT;
}

/**
 * Select the active device on the ATA bus. If the requested device differs from
 * the one currently selected, the device-select register is updated and the bus
 * is allowed to settle (400ns) before waiting for it to become ready.
 */
s32 sceAtaSelectDevice(s32 device)
{
    s32 d = (s8)device;
    s32 reg;
    s32 cur;
    s32 val;

    sceAtaWaitBusBusy1();

    reg = ATA_HW8(ATA_REG_DEVICE);
    cur = (reg >> 4) & 1;
    val = ((reg >> 4) & 0xF) | (d << 4);

    if (cur != d) {
        ATA_HW8(ATA_REG_DEVICE) = (s8)val;

        /* 400ns settle: read the alternate status register a few times. */
        (void)ATA_HW8(ATA_REG_ALT_STATUS);
        (void)ATA_HW8(ATA_REG_ALT_STATUS);
        (void)ATA_HW8(ATA_REG_ALT_STATUS);

        sceAtaWaitBusBusy2();
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* TODO: reverse engineer the remaining exports.                             */
/* ------------------------------------------------------------------------- */

s32 sceAtaSetDriveStat(s32 arg0) { (void)arg0; return 0; }
s32 sceAtaClearDriveStat(void) { return 0; }
s32 sceAtaClearIntrStateFlag(void) { return 0; }
s32 sceAtaAhbSetupBus(void) { return 0; }
s32 sceAtaScanDevice(void) { return 0; }
s32 sceAtaExecPacketCmd(void) { return 0; }

s32 sceAta_driver_01B3A40B(void) { return 0; }
s32 sceAta_driver_0DBF2E8B(void) { return 0; }
s32 sceAta_driver_0DE2AB0F(void) { return 0; }
s32 sceAta_driver_137694B8(void) { return 0; }
s32 sceAta_driver_1C81BDE8(void) { return 0; }
s32 sceAta_driver_24AD2A7A(void) { return 0; }
s32 sceAta_driver_250C0EAE(void) { return 0; }
s32 sceAta_driver_2F774AE3(void) { return 0; }
s32 sceAta_driver_2F7BE141(void) { return 0; }
s32 sceAta_driver_30BFEDC3(void) { return 0; }
s32 sceAta_driver_3265D064(void) { return 0; }
s32 sceAta_driver_33E53775(void) { return 0; }
s32 sceAta_driver_3F4388F8(void) { return 0; }
s32 sceAta_driver_4222D6F3(void) { return 0; }
s32 sceAta_driver_47B8CD42(void) { return 0; }
s32 sceAta_driver_489DDBE8(void) { return 0; }
s32 sceAta_driver_4D225674(void) { return 0; }
s32 sceAta_driver_51844CB6(void) { return 0; }
s32 sceAta_driver_52F330AB(void) { return 0; }
s32 sceAta_driver_591F4A01(void) { return 0; }
s32 sceAta_driver_5DBACD0F(void) { return 0; }
s32 sceAta_driver_5E3C6F4E(void) { return 0; }
s32 sceAta_driver_61368F99(void) { return 0; }
s32 sceAta_driver_649D9DC2(void) { return 0; }
s32 sceAta_driver_682ADF9A(void) { return 0; }
s32 sceAta_driver_80FFF6B3(void) { return 0; }
s32 sceAta_driver_8B32C14C(void) { return 0; }
s32 sceAta_driver_96B01017(void) { return 0; }
s32 sceAta_driver_A06499E5(void) { return 0; }
s32 sceAta_driver_A52D77C0(void) { return 0; }
s32 sceAta_driver_A6EF2040(void) { return 0; }
s32 sceAta_driver_AAAE466C(void) { return 0; }
s32 sceAta_driver_AC5755D8(void) { return 0; }
s32 sceAta_driver_B13F6489(void) { return 0; }
s32 sceAta_driver_B4D5F4FE(void) { return 0; }
s32 sceAta_driver_B624B950(void) { return 0; }
s32 sceAta_driver_BE6261DA(void) { return 0; }
s32 sceAta_driver_C144826E(void) { return 0; }
s32 sceAta_driver_C344D497(void) { return 0; }
s32 sceAta_driver_D530C7D2(void) { return 0; }
s32 sceAta_driver_E0851D1A(void) { return 0; }
s32 sceAta_driver_EE230A74(void) { return 0; }
s32 sceAta_driver_FB95A220(void) { return 0; }

s32 module_start(SceSize args, void *argp);

s32 module_start(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    return 0;
}
