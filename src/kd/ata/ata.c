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

#include <common_imp.h>
#include <interruptman.h>
#include <threadman_kernel.h>
#include <lowio_sysreg.h>
#include <ata.h>

/* Kprintf / sceKernelDipsw live in the KDebugForKernel library. */
void Kprintf(const char *format, ...);
s32 sceKernelDipsw(u32 reg);

SCE_MODULE_INFO("sceATA_ATAPI_driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP |
    SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 4);
SCE_SDK_VERSION(SDK_VERSION);

/*
 * ATA host-controller task-file registers (byte wide), based at 0xBD700000.
 * Offsets confirmed from the retail driver's accesses.
 */
#define ATA_HW_BASE             0xBD700000
#define ATA_AHB_BASE            0xBD600000

#define ATA_REG_DATA            0x00    /* 16-bit PIO data port                  */
#define ATA_REG_ERROR           0x01    /* error register (read)                 */
#define ATA_REG_FEATURE         0x01    /* feature register (write)              */
#define ATA_REG_INT_REASON      0x02    /* ATAPI interrupt reason (sector count) */
#define ATA_REG_LBA_LOW         0x03    /* LBA low (sector number)               */
#define ATA_REG_LBA_MID         0x04    /* LBA mid / ATAPI byte-count low        */
#define ATA_REG_LBA_HIGH        0x05    /* LBA high / ATAPI byte-count high       */
#define ATA_REG_DEVICE          0x06    /* device / head select                  */
#define ATA_REG_STATUS          0x07    /* primary status register (read)        */
#define ATA_REG_COMMAND         0x07    /* command register (write)              */
#define ATA_REG_DATA_RESET      0x08    /* UMD data-port reset strobe            */
#define ATA_REG_ALT_STATUS      0x0E    /* alternate status / device control     */

#define ATA_HW8(off)            (*(volatile u8 *)(ATA_HW_BASE + (off)))
#define ATA_HW16(off)           (*(volatile u16 *)(ATA_HW_BASE + (off)))

/*
 * AHB-side host-controller registers (32-bit) based at 0xBD600000. These drive
 * the bus timing and the controller's reset / interrupt lines. The individual
 * meanings below are inferred from how the retail driver programs them.
 */
#define ATA_AHB(off)            HW(ATA_AHB_BASE + (off))

#define ATA_AHB_REG00           0x00    /* controller data / status mirror       */
#define ATA_AHB_IOTIM           0x04    /* I/O access timing                     */
#define ATA_AHB_RESET           0x10    /* controller reset / enable strobe      */
#define ATA_AHB_UDMATIM         0x14    /* transfer-mode (UDMA) timing           */
#define ATA_AHB_PIOTIM          0x1C    /* PIO / register access timing          */
#define ATA_AHB_DMACFG          0x34    /* DMA transfer configuration            */
#define ATA_AHB_REG38           0x38    /* controller configuration              */
#define ATA_AHB_CTRL            0x40    /* controller control / status           */
#define ATA_AHB_INTMASK         0x44    /* interrupt mask                        */

/* ATA status register bits. */
#define ATA_STATUS_ERR          0x01    /* error                                 */
#define ATA_STATUS_DRQ          0x08    /* data request                          */
#define ATA_STATUS_BSY          0x80    /* busy                                  */

/* ATAPI interrupt-reason register bits. */
#define ATA_INT_REASON_CD       0x01    /* command / data                        */
#define ATA_INT_REASON_IO       0x02    /* input / output                        */
#define ATA_INT_REASON_REL      0x04    /* release                               */

/* Device-control register bits (written to ATA_REG_ALT_STATUS). */
#define ATA_DEVCTL_SRST         0x04    /* software reset                        */

/*
 * Driver-specific error codes (facility 0x80211xxx). These are not part of the
 * public UMD error set in umd_error.h; names are inferred from usage.
 */
#define SCE_ATA_ERROR_NOT_ACTIVE        0x8021101C  /* clk/io not acquired       */
#define SCE_ATA_ERROR_UNSUPPORTED       0x80211004  /* unsupported bus setup     */
#define SCE_ATA_ERROR_NO_DEVICE         0x80211009  /* no drive for this device  */

/* clk/io enable selector bits (see ata.h). */

/**
 * Per-drive block returned by sceAtaGetAtaDrive. 0x40 bytes; only the
 * status word at offset 0x04 is understood so far.
 */
typedef struct {
    u32 unk00;              /* 0x00                                              */
    u32 stat;              /* 0x04 - driver status flags (Set/ClearDriveStat)   */
    u8  reserved08[0x38];   /* 0x08                                              */
} SceAtaDrive;

/**
 * A registered driver callback: handler function, a user argument and the gp
 * value to restore before invoking it. 0x0C bytes.
 */
typedef struct {
    void *func;             /* 0x00 - handler function                           */
    s32   arg;              /* 0x04 - user argument                              */
    s32   gp;               /* 0x08 - gp to restore for the handler              */
} SceAtaCallback;

/**
 * The global driver context. It lives in a single ~0xF8 byte data object; the
 * field offsets below match the retail layout. Many members are still being
 * reverse engineered and are kept as reserved padding so the offsets line up.
 */
typedef struct {
    s32 driveType;          /* 0x00 - -1 unknown, 0 UMD, else DVD (Is*Drive)     */
    u8  reserved04[0x3C];   /* 0x04                                              */
    SceAtaDrive drive;      /* 0x40 - per-drive block (sceAtaGetAtaDrive)        */
    s32 clkIoRefCount;      /* 0x80 - clk/io acquisition count                   */
    void *handlerFunc;      /* 0x84 - handler (B13F6489 set / A6EF2040 clear)    */
    s32   handlerGp;        /* 0x88 - gp for the handler                         */
    SceAtaCallback cb[4];   /* 0x8C - event callbacks (0x8C/0x98/0xA4/0xB0)      */
    void *cb5Func;          /* 0xBC - extra callback func (C144826E)             */
    s32   cb5Gp;            /* 0xC0 - gp for the extra callback                  */
    s32 unkC4;              /* 0xC4                                              */
    u32 intrStateFlag;      /* 0xC8 - interrupt-state flag word (Set/Clear/Get)  */
    u32 ahbCmd;             /* 0xCC - AHB bus-setup descriptor                   */
    u32 ahbD0;              /* 0xD0                                              */
    u32 ahbD4;              /* 0xD4                                              */
    u32 ahbD8;              /* 0xD8                                              */
    u32 ahbDC;              /* 0xDC                                              */
    u32 ahbE0;              /* 0xE0                                              */
    u32 ahbE4;              /* 0xE4                                              */
    u8  reservedE8[0x0C];   /* 0xE8                                              */
    s32 timeoutFired;       /* 0xF4 - set by the timeout alarm handler           */
} SceAtaContext;

static SceAtaContext g_ata = { .driveType = -1 };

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
/* Command timeout (one-shot alarm)                                          */
/* ------------------------------------------------------------------------- */

/** Alarm callback: flag the pending command as timed out. Never reschedules. */
static SceUInt ataTimeoutHandler(void *common)
{
    *(s32 *)common = 1;
    return 0;
}

/** Arm the command-timeout alarm (microseconds) and return its id. */
static SceUID ataStartTimeout(u32 usec)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.timeoutFired = 0;
    sceKernelCpuResumeIntr(intr);

    return sceKernelSetAlarm(usec, ataTimeoutHandler, &g_ata.timeoutFired);
}

/** Cancel the command-timeout alarm. */
static void ataStopTimeout(SceUID alarmId)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.timeoutFired = 0;
    sceKernelCpuResumeIntr(intr);

    sceKernelCancelAlarm(alarmId);
}

/** Non-zero once the command-timeout alarm has fired. */
static s32 ataTimedOut(void)
{
    return g_ata.timeoutFired;
}

void *sceAtaGetAtaDrive(s32 device);
s32 sceAtaIsUmdDrive(void);

/**
 * Called from the command wait loops: if this is a UMD drive and an event is
 * pending, run the registered handler (with its own gp). Returns 0 to keep
 * waiting, otherwise an ATA error describing why the wait should stop.
 */
static s32 ataServiceDrive(s32 device)
{
    SceAtaDrive *drive;
    s32 stat;

    if (!sceAtaIsUmdDrive())
        return 0;

    drive = (SceAtaDrive *)sceAtaGetAtaDrive(device);
    stat = (drive == NULL) ? (s32)SCE_ATA_ERROR_NO_DEVICE : (s32)drive->stat;

    if (stat == (s32)SCE_ATA_ERROR_NO_DEVICE || (stat & 0x10)) {
        if (g_ata.intrStateFlag & 0xF)
            return 0x80211020;
        return 0;
    }

    if ((g_ata.unkC4 & 2) == 0)
        return 0;
    if (g_ata.intrStateFlag & 0xD)
        return 0x80210003;

    if (g_ata.handlerFunc != NULL) {
        /* volatile: force the caller's gp to be spilled before the swap so it
         * survives the cross-module handler call and is restored afterwards. */
        volatile s32 oldGp = pspSetGp(g_ata.handlerGp);
        s32 handled;

        handled = ((s32 (*)(void *))g_ata.handlerFunc)(&g_ata.handlerFunc);
        pspSetGp(oldGp);

        if (handled != 0)
            return 0;
    }
    return 0x80210003;
}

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
    /*
     * Retail rejects any selective request that does not at least start at the
     * bus clock: if SCE_ATA_CLKIO_BUS_CLOCK (0x10) is clear it returns the
     * unsupported-flags error without touching the clock tree.
     */
    if (!(flags & SCE_ATA_CLKIO_BUS_CLOCK))
        return 0x8021101D;

    sceSysregAtaBusClockEnable();
    if (flags & SCE_ATA_CLKIO_CLOCK) {
        sceSysregAtaClkEnable();
        if (flags & SCE_ATA_CLKIO_IO)
            sceSysregAtaIoEnable();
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
    /*
     * Mirror image of the enable path: a selective teardown must start at the
     * I/O block (SCE_ATA_CLKIO_IO, 0x40); if that bit is clear retail returns
     * the unsupported-flags error and leaves the clocks running.
     */
    if (!(flags & SCE_ATA_CLKIO_IO))
        return 0x8021101D;

    sceSysregAtaIoDisable();
    if (flags & SCE_ATA_CLKIO_CLOCK) {
        sceSysregAtaClkDisable();
        if (flags & SCE_ATA_CLKIO_BUS_CLOCK)
            sceSysregAtaBusClockDisable();
    }
    return 0;
}

/**
 * Return the per-drive context block for the given device, or NULL for any
 * device other than 0.
 */
void *sceAtaGetAtaDrive(s32 device)
{
    if (device == 0)
        return &g_ata.drive;
    return NULL;
}

/**
 * Acquire the ATA controller: if it was not already powered, enable every
 * clock/I/O block and hand back the drive context.
 */
void *sceAtaStart(s32 device)
{
    void *drive = NULL;

    if (g_ata.clkIoRefCount <= 0) {
        g_ata.clkIoRefCount++;
        if (sceAtaEnableClkIo(SCE_ATA_CLKIO_ALL) == 0)
            drive = sceAtaGetAtaDrive(device);
    }
    return drive;
}

/**
 * Release the ATA controller: on the final release the clocks/I/O are disabled.
 */
s32 sceAtaStop(s32 flags)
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

        if (status >= 0) {                          /* BSY clear */
            if (status & ATA_STATUS_ERR)            /* ...but ERR latched */
                return 0x8021100F;
            return 0;
        }
        if (status & ATA_STATUS_ERR)                /* BSY still set + ERR */
            return 0x8021100F;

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

        if (status >= 0) {                          /* BSY clear */
            if (status & ATA_STATUS_ERR)            /* ...but ERR latched */
                return 0x8021100F;
            return 0;
        }
        if (status & ATA_STATUS_ERR)                /* BSY still set + ERR */
            return 0x8021100F;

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
/* Per-drive status flags                                                    */
/* ------------------------------------------------------------------------- */

/** OR the given flags into the drive's status word (interrupts disabled). */
void sceAtaSetDriveStat(s32 device, u32 stat)
{
    s32 intr = sceKernelCpuSuspendIntr();
    SceAtaDrive *drive = sceAtaGetAtaDrive(device);

    if (drive != NULL)
        drive->stat |= stat;

    sceKernelCpuResumeIntr(intr);
}

/** Clear the given flags from the drive's status word (interrupts disabled). */
void sceAtaClearDriveStat(s32 device, u32 stat)
{
    s32 intr = sceKernelCpuSuspendIntr();
    SceAtaDrive *drive = sceAtaGetAtaDrive(device);

    if (drive != NULL)
        drive->stat &= ~stat;

    sceKernelCpuResumeIntr(intr);
}

/* ------------------------------------------------------------------------- */
/* AHB bus / transfer-mode timing set-up                                     */
/* ------------------------------------------------------------------------- */

/*
 * The transfer-mode timing selector. The bus-setup descriptor's "command" word
 * picks one of three timing families; within each the mode index (0..4) selects
 * a timing word that is written to the UDMA timing register. Out-of-range mode
 * indices fall back to the family's default entry.
 */
static void ataSetTimingFamily0(s32 mode)       /* retail @0x24a8 */
{
    u32 v;

    switch (mode) {
    case 0:  v = 0x01080F0E; break;
    case 2:  v = 0x01011301; break;
    case 3:  v = 0x01010503; break;
    case 4:  v = 0x01010401; break;
    case 1:
    default: v = 0x01080E01; break;
    }
    ATA_AHB(ATA_AHB_UDMATIM) = v;
    pspSync();
}

static void ataSetTimingFamily1(s32 mode)       /* retail @0x2434 */
{
    u32 v;

    switch (mode) {
    case 0:  v = 0x01050B0A; break;
    case 2:  v = 0x00010D01; break;
    case 3:  v = 0x00010302; break;
    case 4:  v = 0x00010301; break;
    case 1:
    default: v = 0x01050A01; break;
    }
    ATA_AHB(ATA_AHB_UDMATIM) = v;
    pspSync();
}

static void ataSetTimingFamily2(s32 mode)       /* retail @0x23c4 */
{
    u32 v;

    switch (mode) {
    case 1:  v = 0x00020900; break;
    case 2:  v = 0x00010900; break;
    case 3:  v = 0x00010201; break;
    case 4:  v = 0x00010200; break;
    case 0:
    default: v = 0x01030906; break;
    }
    ATA_AHB(ATA_AHB_UDMATIM) = v;
    pspSync();
}

static void ataSetXferTiming(s32 family, s32 mode)      /* retail @0x206c */
{
    switch (family) {
    case 0:  ataSetTimingFamily0(mode); break;
    case 2:  ataSetTimingFamily2(mode); break;
    case 1:
    default: ataSetTimingFamily1(mode); break;
    }
}

/* PIO / register-access timing: a 2-D table keyed by (command, mode). */
static void ataSetPioTiming(s32 cmd, s32 mode)          /* retail @0x20cc */
{
    u32 v;

    switch (cmd) {
    case 0:
        switch (mode) {
        case 1:  v = 0x01010503; break;
        case 2:  v = 0x01010402; break;
        default: v = 0x01080E10; break;
        }
        break;
    case 2:
        switch (mode) {
        case 1:  v = 0x00000201; break;
        case 2:  v = 0x00000200; break;
        default: v = 0x00010707; break;
        }
        break;
    case 1:
    default:
        switch (mode) {
        case 1:  v = 0x01010303; break;
        case 2:  v = 0x01010301; break;
        default: v = 0x00020A0C; break;
        }
        break;
    }
    ATA_AHB(ATA_AHB_PIOTIM) = v;
    pspSync();
}

/* I/O access timing register. */
static void ataSetIoTiming(s32 cmd, s32 mode, s32 width)        /* retail @0x21a8 */
{
    u32 v = (mode != 0) ? 0x04020002 : 0x03020002;

    switch (width) {
    case 1:  v |= 0x4000; break;
    case 2:  v |= 0x8000; break;
    case 3:  v |= 0xC000; break;
    default: v &= ~0xC000u; break;      /* width 0 or >= 4: clear the field */
    }
    if (cmd != 0)
        v &= ~0x01000000u;
    else
        v |= 0x01000000u;
    ATA_AHB(ATA_AHB_IOTIM) = v;
    pspSync();
}

/* DMA transfer configuration register. */
static void ataSetDmaTiming(s32 cmd, s32 enable, s32 active)    /* retail @0x1fd8 */
{
    u32 reg = ATA_AHB(ATA_AHB_DMACFG);

    if (enable != 0 && active != 0) {
        s32 n;

        if (cmd <= 0)
            n = 1;
        else if (cmd < 80)
            n = cmd + 1;
        else
            n = 80;
        ATA_AHB(ATA_AHB_DMACFG) = (reg | 0x300) | ((u32)n << 24);
        pspSync();
    } else {
        ATA_AHB(ATA_AHB_DMACFG) = reg & ~0x300u;
    }
}

static s32 ataAhbBusUnsupported(u32 cmd)                /* retail @0x22b8 */
{
    (void)cmd;
    return SCE_ATA_ERROR_UNSUPPORTED;
}

/**
 * Program the host controller's bus timing from the descriptor previously
 * stored by sceAtaAhbSetAtaBlock. Selects transfer-mode, DMA, PIO and I/O
 * timings according to the descriptor's command / flag words.
 */
s32 sceAtaAhbSetupBus(void)
{
    u32 flags;

    ataSetXferTiming((s32)g_ata.ahbCmd, (s32)g_ata.ahbD0);

    if (g_ata.ahbD8 != 0)
        ataSetDmaTiming((s32)g_ata.ahbD8, 1, 2);
    else
        ataSetDmaTiming(0, 0, 0);

    flags = g_ata.ahbD4;
    if (flags & 0x20) {
        ataSetPioTiming((s32)g_ata.ahbCmd, (s32)(flags & 0x7));
        ataSetIoTiming((s32)g_ata.ahbDC, (s32)g_ata.ahbE0, (s32)g_ata.ahbE4);
        return 0;
    }
    if (flags & 0x40)
        return ataAhbBusUnsupported(g_ata.ahbCmd);

    ataSetIoTiming((s32)g_ata.ahbDC, (s32)g_ata.ahbE0, (s32)g_ata.ahbE4);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Bus-setup descriptor accessors and controller register pokes             */
/* ------------------------------------------------------------------------- */

/** Store the bus-setup descriptor used by sceAtaAhbSetupBus. */
void sceAtaAhbSetAtaBlock(u32 arg0, u32 arg1, u32 arg2, u32 arg3,
    u32 arg4, u32 arg5)
{
    g_ata.ahbD0 = arg0;
    g_ata.ahbD4 = arg1;
    g_ata.ahbD8 = arg2;
    g_ata.ahbDC = arg3;
    g_ata.ahbE0 = arg4;
    g_ata.ahbE4 = arg5;
}

/** Return a pointer to the bus-setup descriptor block. */
void *sceAtaAhbGetAtaBlock(void)
{
    return &g_ata.ahbCmd;
}

/** Assert the controller reset / disable strobe. */
void sceAtaAhbIDEResetAssert(void)
{
    pspSync();
    ATA_AHB(ATA_AHB_RESET) = 0;
    pspSync();
}

/** Release the controller reset / enable strobe. */
void sceAtaAhbIDEResetNegate(void)
{
    pspSync();
    ATA_AHB(ATA_AHB_RESET) = 1;
    pspSync();
}

/** Set the controller interrupt mask (high 16 bits = inverted argument). */
void sceAtaAhbEnableIntr(u32 mask)
{
    pspSync();
    ATA_AHB(ATA_AHB_INTMASK) = ~mask & 0xFFFF0000;
    pspSync();
}

/** Read the controller control / status register. */
s32 sceAtaAhbGetAHBusMaster(u32 *out)
{
    if (out == NULL)
        return 0x800001FF;
    *out = ATA_AHB(ATA_AHB_CTRL);
    return 0;
}

/** Program the fixed controller configuration word. */
void sceAtaAhbSetAHBMasterCtl(void)
{
    ATA_AHB(ATA_AHB_REG38) = 0x00010100;
    pspSync();
}

/**
 * Set or clear the control register's enable bit, gated on its ready bit. When
 * clearing, the acknowledge is re-issued while the ready bit remains set.
 */
s32 sceAtaAhbSetAHBusMaster(s32 enable)
{
    u32 reg = ATA_AHB(ATA_AHB_CTRL);

    if (enable != 0) {
        if ((reg & 0x2) == 0)
            ATA_AHB(ATA_AHB_CTRL) = ATA_AHB(ATA_AHB_CTRL) | 0x1;
    } else if (reg & 0x2) {
        ATA_AHB(ATA_AHB_CTRL) = ATA_AHB(ATA_AHB_CTRL) & ~0x1u;
        if (ATA_AHB(ATA_AHB_CTRL) & 0x2)
            ATA_AHB(ATA_AHB_CTRL) = ATA_AHB(ATA_AHB_CTRL) & ~0x1u;
    }
    pspSync();
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Interrupt-state flag word and context accessors                           */
/* ------------------------------------------------------------------------- */

/** OR bits into the interrupt-state flag word (interrupts disabled). */
void sceAtaSetIntrStateFlag(u32 flags)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.intrStateFlag |= flags;
    sceKernelCpuResumeIntr(intr);
}

/** Clear bits from the interrupt-state flag word (interrupts disabled). */
void sceAtaClearIntrStateFlag(u32 flags)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.intrStateFlag &= ~flags;
    sceKernelCpuResumeIntr(intr);
}

/** Read the interrupt-state flag word. */
u32 sceAtaGetIntrStateFlag(void)
{
    return g_ata.intrStateFlag;
}

/** Return a pointer to the handler/callback registration table (0x84). */
void *sceAtaGetAtaCallBack(void)
{
    return &g_ata.handlerFunc;
}

/** Store the context field at 0xC4. */
void sceAtaSetIntrFlag(s32 value)
{
    g_ata.unkC4 = value;
}

/** Read the context field at 0xC4. */
s32 sceAtaGetIntrFlag(void)
{
    return g_ata.unkC4;
}

/** No-op in the retail driver. */
void sceAtaDisplayReqSense(void)
{
}

/* ------------------------------------------------------------------------- */
/* Handler / event-callback registration                                     */
/* ------------------------------------------------------------------------- */

/** Register the primary handler (func + its gp), interrupts disabled. */
void sceAtaRegisterMediumPresentCallBack(void *func)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.handlerFunc = func;
    g_ata.handlerGp = pspGetGp();
    sceKernelCpuResumeIntr(intr);
}

/** Clear the primary handler registration. */
void sceAta_driver_A6EF2040(void)
{
    g_ata.handlerFunc = NULL;
    g_ata.handlerGp = 0;
}

/** Register event callback 0 (func + arg + gp), interrupts disabled. */
s32 sceAtaSetDeviceIntr(void *func, s32 arg)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.cb[0].func = func;
    g_ata.cb[0].arg = arg;
    g_ata.cb[0].gp = pspGetGp();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/** Register event callback 1 (func + arg + gp), interrupts disabled. */
s32 sceAtaSetDescriptorTableIntr(void *func, s32 arg)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.cb[1].func = func;
    g_ata.cb[1].arg = arg;
    g_ata.cb[1].gp = pspGetGp();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/** Register event callback 2 (func + arg + gp), interrupts disabled. */
s32 sceAtaSetIordyIntr(void *func, s32 arg)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.cb[2].func = func;
    g_ata.cb[2].arg = arg;
    g_ata.cb[2].gp = pspGetGp();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/** Register event callback 3 (func + arg + gp), interrupts disabled. */
s32 sceAtaSetBusErrorIntr(void *func, s32 arg)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.cb[3].func = func;
    g_ata.cb[3].arg = arg;
    g_ata.cb[3].gp = pspGetGp();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Drive-state queries                                                       */
/* ------------------------------------------------------------------------- */

/** Register the extra driver callback (func + gp), interrupts disabled. */
s32 sceAtaSetCreatAtapiCmd(void *func)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_ata.cb5Func = func;
    g_ata.cb5Gp = pspGetGp();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/** Return the drive's status word, or an error if the device is absent. */
s32 sceAtaGetDriveStat(s32 device)
{
    SceAtaDrive *drive = sceAtaGetAtaDrive(device);

    if (drive == NULL)
        return SCE_ATA_ERROR_NO_DEVICE;
    return drive->stat;
}

/** Return the "normal" status bit (bit 4) of the drive, or an error. */
s32 sceAtaIsNormalDriveStat(s32 device)
{
    SceAtaDrive *drive = sceAtaGetAtaDrive(device);

    if (drive == NULL)
        return SCE_ATA_ERROR_NO_DEVICE;
    return (drive->stat >> 4) & 1;
}

/** Return the "readable" status bit (bit 5) of the drive, or an error. */
s32 sceAtaIsReadableDriveStat(s32 device)
{
    SceAtaDrive *drive = sceAtaGetAtaDrive(device);

    if (drive == NULL)
        return SCE_ATA_ERROR_NO_DEVICE;
    return (drive->stat >> 5) & 1;
}

/** Non-zero if the current medium is a UMD (drive type 0). */
s32 sceAtaIsUmdDrive(void)
{
    return g_ata.driveType == 0;
}

/** Return the drive-type flag (non-zero for a DVD drive). */
s32 sceAtaIsDvdDrive(void)
{
    return g_ata.driveType;
}

/* ------------------------------------------------------------------------- */
/* Device scan / readiness                                                   */
/* ------------------------------------------------------------------------- */

/*
 * Classify the drive from the signature registers left in the task file after a
 * soft reset, and record the result in the caller's context block.  Retail
 * 0x1e14.  The ATA/ATAPI signature is:
 *   sector-count == 1 && LBA-low == 1  (otherwise the drive is absent), and
 *   LBA-mid:LBA-high == 0xEB:0x14 for ATAPI (type 2) or 0x00:0x00 for ATA
 *   (type 1); anything else is "none" (type 0).
 * Field use (the layout the retail helper writes):
 *   ctx->device        (byte 0) <- selected device index ((DEVICE >> 4) & 1)
 *   ctx->reserved01[0] (byte 1) <- signature type 0/1/2
 *   *(u32 *)&ctx->reserved01[3] (word @ +4) <- cleared on the not-ready paths
 */
static s32 ataProbeDrive(SceAtaCtx *ctx)
{
    u8 sectorCnt = ATA_HW8(ATA_REG_INT_REASON);  /* reg 2 */
    u8 lbaLow    = ATA_HW8(ATA_REG_LBA_LOW);      /* reg 3 */
    u8 lbaMid    = ATA_HW8(ATA_REG_LBA_MID);      /* reg 4 */
    u8 lbaHigh   = ATA_HW8(ATA_REG_LBA_HIGH);     /* reg 5 */
    u8 devHead   = ATA_HW8(ATA_REG_DEVICE);       /* reg 6 */

    if (sectorCnt != 1 || lbaLow != 1) {
        ctx->device = (u8)-1;
        *(u32 *)(void *)&ctx->reserved01[3] = 0;
        ctx->reserved01[0] = 0;
        return 0x80211003;
    }

    if (lbaMid == 0x14 && lbaHigh == 0xEB)
        ctx->reserved01[0] = 2;         /* ATAPI, signature 0xEB14 */
    else if (lbaMid == 0 && lbaHigh == 0)
        ctx->reserved01[0] = 1;         /* ATA, signature 0x0000   */
    else
        ctx->reserved01[0] = 0;

    if (ctx->reserved01[0] == 0) {
        *(u32 *)(void *)&ctx->reserved01[3] = 0;
        return 0x80211003;
    }

    ctx->device = (u8)((devHead >> 4) & 1);
    sceAtaSetDriveStat((devHead >> 4) & 1, 1);
    return 0;
}

/*
 * Reset-and-probe the drive.  Waits for the controller to leave BSY, classifies
 * the attached device (ataProbeDrive), then waits once more.  Retail 0xcc0.
 */
s32 sceAtaScanDevice(SceAtaCtx *ctx)
{
    s32 ret;

    if (ctx == NULL)
        return 0x80010016;

    do {
        ret = sceAtaWaitBusBusy2();
    } while (ret == (s32)0x80010074);
    if (ret != 0)
        return ret;

    ret = ataProbeDrive(ctx);
    if (ret != 0)
        return ret;

    do {
        ret = sceAtaWaitBusBusy2();
    } while (ret == (s32)0x80010074);
    return ret;
}

s32 sceAtaGetByteLimitCount(u32 count);     /* defined below */
s32 sceAtaWaitBusBusyIE(void);              /* defined below */

/*
 * ATA/ATAPI command engine
 * ------------------------
 * The exported sceAtaExecPacketCmd / ...IE / ...TS executors build an ATA
 * task-file image into a local descriptor, invoke the registered packet
 * callback (cb5) to fill the 12-byte ATAPI command buffer, then hand the whole
 * thing to a per-variant dispatcher. The dispatcher selects a register-issue
 * path from the transfer class and, for data classes, drives the bytes through
 * one of the sceAtaAccessDataPort* movers. The three variants differ only in
 * which mover they use and (base vs IE/TS) which device-ready poll they run.
 */

/**
 * Program the ATAPI "PACKET" (0xA0) task file from a descriptor image and leave
 * the controller ready to accept the command packet on the data port.
 */
static s32 ataWritePacketTaskFile(const SceAtaCmdDesc *d)    /* 0x266c */
{
    s32 intr = sceKernelCpuSuspendIntr();

    ATA_HW8(ATA_REG_ALT_STATUS) = d->taskFile[0];
    ATA_HW8(ATA_REG_FEATURE)    = d->taskFile[1];
    ATA_HW8(ATA_REG_INT_REASON) = d->taskFile[2];
    ATA_HW8(ATA_REG_DEVICE)     = d->taskFile[6];
    ATA_HW8(ATA_REG_LBA_LOW)    = 0;
    ATA_HW8(ATA_REG_LBA_MID)    = d->taskFile[4];
    ATA_HW8(ATA_REG_LBA_HIGH)   = d->taskFile[5];
    ATA_HW8(ATA_REG_COMMAND)    = 0xA0;

    sceKernelCpuResumeIntr(intr);
    __asm__ volatile ("sync");
    sceKernelDelayThread(20);
    return 0;
}

/**
 * Build the task-file register image for a PACKET command. DMA is selected for
 * the DMA transfer classes (8, 0x10, 0x100); the byte-count registers carry the
 * clamped per-chunk limit.
 */
static void ataBuildPacketTaskFile(u8 *block, s32 devCtl, s32 byteLimit,
    s32 feature, s32 device, s32 secCount, s32 packetClass)         /* 0x2a90 */
{
    s32 dma = (packetClass == 8 || packetClass == 0x10 || packetClass == 0x100);

    block[0] = (u8)((devCtl << 1) | 8);
    block[1] = (u8)((feature << 1) | (dma ? 1 : 0));
    block[2] = (u8)(secCount << 3);
    block[3] = 0;
    block[4] = (u8)(byteLimit & 0xFF);
    block[5] = (u8)((byteLimit >> 8) & 0xFF);
    block[6] = (u8)(device << 4);
    block[7] = 0xA0;
}

/**
 * Issue an ATA command whose task file comes straight from the descriptor image
 * (used by the write-class issuer for the 0xE0 / 0xE3 SMART-style commands).
 */
static s32 ataIssueDescCmd(s32 cmd, const SceAtaCmdDesc *desc)       /* 0x38d0 */
{
    ATA_HW8(ATA_REG_DEVICE)     = desc->taskFile[6];
    ATA_HW8(ATA_REG_FEATURE)    = 0;
    ATA_HW8(ATA_REG_INT_REASON) = desc->taskFile[2];
    ATA_HW8(ATA_REG_LBA_LOW)    = 0;
    ATA_HW8(ATA_REG_LBA_MID)    = 0;
    ATA_HW8(ATA_REG_LBA_HIGH)   = 0;

    if (cmd == 0xE0 || cmd == 0xE3) {
        ATA_HW8(ATA_REG_COMMAND) = (u8)cmd;
        __asm__ volatile ("sync");
        return 0;
    }
    return 0x800001FF;
}

/** Status-register check shared by the write-class issuers. */
static s32 ataWriteIssuerTail(void)                                 /* 0x3708 */
{
    if (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR)
        return 0x80211008;
    sceAtaWaitBusBusy2();
    return 0;
}

/**
 * Issue a non-data ("write"-class) ATA command. The register image depends on
 * the command code; the common tail then checks for an error and waits for the
 * controller to go idle.
 */
static s32 ataWriteIssuer(s32 cmd, SceAtaCtx *ctx)                   /* 0x3660 */
{
    const SceAtaCmdDesc *desc = ctx->desc1;

    switch (cmd) {
    case 0x00: case 0x08: case 0x90: case 0xDE: case 0xDF:
    case 0xE1: case 0xE2: case 0xE5: case 0xE6: case 0xE7: case 0xED:
        ATA_HW8(ATA_REG_DEVICE)     = (u8)(ctx->device << 4);
        ATA_HW8(ATA_REG_FEATURE)    = 0;
        ATA_HW8(ATA_REG_INT_REASON) = 0;
        ATA_HW8(ATA_REG_LBA_LOW)    = 0;
        ATA_HW8(ATA_REG_LBA_MID)    = 0;
        ATA_HW8(ATA_REG_LBA_HIGH)   = 0;
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmd;
        break;
    case 0x70:
        ATA_HW8(ATA_REG_DEVICE)     = desc->taskFile[6];
        ATA_HW8(ATA_REG_FEATURE)    = 0;
        ATA_HW8(ATA_REG_INT_REASON) = 0;
        ATA_HW8(ATA_REG_LBA_LOW)    = desc->taskFile[3];
        ATA_HW8(ATA_REG_LBA_MID)    = desc->taskFile[4];
        ATA_HW8(ATA_REG_LBA_HIGH)   = desc->taskFile[5];
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmd;       /* 0x70 */
        break;
    case 0xE0: case 0xE3:
        ataIssueDescCmd(cmd, desc);                  /* issues reg7 + sync */
        return ataWriteIssuerTail();
    case 0xF0:
        ATA_HW8(ATA_REG_DEVICE)     = desc->taskFile[6];
        ATA_HW8(ATA_REG_FEATURE)    = desc->taskFile[1];
        ATA_HW8(ATA_REG_INT_REASON) = 0;
        ATA_HW8(ATA_REG_LBA_LOW)    = 0;
        ATA_HW8(ATA_REG_LBA_MID)    = 0;
        ATA_HW8(ATA_REG_LBA_HIGH)   = 0;
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmd;       /* 0xF0 */
        break;
    case 0xEF:
        ATA_HW8(ATA_REG_DEVICE)     = desc->taskFile[6];
        ATA_HW8(ATA_REG_FEATURE)    = desc->taskFile[1];
        ATA_HW8(ATA_REG_INT_REASON) = desc->taskFile[2];
        ATA_HW8(ATA_REG_LBA_LOW)    = desc->taskFile[3];
        ATA_HW8(ATA_REG_LBA_MID)    = desc->taskFile[4];
        ATA_HW8(ATA_REG_LBA_HIGH)   = desc->taskFile[5];
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmd;       /* 0xEF */
        break;
    default:
        return SCE_ATA_ERROR_UNSUPPORTED;            /* 0x80211004 */
    }

    __asm__ volatile ("sync");
    return ataWriteIssuerTail();
}

/**
 * Issue an IDENTIFY-style command (0xA1 ATAPI IDENTIFY, 0xEC IDENTIFY DEVICE).
 * Returns the fixed 512-byte IDENTIFY data length so the caller can read it off
 * the data port.
 */
static s32 ataIssueIdentify(s32 cmd, SceAtaCtx *ctx)                 /* 0x393c */
{
    ATA_HW8(ATA_REG_DEVICE)     = (u8)(ctx->device << 4);
    ATA_HW8(ATA_REG_FEATURE)    = 0;
    ATA_HW8(ATA_REG_INT_REASON) = 0;
    ATA_HW8(ATA_REG_LBA_LOW)    = 0;
    ATA_HW8(ATA_REG_LBA_MID)    = 0;
    ATA_HW8(ATA_REG_LBA_HIGH)   = 0;

    if (cmd == 0xA1 || cmd == 0xEC)
        ATA_HW8(ATA_REG_COMMAND) = (u8)cmd;

    __asm__ volatile ("sync");
    return 512;
}

/**
 * Issue a data-in ("read"-class) command: PACKET (0xA0) replays the descriptor
 * task file, IDENTIFY (0xA1 / 0xEC) uses ataIssueIdentify and reports the data
 * length via @p outLen.
 */
static s32 ataReadIssuer(s32 cmd, SceAtaCtx *ctx, s32 *outLen)       /* 0x3300 */
{
    s32 r = ataServiceDrive(ctx->device);

    if (r)
        return r;
    sceAtaWaitBusBusy2();

    if (cmd == 0xA0) {
        ataWritePacketTaskFile(ctx->desc1);
    } else if (cmd == 0xA1 || cmd == 0xEC) {
        *outLen = ataIssueIdentify(cmd, ctx);
    } else {
        return SCE_ATA_ERROR_UNSUPPORTED;            /* 0x80211004 */
    }

    if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR) {
        (void)ATA_HW8(ATA_REG_STATUS);
        return 0x8021100D;
    }
    sceAtaWaitBusBusy1();
    sceAtaWaitBusBusy2();
    return 0;
}

/**
 * Wait for the drive to request the command packet (CD set, !IO, !REL, BSY
 * clear, DRQ set). Uses the medium-dependent long timeout. Returns 0 when the
 * drive is ready to receive the 12-byte CDB.
 */
static s32 ataWaitPacketReady(s32 device)                           /* 0x341c */
{
    u8 intReason, altStatus;
    s32 iter = 0;
    SceUID alarm;
    s32 r;

    sceAtaWaitBusBusy1();

    if (sceAtaIsUmdDrive()) {
        alarm = ataStartTimeout(0x1312D000);         /* ~320 ms (UMD)  */
    } else {
        sceAtaIsDvdDrive();
        alarm = ataStartTimeout(0x0E4E1C00);         /* ~240 ms (other)*/
    }
    if (alarm < 0)
        return alarm;

    for (;;) {
        intReason = ATA_HW8(ATA_REG_INT_REASON);
        altStatus = ATA_HW8(ATA_REG_ALT_STATUS);

        if (altStatus & ATA_STATUS_ERR) {
            (void)ATA_HW8(ATA_REG_STATUS);
            ataStopTimeout(alarm);
            return 0x8021100F;
        }
        if (ataTimedOut()) {
            (void)ATA_HW8(ATA_REG_STATUS);
            ataStopTimeout(alarm);
            return 0xC0212004;
        }
        r = ataServiceDrive(device);
        if (r) {
            (void)ATA_HW8(ATA_REG_STATUS);
            ataStopTimeout(alarm);
            return r;
        }
        if (iter != 0)
            sceKernelDelayThread(100);
        iter++;

        if (intReason & ATA_INT_REASON_CD)
            break;
        if (!(intReason & ATA_INT_REASON_IO))
            break;
        if (!(intReason & ATA_INT_REASON_REL))
            break;
        if ((s8)altStatus >= 0)                      /* BSY clear */
            break;
        if (!(altStatus & ATA_STATUS_DRQ))
            continue;
        break;
    }

    ataStopTimeout(alarm);
    return 0;
}

/**
 * Dispatch a prepared command by transfer class (base, interrupt-disabled
 * variant). Data classes drive the bytes through sceAtaAccessDataPort.
 */
static s32 ataDispatch(SceAtaCtx *ctx, s32 cmdByte, s32 class, s32 *argPtr)
{                                                                   /* 0x2724 */
    s32 r;

    switch (class) {
    case 1:
        return ataWriteIssuer(cmdByte, ctx);
    case 2:
        r = ataReadIssuer(cmdByte, ctx, argPtr);
        if (r)
            return r;
        r = sceAtaAccessDataPort(ctx, 2, 1, *argPtr);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100D : 0;
    case 4:
        r = sceAtaAccessDataPort(ctx, 4, 1, *argPtr);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100D : 0;
    case 16:
        return SCE_ATA_ERROR_UNSUPPORTED;            /* 0x80211004 */
    case 32:
        ATA_HW8(ATA_REG_DEVICE)     = (u8)(ctx->device << 4);
        ATA_HW8(ATA_REG_FEATURE)    = 0;
        ATA_HW8(ATA_REG_INT_REASON) = 0;
        ATA_HW8(ATA_REG_LBA_LOW)    = 0;
        ATA_HW8(ATA_REG_LBA_MID)    = 0;
        ATA_HW8(ATA_REG_LBA_HIGH)   = 0;
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmdByte;
        __asm__ volatile ("sync");
        return 0;
    case 128:
        do {
            r = ataWritePacketTaskFile(ctx->desc1);
        } while (r != 0 && r != 1 && r != -1);
        if (r == 1 || r == -1)
            return 0x8021100D;
        if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR)
            return 0x8021100D;
        r = ataWaitPacketReady(ctx->device);
        if (r)
            return r;
        r = sceAtaAccessDataPort(ctx, 128, 1, 12);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100F : 0;
    default:
        return 0x8021101D;
    }
}

/**
 * Execute an ATAPI PACKET command (base variant). Builds the task file, runs
 * the registered packet callback to fill the 12-byte CDB, then dispatches the
 * transfer. @p arg6 and @p arg7 are forwarded to that callback.
 */
s32 sceAtaExecPacketCmd(SceAtaCtx *ctx, s32 devCtl, s32 lenBytes, s32 feature,
    s32 secCount, s32 arg6, s32 arg7)                               /* 0x2950 */
{
    SceAtaCmdDesc tf;
    u32 packet[3];                                   /* 12-byte ATAPI CDB */
    s32 byteLimit;
    s32 r;
    volatile s32 oldGp;

    if (ctx == NULL || ctx->device >= 2 || g_ata.cb5Func == NULL)
        return 0x80010016;

    packet[0] = 0;
    packet[1] = 0;
    packet[2] = 0;

    byteLimit = sceAtaGetByteLimitCount(lenBytes & 0xFFFF);
    ctx->chunk = byteLimit;

    ataBuildPacketTaskFile(tf.taskFile, devCtl, byteLimit, feature,
        (s8)ctx->device, secCount, ctx->packetClass);
    tf.buf = packet;
    ctx->desc1 = &tf;

    oldGp = pspSetGp(g_ata.cb5Gp);
    r = ((s32 (*)(SceAtaCtx *, s32, s32, void *))g_ata.cb5Func)(ctx, arg6, arg7,
        packet);
    pspSetGp(oldGp);
    if (r)
        return r;

    return ataDispatch(ctx, 0xA0, 128, &arg6);
}

/**
 * Interrupt-enabled companion to ataWaitPacketReady: the same device-ready poll
 * but with the short 50 ms timeout, no drive-type branch, and the IE bus-busy
 * wait. Shared by the IE and TS dispatchers.
 */
static s32 ataWaitPacketReadyIE(s32 device)                         /* 0x2e20 */
{
    u8 intReason, altStatus;
    s32 iter = 0;
    SceUID alarm;
    s32 r;

    sceAtaWaitBusBusyIE();
    alarm = ataStartTimeout(0xC350);                 /* 50 ms */
    if (alarm < 0)
        return alarm;

    for (;;) {
        intReason = ATA_HW8(ATA_REG_INT_REASON);
        altStatus = ATA_HW8(ATA_REG_ALT_STATUS);

        if (altStatus & ATA_STATUS_ERR) {
            (void)ATA_HW8(ATA_REG_STATUS);
            ataStopTimeout(alarm);
            return 0x8021100F;
        }
        if (ataTimedOut()) {
            (void)ATA_HW8(ATA_REG_STATUS);
            ataStopTimeout(alarm);
            return 0xC0212004;
        }
        r = ataServiceDrive(device);
        if (r) {
            (void)ATA_HW8(ATA_REG_STATUS);
            ataStopTimeout(alarm);
            return r;
        }
        if (iter != 0)
            sceKernelDelayThread(100);
        iter++;

        if (intReason & ATA_INT_REASON_CD)
            break;
        if (!(intReason & ATA_INT_REASON_IO))
            break;
        if (!(intReason & ATA_INT_REASON_REL))
            break;
        if ((s8)altStatus >= 0)
            break;
        if (!(altStatus & ATA_STATUS_DRQ))
            continue;
        break;
    }

    ataStopTimeout(alarm);
    return 0;
}

/**
 * Dispatch a prepared command by transfer class, interrupt-enabled variant:
 * identical to ataDispatch but data classes use sceAtaAccessDataPortIE and the
 * packet class waits with ataWaitPacketReadyIE.
 */
static s32 ataDispatchIE(SceAtaCtx *ctx, s32 cmdByte, s32 class, s32 *argPtr)
{                                                                   /* 0x2c38 */
    s32 r;

    switch (class) {
    case 1:
        return ataWriteIssuer(cmdByte, ctx);
    case 2:
        r = ataReadIssuer(cmdByte, ctx, argPtr);
        if (r)
            return r;
        r = sceAtaAccessDataPortIE(ctx, 2, 1, *argPtr);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100D : 0;
    case 4:
        r = sceAtaAccessDataPortIE(ctx, 4, 1, *argPtr);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100D : 0;
    case 16:
        return SCE_ATA_ERROR_UNSUPPORTED;
    case 32:
        ATA_HW8(ATA_REG_DEVICE)     = (u8)(ctx->device << 4);
        ATA_HW8(ATA_REG_FEATURE)    = 0;
        ATA_HW8(ATA_REG_INT_REASON) = 0;
        ATA_HW8(ATA_REG_LBA_LOW)    = 0;
        ATA_HW8(ATA_REG_LBA_MID)    = 0;
        ATA_HW8(ATA_REG_LBA_HIGH)   = 0;
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmdByte;
        __asm__ volatile ("sync");
        return 0;
    case 128:
        do {
            r = ataWritePacketTaskFile(ctx->desc1);
        } while (r != 0 && r != 1 && r != -1);
        if (r == 1 || r == -1)
            return 0x8021100D;
        if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR)
            return 0x8021100D;
        r = ataWaitPacketReadyIE(ctx->device);
        if (r)
            return r;
        r = sceAtaAccessDataPortIE(ctx, 128, 1, 12);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100F : 0;
    default:
        return 0x8021101D;
    }
}

/**
 * Dispatch a prepared command by transfer class, "TS" variant: identical to
 * ataDispatchIE but data classes use sceAtaAccessDataPortTS.
 */
static s32 ataDispatchTS(SceAtaCtx *ctx, s32 cmdByte, s32 class, s32 *argPtr)
{                                                                   /* 0x309c */
    s32 r;

    switch (class) {
    case 1:
        return ataWriteIssuer(cmdByte, ctx);
    case 2:
        r = ataReadIssuer(cmdByte, ctx, argPtr);
        if (r)
            return r;
        r = sceAtaAccessDataPortTS(ctx, 2, 1, *argPtr);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100D : 0;
    case 4:
        r = sceAtaAccessDataPortTS(ctx, 4, 1, *argPtr);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100D : 0;
    case 16:
        return SCE_ATA_ERROR_UNSUPPORTED;
    case 32:
        ATA_HW8(ATA_REG_DEVICE)     = (u8)(ctx->device << 4);
        ATA_HW8(ATA_REG_FEATURE)    = 0;
        ATA_HW8(ATA_REG_INT_REASON) = 0;
        ATA_HW8(ATA_REG_LBA_LOW)    = 0;
        ATA_HW8(ATA_REG_LBA_MID)    = 0;
        ATA_HW8(ATA_REG_LBA_HIGH)   = 0;
        ATA_HW8(ATA_REG_COMMAND)    = (u8)cmdByte;
        __asm__ volatile ("sync");
        return 0;
    case 128:
        do {
            r = ataWritePacketTaskFile(ctx->desc1);
        } while (r != 0 && r != 1 && r != -1);
        if (r == 1 || r == -1)
            return 0x8021100D;
        if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR)
            return 0x8021100D;
        r = ataWaitPacketReadyIE(ctx->device);
        if (r)
            return r;
        r = sceAtaAccessDataPortTS(ctx, 128, 1, 12);
        if (r)
            return r;
        return (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR) ? 0x8021100F : 0;
    default:
        return 0x8021101D;
    }
}

/**
 * Interrupt-enabled PACKET executor (NID 33E53775). Same shape as
 * sceAtaExecPacketCmd but restricted to device 0 and dispatched through
 * ataDispatchIE.
 */
s32 sceAtaExecPacketCmdIE(SceAtaCtx *ctx, s32 devCtl, s32 lenBytes, s32 feature,
    s32 secCount, s32 arg6, s32 arg7)                               /* 0x2b04 */
{
    SceAtaCmdDesc tf;
    u32 packet[3];
    s32 byteLimit;
    s32 r;
    volatile s32 oldGp;

    if (ctx == NULL || ctx->device != 0 || g_ata.cb5Func == NULL)
        return 0x80010016;

    packet[0] = 0;
    packet[1] = 0;
    packet[2] = 0;

    byteLimit = sceAtaGetByteLimitCount(lenBytes & 0xFFFF);
    ctx->chunk = byteLimit;

    ataBuildPacketTaskFile(tf.taskFile, devCtl, byteLimit, feature,
        0, secCount, ctx->packetClass);
    tf.buf = packet;
    ctx->desc1 = &tf;

    oldGp = pspSetGp(g_ata.cb5Gp);
    r = ((s32 (*)(SceAtaCtx *, s32, s32, void *))g_ata.cb5Func)(ctx, arg6, arg7,
        packet);
    pspSetGp(oldGp);
    if (r)
        return r;

    return ataDispatchIE(ctx, 0xA0, 128, &arg6);
}

/**
 * "TS" PACKET executor (NID 5DBACD0F). Same shape as sceAtaExecPacketCmdIE but
 * dispatched through ataDispatchTS.
 */
s32 sceAtaExecPacketCmdTS(SceAtaCtx *ctx, s32 devCtl, s32 lenBytes, s32 feature,
    s32 secCount, s32 arg6, s32 arg7)                               /* 0x2f68 */
{
    SceAtaCmdDesc tf;
    u32 packet[3];
    s32 byteLimit;
    s32 r;
    volatile s32 oldGp;

    if (ctx == NULL || ctx->device != 0 || g_ata.cb5Func == NULL)
        return 0x80010016;

    packet[0] = 0;
    packet[1] = 0;
    packet[2] = 0;

    byteLimit = sceAtaGetByteLimitCount(lenBytes & 0xFFFF);
    ctx->chunk = byteLimit;

    ataBuildPacketTaskFile(tf.taskFile, devCtl, byteLimit, feature,
        0, secCount, ctx->packetClass);
    tf.buf = packet;
    ctx->desc1 = &tf;

    oldGp = pspSetGp(g_ata.cb5Gp);
    r = ((s32 (*)(SceAtaCtx *, s32, s32, void *))g_ata.cb5Func)(ctx, arg6, arg7,
        packet);
    pspSetGp(oldGp);
    if (r)
        return r;

    return ataDispatchTS(ctx, 0xA0, 128, &arg6);
}

/**
 * Clamp a requested transfer size to a supported ATAPI byte-limit value:
 * at most 2048 bytes below 2 KiB, 16 KiB up to 32767, otherwise 32 KiB.
 */
s32 sceAtaGetByteLimitCount(u32 count)
{
    if (count < 2048)
        return 2048;
    if (count > 32767)
        return 32768;
    return 16384;
}
/*
 * Interrupt-enabled companion to sceAtaCheckPacketCmdComplete: the same
 * completion poll but with a 50 ms timeout and without the UMD drive service
 * or inter-poll delay. Only null-checks ctx. Returns 0 on completion.
 *
 * Like sceAtaCheckPacketCmdComplete, the Sony interface is two-argument
 * (the sole retail caller loads a value into a1); the body ignores it, so
 * the second parameter is kept reserved/unused for ABI fidelity.
 */
s32 sceAtaCheckPacketCmdCompleteIE(SceAtaCtx *ctx, s32 unused)
{
    SceUID to;
    s32 r;

    (void)unused;

    if (ctx == NULL)
        return 0x80010016;

    sceKernelDelayThread(27);
    to = ataStartTimeout(0xC350);               /* 50 ms */
    if (to < 0)
        return to;

    r = 0;
    for (;;) {
        u8 intReason = ATA_HW8(ATA_REG_INT_REASON);
        u8 altStatus = ATA_HW8(ATA_REG_ALT_STATUS);

        if (altStatus & ATA_STATUS_ERR) {
            r = 0x8021100F;
            break;
        }
        if (ataTimedOut())
            return SCE_ERROR_ERRNO_ETIMEDOUT;   /* retail leaves the alarm armed */

        if (!(intReason & ATA_INT_REASON_IO))   continue;
        if (!(intReason & ATA_INT_REASON_CD))   continue;
        if (intReason & ATA_INT_REASON_REL)     continue;
        if ((s8)altStatus < 0)                  continue;   /* BSY still set */
        if (altStatus & ATA_STATUS_DRQ)         continue;
        break;                                  /* complete */
    }

    ataStopTimeout(to);
    return r;
}
/**
 * Wait, under an interrupt-enabled 50 ms timeout, for the drive's BSY bit to
 * clear. Unlike sceAtaWaitBusBusy1 this polls cooperatively (sleeping 100 us
 * between reads) and does not inspect the error bit.
 */
s32 sceAtaWaitBusBusyIE(void)
{
    SceUID alarmId = ataStartTimeout(50000);

    if (alarmId < 0)
        return alarmId;

    for (;;) {
        s8 status = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

        if (status >= 0) {                          /* BSY clear */
            ataStopTimeout(alarmId);
            return 0;
        }
        if (ataTimedOut()) {
            Kprintf("%s: %s: TIMEOUT: ASTAT_DCTL=0x%08x, ERR=0x%08x\n", "ata: ",
                "sceAtaWaitBusBusyIE", ATA_HW8(ATA_REG_ALT_STATUS) & 0xFF,
                ATA_HW8(ATA_REG_ERROR) & 0xFF);
            return SCE_ERROR_ERRNO_ETIMEDOUT;
        }
        sceKernelDelayThread(100);
    }
}
/**
 * Wait for the drive to become ready for the next transfer phase, servicing the
 * registered handler on every poll. waitMode 1 waits up to 1 s for DRQ;
 * waitMode 2 waits up to 5 s for the ATAPI data-in interrupt-reason/status
 * combination, polling tightly for the small transfer kinds (2 or 8) and with
 * a 50 us back-off otherwise. Any other waitMode returns immediately.
 */
s32 sceAtaCheckXferReady(s32 device, s32 waitMode, s32 xferKind)
{
    SceUID alarmId;
    s32 r;

    sceAtaWaitBusBusy1();

    if (waitMode == 1) {
        s32 backoff = 0;

        alarmId = ataStartTimeout(1000000);
        if (alarmId < 0)
            return alarmId;

        for (;;) {
            s8 st = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

            r = ataServiceDrive(device);
            if (r != 0) {
                ataStopTimeout(alarmId);
                return r;
            }
            if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR) {
                ataStopTimeout(alarmId);
                return 0x8021100D;
            }
            if (backoff)
                sceKernelDelayThread(50);
            backoff = 1;
            if (st & ATA_STATUS_DRQ)
                break;
        }
        ataStopTimeout(alarmId);
        return 0;
    }

    if (waitMode == 2) {
        alarmId = ataStartTimeout(5000000);
        if (alarmId < 0)
            return alarmId;

        if (xferKind == 2 || xferKind == 8) {
            /* Tight poll (no back-off); recognises the command-complete phase. */
            for (;;) {
                u8 reason = ATA_HW8(ATA_REG_INT_REASON);
                s8 st = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

                if (st & ATA_STATUS_ERR) {
                    ataStopTimeout(alarmId);
                    return 0x8021100F;
                }
                if (reason == (ATA_INT_REASON_CD | ATA_INT_REASON_IO) &&
                    (u8)st == 0x40) {
                    ataStopTimeout(alarmId);
                    return 0x80211017;
                }
                if (ataTimedOut())
                    return 0xC0212004;
                r = ataServiceDrive(device);
                if (r != 0) {
                    ataStopTimeout(alarmId);
                    return r;
                }
                if ((reason & ATA_INT_REASON_IO) && !(reason & ATA_INT_REASON_CD) &&
                    !(reason & ATA_INT_REASON_REL) && st >= 0 && (st & ATA_STATUS_DRQ))
                    break;
            }
        } else {
            s32 backoff = 0;

            /* Re-arm (matches retail; the first alarm id above is discarded). */
            alarmId = ataStartTimeout(5000000);
            if (alarmId < 0)
                return alarmId;

            for (;;) {
                u8 reason = ATA_HW8(ATA_REG_INT_REASON);
                s8 st = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

                if (st & ATA_STATUS_ERR) {
                    ataStopTimeout(alarmId);
                    return 0x8021100F;
                }
                if (ataTimedOut())
                    return 0xC0212004;
                r = ataServiceDrive(device);
                if (r != 0) {
                    ataStopTimeout(alarmId);
                    return r;
                }
                if (backoff)
                    sceKernelDelayThread(50);
                backoff = 1;
                if ((reason & ATA_INT_REASON_IO) && !(reason & ATA_INT_REASON_CD) &&
                    !(reason & ATA_INT_REASON_REL) && st >= 0 && (st & ATA_STATUS_DRQ))
                    break;
            }
        }
        ataStopTimeout(alarmId);
        return 0;
    }

    ataStopTimeout(0);
    return 0;
}
/*
 * Poll the ATAPI interrupt-reason and alternate-status registers until the
 * packet command has run to completion (command phase done, no data pending)
 * or fails. Uses a 60-second command timeout and services the UMD drive on
 * each pass. Returns 0 on completion.
 */
s32 sceAtaCheckPacketCmdComplete(SceAtaCtx *ctx, s32 unused)
{
    SceUID to;
    s32 r;
    s32 iter;

    /* The 6.60 body never reads the second argument, but the Sony interface is
     * two-argument (retail callers pass a value in a1); keep it for fidelity. */
    (void)unused;

    if (ctx == NULL)
        return 0x80010016;

    sceKernelDelayThread(27);
    to = ataStartTimeout(0x3938700);            /* 60 s */
    if (to < 0)
        return to;

    r = 0;
    for (iter = 0; ; ) {
        u8 intReason = ATA_HW8(ATA_REG_INT_REASON);
        u8 altStatus = ATA_HW8(ATA_REG_ALT_STATUS);

        if (altStatus & ATA_STATUS_ERR) {
            r = 0x8021100F;
            break;
        }
        if (altStatus == 0 && intReason == 0) {
            r = 0x80211017;
            break;
        }
        if (ataTimedOut())
            return 0xC0212004;                  /* retail leaves the alarm armed */

        r = ataServiceDrive((s8)ctx->device);
        if (r != 0)
            break;

        if (iter != 0)
            sceKernelDelayThread(50);
        iter++;

        if (!(intReason & ATA_INT_REASON_IO))   continue;
        if (!(intReason & ATA_INT_REASON_CD))   continue;
        if (intReason & ATA_INT_REASON_REL)     continue;
        if ((s8)altStatus < 0)                  continue;   /* BSY still set */
        if (altStatus & ATA_STATUS_DRQ)         continue;
        break;                                  /* complete: r == 0 */
    }

    ataStopTimeout(to);
    return r;
}

/*
 * Report whether the drive described by @p ctx is ready. State byte 2 means
 * ready (returns 1); otherwise the bus is rescanned, the device reselected,
 * and a not-ready status is returned.
 */
s32 sceAtaCheckDeviceReady(SceAtaCtx *ctx)
{
    if (ctx == NULL)
        return 0x80010016;

    if ((s8)ctx->reserved01[0] == 2)
        return 1;

    sceAtaScanDevice(ctx);
    sceAtaSelectDevice((s8)ctx->device);
    return 0x80210001;
}

/*
 * SET FEATURES "set transfer mode" (subcommand 0x03) helper. Derives the
 * transfer-mode byte for the task file from the AHB configuration block (whose
 * selector lives at ctx+0x08) and the requested mode, and writes it to @p out.
 */
static s32 ataSetXferModeByte(SceAtaCtx *ctx, s32 mode, u8 *out)    /* 0x35c0 */
{
    const u8 *blk = (const u8 *)sceAtaAhbGetAtaBlock();
    u32 sel = *(const u32 *)((const u8 *)ctx + 8);
    s32 inRange = (mode == 8 || mode == 0x10);
    u8 base;

    if (sel == 0xB0) {
        base = 8;
    } else if (sel == 0xC0) {
        base = 1;
    } else {
        *out = 0;
        return 0x8021101D;
    }

    *out = inRange ? blk[8] : (u8)(blk[4] | base);
    return 0;
}

/*
 * Build the SET FEATURES task-file image into @p desc. Only subcommand 0x03
 * (set transfer mode, @p feature == 3) is supported.
 */
static s32 ataBuildSetFeaturesTaskFile(SceAtaCtx *ctx, s32 feature, s32 devSel,
    s32 mode, SceAtaCmdDesc *desc)                                  /* 0x3284 */
{
    u8 modeByte;
    s32 r;

    if (feature != 3)
        return 0x8021101D;

    r = ataSetXferModeByte(ctx, mode, &modeByte);
    if (r)
        return r;

    desc->taskFile[6] = (u8)(devSel << 4);
    desc->taskFile[2] = modeByte;
    desc->taskFile[3] = 0;
    desc->taskFile[4] = 0;
    desc->taskFile[5] = 0;
    return 0;
}

/*
 * Populate the SET FEATURES descriptor: mark the context as a non-data command,
 * stash the feature byte and build the rest of the task file. @p arg5 is unused
 * (kept to mirror the caller).
 */
static s32 ataPrepSetFeatures(SceAtaCtx *ctx, s32 feature, s32 devSel, s32 mode,
    SceAtaCmdDesc *desc)                                            /* 0x25dc */
{
    s32 r;

    if (ctx == NULL || desc == NULL)
        return 0x800001FF;

    ctx->packetClass = 1;
    desc->buf = NULL;
    desc->taskFile[1] = (u8)feature;

    r = ataBuildSetFeaturesTaskFile(ctx, feature, devSel, mode, desc);
    if (r)
        return r;

    desc->taskFile[7] = 0xEF;
    return 0;
}

/*
 * Attach a prepared descriptor to the context as desc1 and clear its data
 * buffer pointer. Returns 0x80211008 on a null context or descriptor.
 */
static s32 ataAttachDesc1(SceAtaCtx *ctx, SceAtaCmdDesc *desc, void *buf)
{                                                                   /* 0x2640 */
    if (ctx == NULL || desc == NULL)
        return 0x80211008;

    desc->buf = buf;
    ctx->desc1 = desc;
    return 0;
}

/**
 * Execute a SET FEATURES command (NID 52F330AB). Builds the task file for the
 * "set transfer mode" subcommand, then issues the 0xEF command, retrying up to
 * 20 times while it keeps failing.
 */
s32 sceAtaExecSetFeaturesCmd(SceAtaCtx *ctx, s32 feature, s32 arg3, s32 arg4,
    s32 arg5)                                                       /* 0x2544 */
{
    SceAtaCmdDesc tf;
    s32 iter;
    s32 r;

    (void)arg5;

    r = ataPrepSetFeatures(ctx, feature & 0xFF, (s8)arg4, (s8)arg3, &tf);
    if (r)
        return r;

    ataAttachDesc1(ctx, &tf, NULL);

    iter = 0;
    do {
        r = ataDispatch(ctx, 0xEF, 1, NULL);
        iter++;
        if (r == 0)
            return 0;
    } while (iter < 20);

    return r;
}

/*
 * Translate the SCSI REQUEST SENSE result into a driver error code. The sense
 * key is the low nibble of byte 2; the additional sense code (ASC) and its
 * qualifier (ASCQ) are bytes 12 and 13. Returns 0 for "no error" (sense key 0)
 * and 0x80211006 for any combination not specifically recognised.
 */
s32 sceAtaGetErrorCodeFromReqSense(const u8 *reqSense)
{
    s32 senseKey = reqSense[2] & 0xF;
    s32 asc      = reqSense[12];
    s32 ascq     = reqSense[13];

    switch (senseKey) {
    case 0:                                             /* NO SENSE            */
        return 0;
    case 2:                                             /* NOT READY           */
        if (asc == 0x04)
            return 0x80210001;
        if (asc == 0x3A)
            return (ascq == 2) ? 0x802110A0 : 0x802110A1;
        return 0x80211006;
    case 3:                                             /* MEDIUM ERROR        */
        if (asc == 0x11)
            return 0xC0210005;
        return 0x80211006;
    case 4:                                             /* HARDWARE ERROR      */
        if (asc == 0x3E)
            return 0xC0210005;
        if (asc == 0x08 || asc == 0x09)
            return 0x802110B1;
        return 0x80211006;
    case 5:                                             /* ILLEGAL REQUEST     */
        if (asc == 0x21 && ascq == 0)
            return 0x80210002;
        return 0x80211006;
    case 6:                                             /* UNIT ATTENTION      */
        if (asc == 0x28 || asc == 0x29)
            return 0x80211024;
        if (asc == 0x2A)
            return 0x80211025;
        if (asc == 0x2E)
            return 0x802110D0;
        if (asc == 0x5E)
            return 0x80211026;
        return 0x80211006;
    case 9:                                             /* vendor specific     */
        if (asc == 0x06 && ascq == 0)
            return 0x802110B2;
        if (asc == 0x07) {
            if (ascq == 3)
                return 0x80210002;
            if (ascq == 0 || ascq == 2 || ascq == 4)
                return 0xC0210004;
            return 0x80211006;
        }
        return 0x802110B1;
    default:
        return 0x80211006;
    }
}
/**
 * Interrupt-enabled transfer-ready poll. Like sceAtaCheckXferReady but without
 * the bus-busy wait or handler servicing: it polls the task-file registers with
 * its own timeout (3 s / 2 s / 50 ms) and, for xfer kinds 2 and 8, yields the
 * CPU for 100 us between polls. A timeout maps to ETIMEDOUT. device is accepted
 * for call-site symmetry but not used here.
 */
s32 sceAtaCheckXferReadyIE(s32 device, s32 waitMode, s32 xferKind)
{
    SceUID alarmId;

    (void)device;

    if (waitMode == 1) {
        alarmId = ataStartTimeout(3000000);
        if (alarmId < 0)
            return alarmId;

        for (;;) {
            s8 st = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

            if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR) {
                ataStopTimeout(alarmId);
                return 0x8021100D;
            }
            if (ataTimedOut())
                return SCE_ERROR_ERRNO_ETIMEDOUT;
            if (st & ATA_STATUS_DRQ)
                break;
        }
        ataStopTimeout(alarmId);
        return 0;
    }

    if (waitMode == 2) {
        s32 yield = (xferKind == 2 || xferKind == 8);

        alarmId = ataStartTimeout(yield ? 50000 : 2000000);
        if (alarmId < 0)
            return alarmId;

        for (;;) {
            u8 reason = ATA_HW8(ATA_REG_INT_REASON);
            s8 st = (s8)ATA_HW8(ATA_REG_ALT_STATUS);

            if (st & ATA_STATUS_ERR) {
                ataStopTimeout(alarmId);
                return 0x8021100F;
            }
            if (ataTimedOut())
                return SCE_ERROR_ERRNO_ETIMEDOUT;
            if (yield)
                sceKernelDelayThread(100);
            if ((reason & ATA_INT_REASON_IO) && !(reason & ATA_INT_REASON_CD) &&
                !(reason & ATA_INT_REASON_REL) && st >= 0 && (st & ATA_STATUS_DRQ))
                break;
        }
        ataStopTimeout(alarmId);
        return 0;
    }

    ataStopTimeout(0);
    return 0;
}
/*
 * PIO data-port movers. @p sel picks the active descriptor: 1 = desc1 (the
 * buffer pointer is advanced only in a local register, so the descriptor is
 * left untouched), 2 = desc2 (the descriptor's buffer pointer is advanced as
 * data moves). @p count is the byte count for this chunk; it must be even and
 * positive. Transfers are 16 bits wide at the data port.
 */

/** Read a chunk from the data port into the selected descriptor's buffer. */
static s32 ataPioReadData(SceAtaCtx *ctx, s32 sel, s32 count)
{
    s32 n;

    if (ctx == NULL)
        return 0x80010016;
    if ((count & 1) || count <= 0)
        return 0x8021101A;

    if (sel == 1) {
        u16 *buf;

        if (ctx->desc1 == NULL || ctx->desc1->buf == NULL)
            return 0x8021100D;
        buf = (u16 *)ctx->desc1->buf;
        for (n = count / 2; n > 0; n--)
            *buf++ = ATA_HW16(ATA_REG_DATA);
        return 0;
    }
    if (sel == 2) {
        if (ctx->desc2 == NULL || ctx->desc2->buf == NULL)
            return 0x8021100F;
        n = count / 2;
        if (n <= 0)
            return 0;
        for (;;) {
            *(u16 *)ctx->desc2->buf = ATA_HW16(ATA_REG_DATA);
            if (--n == 0)
                break;
            ctx->desc2->buf = (u8 *)ctx->desc2->buf + 2;
        }
        return 0;
    }
    return 0;
}

/** Write a chunk from the selected descriptor's buffer to the data port. */
static s32 ataPioWriteData(SceAtaCtx *ctx, s32 sel, s32 count)
{
    s32 n;

    if (ctx == NULL)
        return 0x80010016;
    if ((count & 1) || count <= 0)
        return 0x8021101A;

    if (sel == 1) {
        u16 *buf;

        if (ctx->desc1 == NULL || ctx->desc1->buf == NULL)
            return 0x80211008;
        buf = (u16 *)ctx->desc1->buf;
        for (n = count / 2; n > 0; n--)
            ATA_HW16(ATA_REG_DATA) = *buf++;

        if (sceAtaIsUmdDrive())
            ATA_HW8(ATA_REG_DATA_RESET) = 0;
        if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR)
            return 0x8021100D;
        return 0;
    }
    if (sel == 2) {
        if (ctx->desc2 == NULL || ctx->desc2->buf == NULL)
            return 0x80211009;
        for (n = count / 2; n > 0; n--) {
            ATA_HW16(ATA_REG_DATA) = *(u16 *)ctx->desc2->buf;
            ctx->desc2->buf = (u8 *)ctx->desc2->buf + 2;
        }

        if (sceAtaIsUmdDrive())
            ATA_HW8(ATA_REG_DATA_RESET) = 0;
        if (ATA_HW8(ATA_REG_ALT_STATUS) & ATA_STATUS_ERR)
            return 0x8021100F;
        return 0;
    }
    return 0;
}

/*
 * Common data-port transfer orchestrator for sceAtaAccessDataPort and its
 * variants. @p mode selects direction (2 = read, 4 = write, 128 = single
 * locked write); @p subMode picks the descriptor (and is the wait mode handed
 * to the transfer-ready poll); @p lenBytes is the total length. When @p ie is
 * set the interrupt-enabled transfer-ready poll and bus-busy wait are used and
 * the busy drain is delegated to them, otherwise the polled variants are used
 * with an escalating back-off drain.
 */
static s32 ataAccessDataPort(SceAtaCtx *ctx, s32 mode, s32 subMode,
    s32 lenBytes, s32 ie)
{
    s32 (*mover)(SceAtaCtx *, s32, s32);
    s32 transferred;
    s32 r;

    if (ctx == NULL)
        return 0x80010016;

    if (mode == 2) {
        mover = ataPioReadData;
    } else if (mode == 4) {
        mover = ataPioWriteData;
    } else if (mode == 128) {
        s32 intr = sceKernelCpuSuspendIntr();

        r = ataPioWriteData(ctx, subMode, lenBytes);
        sceKernelCpuResumeIntr(intr);
        return r;
    } else {
        return 0x80211006;
    }

    for (transferred = 0; transferred < lenBytes; ) {
        s32 chunk;

        r = ie ? sceAtaCheckXferReadyIE(ctx->device, subMode, mode)
               : sceAtaCheckXferReady(ctx->device, subMode, mode);
        if (r != 0)
            return r;

        chunk = ctx->chunk;
        if (chunk > lenBytes - transferred)
            chunk = lenBytes - transferred;

        r = mover(ctx, subMode, chunk);
        if (r != 0)
            return r;

        transferred += chunk;
    }

    if (ie) {
        r = sceAtaWaitBusBusyIE();
        if (r != 0)
            return r;
        (void)ATA_HW8(ATA_REG_ALT_STATUS);
        if (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR)
            return 0x8021100F;
        return sceAtaWaitBusBusyIE();
    } else {
        s32 iter;

        for (iter = 0; iter < 500; iter++) {
            s8 st = (s8)ATA_HW8(ATA_REG_ALT_STATUS);
            s32 idx;

            if (st >= 0)                        /* BSY clear */
                break;
            idx = iter / 15;
            sceKernelDelayThread(idx < 14 ? g_ataBusyDelay[idx] : 100000);
        }
        if (iter >= 500) {
            (void)ATA_HW8(ATA_REG_ALT_STATUS);
            return SCE_ERROR_ERRNO_ETIMEDOUT;
        }
        (void)ATA_HW8(ATA_REG_ALT_STATUS);
        if (ATA_HW8(ATA_REG_STATUS) & ATA_STATUS_ERR)
            return 0x8021100F;
        sceAtaWaitBusBusy2();
        return 0;
    }
}

s32 sceAtaAccessDataPortIE(SceAtaCtx *ctx, s32 mode, s32 subMode, s32 lenBytes)
{
    return ataAccessDataPort(ctx, mode, subMode, lenBytes, 1);
}

/* The retail base and TS entry points are byte-for-byte identical. */
s32 sceAtaAccessDataPortTS(SceAtaCtx *ctx, s32 mode, s32 subMode, s32 lenBytes)
{
    return ataAccessDataPort(ctx, mode, subMode, lenBytes, 0);
}

s32 sceAtaAccessDataPort(SceAtaCtx *ctx, s32 mode, s32 subMode, s32 lenBytes)
{
    return ataAccessDataPort(ctx, mode, subMode, lenBytes, 0);
}
/**
 * Probe the controller's data/status mirror for an ATAPI device signature and,
 * when present, program the AHB bus timing for it.
 */
s32 sceAtaSetupAtaBlock(void)
{
    u32 sig = ATA_AHB(ATA_AHB_REG00);

    if ((sig >> 16) == 1 && (sig & 0xFFFF) == 0x33) {
        sceAtaAhbSetupBus();
        return 0;
    }
    return 0xC0212005;   /* no supported ATAPI device */
}
/**
 * Pulse the ATA soft-reset (SRST) bit in the device-control register, then
 * wait out the mandatory reset settling delays and for the bus to go idle.
 */
s32 sceAtaDoSoftResetBit(void)
{
    volatile s32 i;

    sceSysregAtaBusClockEnable();

    ATA_HW8(ATA_REG_ALT_STATUS) = ATA_DEVCTL_SRST;
    pspSync();
    for (i = 5999; i >= 0; i--)
        ;

    ATA_HW8(ATA_REG_ALT_STATUS) = 0;
    pspSync();
    for (i = 200000; i != 0; i--)
        ;

    return sceAtaWaitBusBusy1();
}
/*
 * Dump the drive's inquiry product data for debugging. In the retail (release)
 * build the kernel debug print has been compiled out, so the body reduces to
 * nothing observable; kept as a no-op, matching sceAtaDisplayReqSense.
 */
void sceAtaDisplayIPD(const void *inquiryData)
{
    (void)inquiryData;
}

/*
 * Latch the drive type from the hardware configuration switches.  Retail
 * 0x3bc4: dip-switch 16 selects UMD (0) vs. DVD; the Is*Drive queries read the
 * same word back.
 */
static void ataInit(void)
{
    g_ata.driveType = sceKernelDipsw(16);
}

/*
 * Power-cycle the controller and reset the per-drive block.  Retail func at
 * 0x0, called once from module_start with @p enable == 1.  The retail code also
 * invokes an internal helper at 0x22c4 whose only effect is to return 0 (so its
 * result never aborts the reset) and passes @p enable to the clock selector in
 * a0.  sceSysregAtaClkSelect uses that value to pick the ATA clock source, so
 * the argument must be forwarded; dropping it (the old (void) prototype) fed
 * the selector a garbage $a0.  The drive block (SceAtaDrive at g_ata.drive) is reset with
 * the byte/word writes the retail routine performs; the fields past stat are
 * still being reverse engineered, so they are addressed by offset.
 */
static s32 ataResetDrive(s32 enable)
{
    u8 *drive = (u8 *)&g_ata.drive;

    sceSysregAtaResetDisable();

    if (enable != 0) {
        s32 ret = sceSysregAtaClkSelect((u32)enable);
        if (ret < 0)
            return ret;
    }

    drive[0x00] = (u8)-1;                       /* no drive present   */
    drive[0x01] = 0;                            /* no signature       */
    *(u32 *)(void *)(drive + 0x04) = 0x10;      /* drive.stat         */
    *(u32 *)(void *)(drive + 0x08) = 0;
    *(u32 *)(void *)(drive + 0x0C) = (u32)-1;
    *(u32 *)(void *)(drive + 0x10) = (u32)-1;
    *(u32 *)(void *)(drive + 0x14) = (u32)-1;
    *(u32 *)(void *)(drive + 0x1C) = 0;
    *(u32 *)(void *)(drive + 0x20) = 0;

    g_ata.ahbCmd = (u32)enable;
    g_ata.clkIoRefCount = 0;
    return 0;
}

s32 module_start(SceSize args, void *argp);

s32 module_start(SceSize args, void *argp)
{
    (void)args;
    (void)argp;

    ataInit();
    return ataResetDrive(1) != 0;
}
