/* Copyright (C) 2011 - 2016 The uOFW team
   See the file COPYING for copying permission.
*/

/**
 * umdman.c
 *    Reverse engineered sceUmdMan_driver module of the SCE PSP system.
 *    UMD drive manager: sits above sceAta_driver (drive hardware) and below
 *    sceUmd / isofs / umd9660. Manages drive power, media detection, drive
 *    status, read/seek/cache requests and insert/eject callbacks.
 * Version: 6.60
 *
 * Reverse engineering from scratch is in progress; functions still marked
 * "TODO: reverse" are documented stubs. Retail reference addresses (6.60
 * umdman.prx, .text linked at 0) are given in comments for cross-checking.
 */

#include <common_header.h>
#include <common_imp.h>
#include <interruptman.h>
#include <threadman_kernel.h>
#include <mediaman_kernel.h>
#include <syscon.h>
#include <clockgen.h>
#include <lowio_gpio.h>
#include <ata.h>
#include <umdman.h>

SCE_MODULE_INFO("sceUmdMan_driver",
                SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                | SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START,
                1, 5);
SCE_SDK_VERSION(SDK_VERSION);

/*
 * Device globals (retail .bss). Virtual addresses below are
 * 0x10000 + signed-lo of the module's `lui r,0x1` references; only their
 * relative layout is meaningful. These will be unified into a single device
 * context structure once the whole .bss layout has been recovered.
 */
static SceUID g_umdManMutex;            /* v0xA594 - driver mutex, lock count 1 */
static s32    g_queuedTasks;            /* v0xA580 - bitmap of queued task types */
static s32   *g_umdDev;                 /* v0xA4A0 - device object pointer */
static s32    g_cmdTimerExpired;        /* v0xA3A4 - command-timeout alarm fired flag */
static s32    g_bootFrom;               /* v0xA25C - BootFrom media kind (from init) */
static s32    g_errorStatus;            /* v0x91C8 - last error status word */

/*
 * Insert/eject UMD callback registry - retail table at v0xA3A8, two 16-byte
 * slots. Each registrant saves its own gp so the dispatcher can invoke the
 * callback with the registrant module's gp active (see umdManDispatchInsEject).
 */
typedef s32 (*UmdManInsEjectCbFn)(s32 event, void *cbArg, s32 arg2);

typedef struct {
    s32                id;      /* +0  event mask the callback listens for */
    s32                gp;      /* +4  registrant's gp register value */
    void              *cbArg;   /* +8  user argument passed to the callback */
    UmdManInsEjectCbFn cb;      /* +12 callback entry point */
} UmdManInsEjectCb;

static UmdManInsEjectCb g_insEjectCb[2];   /* v0xA3A8 */

/*
 * Impose callback - single registrant, retail globals at v0xA470/A474/A478.
 * Like the insert/eject registry, the registrant's gp is saved so the
 * dispatcher can invoke the callback with the registrant module's gp active.
 */
static s32    g_imposeCbGp;                /* v0xA470 - registrant's gp */
static void  *g_imposeCbArg;               /* v0xA474 - user argument */
static void  *g_imposeCb;                  /* v0xA478 - callback entry point */
static s32    g_notifyState;               /* v0xA3C8 - gates detect-callback notify masking */
static SceUID g_driveStatEvf;              /* v0x91C0 - drive-status change event flag */
static s32    g_cachedPresence;            /* v0xA45C - cached media-presence flag */
static s32    g_a460;                       /* v0xA460 - get/set via exports 0F648A61 /
                                             * 806CE160; semantics not yet reversed */
static s32    g_lpnWakeupHold;             /* v0xA260 - when set, LPNNegateWakeup leaves
                                            * the Lepton wakeup line asserted (setter at
                                            * 0x4bbc; TODO: confirm exact semantics) */

/* GPIO line that drives the Lepton (UMD) wake-up request (bit 25) */
#define UMDMAN_LPN_WAKEUP_GPIO 0x02000000

s32   sceUmdManSPKRestart(s32 apitype);
void *sceUmdManGetUmdDrive(s32 arg);

/* sceUmd export used by the notify path, not declared in mediaman_kernel.h */
extern SceUID sceUmdGetDetectUMDCallBackId(void);

/*
 * sceAta_driver imports (real 6.60 names; NIDs unchanged). These thin query
 * helpers take no arguments and return an s32 status/flag.
 */
extern s32 sceAtaGetIntrStateFlag(void);           /* 0x3F4388F8 */
extern s32 sceAtaIsDvdDrive(void);                 /* 0x8B32C14C */
extern s32 sceAtaIsUmdDrive(void);                 /* 0xE0851D1A */
extern s32 sceAtaGetErrorCodeFromReqSense(void);   /* 0x61368F99 */

/*
 * sceAta_driver ATAPI command engine (sceAtaExecPacketCmd/AccessDataPort/
 * CheckPacketCmdComplete/ExecSetFeaturesCmd and their IE/TS variants) plus the
 * SceAtaCtx / SceAtaCmdDesc transfer types come from <ata.h>, included above.
 *
 * The remaining sceAta imports below are not part of that command-engine
 * contract, so they stay declared locally here.
 */
extern s32 sceAtaGetByteLimitCount(s32 count);                       /* 0x137694B8 */
extern s32 sceAtaWaitBusBusyIE(void);                                 /* 0x2F7BE141 */
extern s32 sceAtaDoSoftResetBit(void);                                /* 0xEE230A74 */

/* sceSysreg_driver: the ATA bus clock is gated around each command. */
extern s32 sceSysregAtaBusClockEnable(void);                          /* 0x16909002 */
extern s32 sceSysregAtaBusClockDisable(void);                         /* 0xB6C10DF0 */

/*
 * The ATAPI device signature byte (0xB0 = UMD drive) that sceAta stores while
 * identifying the device. It lives in the ata-reserved region of SceAtaCtx at
 * +0x08 (inside SceAtaCtx::reserved01), so it has no named field; umdman reads
 * it directly to gate commands on the drive type.
 */
#define UMDMAN_ATA_SIGNATURE(ctx) (*(const u32 *)((const u8 *)(ctx) + 0x08))

/*
 * ATAPI opcode -> transfer/length class tables (rodata, retail v0xF234/v0xF254).
 * Second byte is the class (1/2/4/8) stored into the ATA context for the command.
 * The 16-entry table serves opcodes < 240; the 11-entry table the vendor UMD
 * opcodes >= 240.
 */
static const u8 g_packetClass16[16][2] = {
    { 0x28, 0x08 }, { 0x34, 0x01 }, { 0x2B, 0x01 }, { 0x03, 0x02 },
    { 0x4A, 0x02 }, { 0x00, 0x01 }, { 0x1B, 0x01 }, { 0x5A, 0x02 },
    { 0x55, 0x04 }, { 0xAD, 0x02 }, { 0x51, 0x02 }, { 0x12, 0x02 },
    { 0x25, 0x02 }, { 0x23, 0x02 }, { 0x1E, 0x01 }, { 0xBB, 0x01 }
};
static const u8 g_packetClass240[11][2] = {
    { 0xF0, 0x02 }, { 0xF1, 0x08 }, { 0xF7, 0x01 }, { 0xF3, 0x01 },
    { 0xFC, 0x02 }, { 0xFD, 0x04 }, { 0xF2, 0x02 }, { 0xF4, 0x02 },
    { 0xF5, 0x02 }, { 0xFA, 0x02 }, { 0xFB, 0x04 }
};

static s32 umdManAtaBegin(void *drive);
static s32 umdManReservePacketClass(s32 opcode, void *drive);
static s32 umdManAtaEnd(void *drive, s32 code);

static s32 umdManNotifyDriveStatus(s32 status);
static s32 umdManDispatchInsEject(s32 event, s32 arg2);

/* ======================================================================== */
/* Alarm handler - retail 0x9a44                                            */
/* ======================================================================== */
static SceUInt umdManAlarmHandler(void *common)
{
    s32 intr;

    (void)common;
    intr = sceKernelCpuSuspendIntr();
    g_cmdTimerExpired = 1;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* ======================================================================== */
/* Verified exports                                                         */
/* ======================================================================== */

/* 0xdabc  0x0DC8D26D - lock the driver mutex */
s32 sceUmdManWaitSema(void)
{
    return sceKernelLockMutex(g_umdManMutex, 1, NULL);
}

/* 0xdae4  0x9F106F73 - try to lock the driver mutex */
s32 sceUmdManPollSema(void)
{
    return sceKernelTryLockMutex(g_umdManMutex, 1);
}

/* 0xdb08  0xB0A43DA7 - unlock the driver mutex */
s32 sceUmdManSignalSema(void)
{
    return sceKernelUnlockMutex(g_umdManMutex, 1);
}

/* 0xdb2c  0x8FF7C13A - id of the task currently being processed (+0 of the
 * device object), or -1 when there is no device object */
s32 sceUmdManGetProcessingTaskId(void)
{
    if (g_umdDev == NULL)
        return -1;
    return g_umdDev[0];
}

/* 0xdb48  0xAD723306 - test whether any of the given task-type bits are queued */
s32 sceUmdManTaskIsInQueue(s32 mask)
{
    return (g_queuedTasks & mask) != 0;
}

/* 0xdb5c  0xB89A44D1 - return the queued-task-types bitmap */
s32 sceUmdManGetQueueingTask(void)
{
    return g_queuedTasks;
}

/* 0x9788  0x6519F8D1 - arm a one-shot alarm, clearing the "fired" flag */
SceUID sceUmdManSetAlarm(SceUInt usec)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_cmdTimerExpired = 0;
    sceKernelCpuResumeIntr(intr);
    return sceKernelSetAlarm(usec, umdManAlarmHandler, NULL);
}

/* 0x972c  0x709E7035 - cancel the alarm and clear the "fired" flag */
s32 sceUmdManCancelAlarm(SceUID alarmId)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_cmdTimerExpired = 0;
    sceKernelCpuResumeIntr(intr);
    return sceKernelCancelAlarm(alarmId);
}

/* 0x8a4c  0xD29D7FF4 - power/reset cycle of the UMD drive, then re-init */
s32 sceUmdManLeptonReset(void)
{
    s32 ret;

    sceSysconResetDevice(2, 1);             /* assert reset on the UMD device */
    sceClockgenLeptonClkDisable();
    sceKernelDelayThread(10000);
    sceSysconCtrlLeptonPower(0);            /* power off */
    sceKernelDelayThread(10000);
    ret = sceSysconCtrlLeptonPower(1);      /* power on */
    if (ret < 0)
        return ret;
    sceKernelDelayThread(10000);
    ret = sceClockgenLeptonClkEnable();
    if (ret < 0)
        return ret;
    sceKernelDelayThread(10000);
    ret = sceSysconResetDevice(2, 0);       /* deassert reset */
    if (ret < 0)
        return ret;
    sceUmdManSPKRestart(0xB0);        /* re-init controller at apitype 0xB0 */
    return ret;
}

/* ======================================================================== */
/* Insert/eject callback registry and drive-status notification             */
/* ======================================================================== */

/* 0x9a18 - read the detect-callback notify-mode flag (kept out-of-line to
 * match the retail call site) */
static __attribute__((noinline)) s32 umdManGetNotifyState(void)
{
    return g_notifyState;
}

/* 0xa6e4 - cache the media-presence flag under an interrupt guard */
static void umdManSetCachedPresence(s32 present)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_cachedPresence = present;
    sceKernelCpuResumeIntr(intr);
}

/*
 * 0x94d0 - react to a disc swap by comparing the freshly read disc id against
 * the cached one.
 * TODO: reverse (ATA-dependent; needs the libsceAta_driver stub). Currently a
 * documented stub, reached only from the insert path tail below.
 */
static s32 umdManHandleMediaSwap(void *discId, s32 arg2)
{
    (void)discId;
    (void)arg2;
    return 0;
}

/* 0x31ac - notify the registered detect-UMD callback of a drive-status change */
static s32 umdManNotifyDriveStatus(s32 status)
{
    SceUID cbId;

    cbId = sceUmdGetDetectUMDCallBackId();

    if ((status & 0x30) != 0) {
        umdManSetCachedPresence(1);
        sceKernelSetEventFlag(g_driveStatEvf, 1);
    } else if ((status & 0x9) != 0) {
        umdManSetCachedPresence(0);
        sceKernelSetEventFlag(g_driveStatEvf, 1);
    }

    if (sceKernelGetThreadmanIdType(cbId) == SCE_KERNEL_TMID_Callback) {
        if (umdManGetNotifyState() == 1) {
            if ((status & 0x20) != 0)
                sceKernelNotifyCallback(cbId, status | 0x10);
            else if ((status & 0x10) == 0)
                sceKernelNotifyCallback(cbId, status);
        } else {
            sceKernelNotifyCallback(cbId, status);
        }
    }
    sceUmdSetDriveStatus(status);
    return 0;
}

/* 0x940c - dispatch an insert/eject event to the first matching callback */
static s32 umdManDispatchInsEject(s32 event, s32 arg2)
{
    s32 ret;
    int i;

    ret = 0;
    for (i = 0; i < 2; i++) {
        if ((g_insEjectCb[i].id & event) != 0) {
            s32 savedGp;

            /*
             * Run the callback with the registrant module's gp active. The
             * save must be a volatile read: pspGetGp()'s plain-asm read is
             * eliminated by CSE when the save and restore wrap a single call,
             * which would leave gp pointing at the registrant on return.
             */
            __asm__ __volatile__ ("move %0, $gp" : "=r" (savedGp));
            pspSetGp(g_insEjectCb[i].gp);
            ret = g_insEjectCb[i].cb(event, g_insEjectCb[i].cbArg, arg2);
            pspSetGp(savedGp);
            if (ret < 0)
                return ret;
            /*
             * Insert events (bit 0x10) finish by reconciling the swapped disc.
             * sceUmdManGetUmdDrive / umdManHandleMediaSwap are ATA-pending,
             * so this tail is inert until the libsceAta_driver stub lands.
             */
            if ((event & 0x10) != 0)
                ret = umdManHandleMediaSwap(
                    *(void **)((u8 *)sceUmdManGetUmdDrive(0) + 64), arg2);
            return ret;
        }
    }
    return ret;
}

/* ======================================================================== */
/* Stubs pending reverse engineering                                        */
/* ======================================================================== */

/*
 * 0x1f8c  0xED53D164 - UMD/ATA controller hardware bring-up:
 *   sceSysregAtaBusClockEnable; program controller registers; enable
 *   interrupt 6 and sub-interrupts 1..7; build command/handler tables;
 *   initialise the request queue and start the worker thread.
 * TODO: reverse fully.
 */
s32 sceUmdManSPKRestart(s32 apitype)
{
    (void)apitype;
    return 0;
}

/*
 * 0x4300 - module entry. Sets own priority to 13, reads BootFrom/InitApitype,
 * initialises UMD drive status, creates the worker thread, event flags and
 * mutex, and brings the drive up depending on the application/boot type.
 * TODO: reverse fully.
 */
s32 module_start(SceSize argc, const void *argp)
{
    (void)argc;
    (void)argp;
    return SCE_KERNEL_RESIDENT;
}

/*
 * 0x9ddc - called before a reboot: stops the worker thread and waits for the
 * ATA layer to go idle.
 * TODO: reverse fully.
 */
s32 module_reboot_before(SceSize argc, const void *argp)
{
    (void)argc;
    (void)argp;
    return 0;
}

/* ---- remaining exports (stubs) ---- */

// 0x2148  0xf5b8ed7b  TODO: reverse
s32 sceUmdManGetFmtVersion(void)
{
    return 0;
}

// 0x2478  0xfb74b6e9  TODO: reverse
s32 sceUmdManSPKGetMKI(void)
{
    return 0;
}

// 0x2944  0xaef07041  TODO: reverse
s32 sceUmdManSPKCheckAuth(void)
{
    return 0;
}

// 0x2970  0xf31d8208  TODO: reverse
s32 sceUmdMan_driver_F31D8208(void)
{
    return 0;
}

// 0x2f68  0xda67b566  TODO: reverse
s32 sceUmdManInit(void)
{
    return 0;
}

// 0x3510  0xcb794884  TODO: reverse
s32 sceUmdManActivate(void)
{
    return 0;
}

// 0x35e0  0x8cfed611  TODO: reverse
s32 sceUmdManStart(void)
{
    return 0;
}

// 0x365c  0xcad31025  TODO: reverse
s32 sceUmdManStop(void)
{
    return 0;
}

// 0x371c  0x266580bb  TODO: reverse
s32 sceUmdMan_driver_266580BB(void)
{
    return 0;
}

/*
 * 0x37a8  0x47E2B6D8 - fetch (lazily initialising) the cached ATA device
 * context. Returns a pointer to the context, or NULL.
 * TODO: reverse (ATA-dependent; needs the libsceAta_driver stub).
 */
void *sceUmdManGetUmdDrive(s32 arg)
{
    (void)arg;
    return NULL;
}

// 0x3810  0xd372d6f3  TODO: reverse
s32 sceUmdManCheckDeviceReady(void)
{
    return 0;
}

// 0x38c4  0xe779ecef  TODO: reverse
s32 sceUmdManGetInquiry(void)
{
    return 0;
}

// 0x39a8  0x1ec3fd42  TODO: reverse
s32 sceUmdManSetUnCachedRead(void)
{
    return 0;
}

// 0x3b48  0x88162e10  TODO: reverse
s32 sceUmdManSetCachedRead(void)
{
    return 0;
}

// 0x3d10  0x43894a44  TODO: reverse
s32 sceUmdManSetEnableReadAhead(void)
{
    return 0;
}

// 0x3ee4  0xf62a8245  TODO: reverse
s32 sceUmdManSetReadAheadSize(void)
{
    return 0;
}

// 0x4108  0xcadcf4e0  TODO: reverse
s32 sceUmdManSetDisableReadAhead(void)
{
    return 0;
}

// 0x49ec  0x32fb5bb9  TODO: reverse
s32 sceUmdManValidateUMD(void)
{
    return 0;
}

/* 0x4b20  0x40BE225B - return the last recorded error status word */
s32 sceUmdManGetErrorStatus(void)
{
    return g_errorStatus;
}

// 0x4bc8  0x0d3ea203  TODO: reverse
s32 sceUmdManTerm(void)
{
    return 0;
}

/* 0x4c2c  0x81E5E7BE - return the BootFrom media kind latched at init */
s32 sceUmdManGetBootFrom(void)
{
    return g_bootFrom;
}

/* 0x4c38  0xC8D137FA - thin wrapper over an ATA query */
s32 sceUmdMan_driver_C8D137FA(void)
{
    return sceAtaGetErrorCodeFromReqSense();
}

/* 0x6ef4 - begin an ATAPI command: validate the drive and gate on the ATA clock.
 * Kept out of line (shared by every ATAPI leaf, as in the retail module). */
static __attribute__((noinline)) s32 umdManAtaBegin(void *drive)
{
    if (drive == NULL)
        return 0x80010016;
    sceSysregAtaBusClockEnable();
    return 0;
}

/*
 * 0x72b4 - resolve the ATAPI opcode to its transfer class and stash it into the
 * ATA context (+0x0C) for the data-port phase. Returns 0x8021101D for an opcode
 * that is not in either table.
 */
static s32 umdManReservePacketClass(s32 opcode, void *drive)
{
    const u8 *tbl;
    u32 n;
    u32 i;

    if (drive == NULL)
        return 0x80010016;

    if (opcode < 240) {
        tbl = &g_packetClass16[0][0];
        n = 16;
    } else {
        tbl = &g_packetClass240[0][0];
        n = 11;
    }

    for (i = 0; i < n; i++) {
        if (tbl[i * 2] == (u32)opcode) {
            ((SceAtaCtx *)(*(void **)drive))->packetClass = tbl[i * 2 + 1];
            return 0;
        }
    }
    return 0x8021101D;
}

/*
 * 0x6f20 - end an ATAPI command: on the fatal result codes issue a soft reset
 * (the sequence differs for a DVD drive), then release the ATA bus clock.
 */
static s32 umdManAtaEnd(void *drive, s32 code)
{
    if (drive == NULL)
        return 0x80010016;

    if (sceAtaIsDvdDrive() != 0) {
        if ((u32)code == 0x80210001U || (u32)code == 0x80010074U) {
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
        }
    } else if ((u32)code == 0x80210001U || (u32)code == 0x80010074U ||
               (u32)code == 0x802110D0U) {
        sceAtaWaitBusBusyIE();
        (void)*(volatile u8 *)0xBD700007;
        sceKernelDelayThread(5000);
        sceAtaDoSoftResetBit();
    }

    sceSysregAtaBusClockDisable();
    return 0;
}

/*
 * 0x55f0  0x2CBE959B - issue an ATAPI REQUEST SENSE. The sense data lands in
 * the caller's buffer (set in the transfer descriptor at +0x0C); len is the
 * allocation length driving both the command block and the data-port transfer.
 */
s32 sceUmdExecReqSenseCmd(void *drive, void *buf, s32 len)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 cmd;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(3, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            desc.buf = buf;
            ata->desc2 = &desc;
            cmd = len;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 3, (s32)&cmd);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/* 0x56f0  0x5219AF31 - ATAPI START STOP UNIT (opcode 0x1B); no data phase, so
 * the transfer descriptor's buffer is left null. */
s32 sceUmdExecStartStopUnitCmd(void *drive, void *cdb)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(27, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            desc.buf = NULL;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 27, (s32)cdb);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x57c8  0x1B19A313 - ATAPI INQUIRY (opcode 0x12). The inquiry data lands in
 * the caller's buffer (transfer descriptor +0x0C); the transfer length is the
 * allocation-length byte in the command block (cdb[2]).
 */
s32 sceUmdExecInquiryCmd(void *drive, void *cdb, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(18, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            s32 len = (s32)((u8 *)cdb)[2];
            desc.buf = buf;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 18, (s32)cdb);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

// 0x58d0  0xe3716915  TODO: reverse
s32 sceUmdExecRead10Cmd(void)
{
    return 0;
}

// 0x5c34  0x6d17fd57  TODO: reverse
s32 sceUmdExecReadMKICmd(void)
{
    return 0;
}

/*
 * 0x5f1c  0x14D3381C - vendor TEST command via the TS transfer path. UMD drive
 * only (signature 0xB0); the opcode selects the transfer class directly
 * (0xFA -> 2, 0xFB -> 4). Transfer length is the 32-bit field at cdb+4.
 */
s32 sceUmdExecTestCmd(s32 opcode, void *drive, void *cdb, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) == 0xB0) {
        s32 cls;

        if (opcode == 0xFA)
            cls = 2;
        else if (opcode == 0xFB)
            cls = 4;
        else
            return 0x80010016;   /* retail returns here without AtaEnd */

        ata->packetClass = (u32)cls;
        desc.buf = buf;
        ata->desc2 = &desc;
        {
            s32 len = *(const s32 *)((const u8 *)cdb + 4);
            ret = sceAtaExecPacketCmdTS(ata, 1, 0x8000, 0, 0, opcode, (s32)cdb);
            if (ret == 0)
                ret = sceAtaAccessDataPortTS(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, len);
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x2984 - classify the media-type byte returned by ALLOCATE FROM READ: the
 * first byte of the readback must be one of the accepted peripheral codes.
 * Kept as a separate (non-inlined) routine to mirror the retail layout.
 */
static int umdManIsAllocMediaType(const u8 *data) __attribute__((noinline));
static int umdManIsAllocMediaType(const u8 *data)
{
    s8 code = (s8)data[0];

    if (code != 0x08 && code != 0x47) {
        if (code == 0x48)
            return 1;
        if (code != 0x50)
            return 0;
    }
    return 1;
}

/*
 * 0x6058  0x8DA33BBD - ALLOCATE FROM READ (opcode 0xF0); UMD drive only. Reads
 * two bytes of status into a local buffer; unless mode 6 is requested, the
 * returned media-type code is validated against the accepted set.
 */
s32 sceUmdExecAllocateFromReadCmd(void *drive, void *cdb, s32 mode)
{
    SceAtaCtx *ata;
    u8 statusBuf[16];
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) == 0xB0) {
        ret = umdManReservePacketClass(240, drive);
        if (ret == 0) {
            ata = (SceAtaCtx *)(*(void **)drive);
            if (ata != NULL) {
                /* Retail stores the class as a word into the descriptor's
                 * task-file image head (desc+0x00); match the single sw. */
                *(u32 *)desc.taskFile = 240;
                desc.buf = statusBuf;
                ata->desc2 = &desc;
                ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 240, (s32)cdb);
                if (ret == 0) {
                    ata = (SceAtaCtx *)(*(void **)drive);
                    ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, 2);
                    if (ret == 0) {
                        ata = (SceAtaCtx *)(*(void **)drive);
                        ret = sceAtaCheckPacketCmdComplete(ata, 2);
                        if (ret >= 0 && mode != 6)
                            ret = (umdManIsAllocMediaType(statusBuf) == 1)
                                      ? 0 : 0x80211022;
                    }
                }
            } else {
                ret = 0x80010016;
            }
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x61a8  0xCC40BED8 - ATAPI READ CAPACITY-class command. The command byte is
 * supplied by the caller; the returned data lands in buf, len bytes.
 */
s32 sceUmdExecReadCapacityCmd(s32 cmd, void *drive, s32 len, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 cmdCell;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(cmd, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            desc.buf = buf;
            ata->desc2 = &desc;
            cmdCell = len;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, cmd, (s32)&cmdCell);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x62a8  0xEB0841CE - ATAPI MODE SENSE (opcode 0x5A). Data lands in buf; the
 * transfer length is the 16-bit allocation length in the command block (cdb+4).
 */
s32 sceUmdExecModSenseCmd(void *drive, void *cdb, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;
    if (buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(90, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            s32 len = (s32)*(const u16 *)((const u8 *)cdb + 4);
            desc.buf = buf;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 90, (s32)cdb);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x63b8  0x2C5F9A65 - ATAPI MODE SELECT (opcode 0x55). Mirrors MODE SENSE: the
 * caller's data is written out; the transfer length is cdb[4] (16-bit).
 */
s32 sceUmdExecModSelectCmd(void *drive, void *cdb, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;
    if (buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(85, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            s32 len = (s32)*(const u16 *)((const u8 *)cdb + 4);
            desc.buf = buf;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 85, (s32)cdb);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x64c8  0xBD974D70 - ATAPI GET EVENT STATUS NOTIFICATION (opcode 0x4A). The
 * transfer length is the 16-bit allocation length at the head of the command
 * block (cdb[0]); this command has no completion-check phase.
 */
s32 sceUmdExecGetEventStatusCmd(void *drive, void *cdb, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;
    if (buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(74, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            s32 len = (s32)*(const u16 *)((const u8 *)cdb);
            desc.buf = buf;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 74, (s32)cdb);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x65c4  0x5AC94A3C - ATAPI PREVENT ALLOW MEDIUM REMOVAL (opcode 0x1E). The
 * prevent/allow flag is the one-byte command payload; no data phase.
 */
s32 sceUmdExecPreventAllowMediaCmd(void *drive, s32 flag)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    u8 cmdByte;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(30, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            cmdByte = (u8)flag;
            desc.buf = NULL;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 30, (s32)&cmdByte);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, 0);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x669c  0xC615D6C9 - ATAPI PREFETCH (opcode 0x34); no data phase. The whole
 * command block is supplied by the caller.
 */
s32 sceUmdExecPrefetch10Cmd(void *drive, void *cdb)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(52, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            desc.buf = NULL;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 52, (s32)cdb);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, 0);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x6788  0x406E8F99 - READ UMD STRUCTURE (opcode 0xAD). The command block holds
 * the allocation length as a halfword at +0x08; the 4-byte structure header is
 * excluded from the payload (length -= 4) and read in a first data burst, then
 * the remaining payload is read in a second. The media status must be valid.
 */
s32 sceUmdExecReadUMDStructureCmd(void *drive, void *cmd, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    ata = (SceAtaCtx *)(*(void **)drive);
    if (ata == NULL)
        return 0x80010016;
    if ((s8)ata->device < 0 || cmd == NULL)
        return 0x80010016;
    if (buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(173, drive);
    if (ret == 0) {
        u16 payloadLen = (u16)(*(const u16 *)((const u8 *)cmd + 8) - 4);

        *(u16 *)((u8 *)cmd + 8) = payloadLen;
        ata = (SceAtaCtx *)(*(void **)drive);
        ata->chunk = (u32)sceAtaGetByteLimitCount((s32)payloadLen);
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            desc.buf = buf;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, (s32)(u16)ata->chunk, 0, 0, 173, (s32)cmd);
            if (ret == 0) {
                ata = (SceAtaCtx *)(*(void **)drive);
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, 4);
                if (ret == 0) {
                    ata = (SceAtaCtx *)(*(void **)drive);
                    ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2,
                                               (s32)*(const u16 *)((const u8 *)cmd + 8));
                    if (ret == 0) {
                        ata = (SceAtaCtx *)(*(void **)drive);
                        ret = sceAtaCheckPacketCmdComplete(ata, (s32)*(const u16 *)((const u8 *)cmd + 8));
                    }
                }
            } else {
                ret = 0x80010016;
            }
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x68e8  0x27C1869A - vendor GET MEDIA INFO (opcode 0xF4); UMD drive only.
 * The transfer length (which must be positive) is the command payload; the ATA
 * byte-limit register is derived from it. Data-in phase + completion poll.
 */
s32 sceUmdExecGetMediaInfoCmd(void *drive, s32 len, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    ata = (SceAtaCtx *)(*(void **)drive);
    if (ata == NULL || buf == NULL)
        return 0x80010016;
    if (len <= 0)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) == 0xB0) {
        ret = umdManReservePacketClass(244, drive);
        if (ret == 0) {
            ata = (SceAtaCtx *)(*(void **)drive);
            if (ata != NULL) {
                s32 byteLimit = (s32)(sceAtaGetByteLimitCount(len) & 0xFFFF);

                desc.buf = buf;
                ata->desc2 = &desc;
                ret = sceAtaExecPacketCmd(ata, 1, byteLimit, 0, 0, 244, (s32)&len);
                if (ret == 0) {
                    ata = (SceAtaCtx *)(*(void **)drive);
                    ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
                    if (ret == 0) {
                        ata = (SceAtaCtx *)(*(void **)drive);
                        ret = sceAtaCheckPacketCmdComplete(ata, len);
                    }
                }
            } else {
                ret = 0x80010016;
            }
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x6a1c  0xEEBF3121 - vendor SET LOCK LENGTH (opcode 0xF7); UMD drive only
 * (ata signature 0xB0). The lock length is the one-word command payload; no
 * data phase. On a non-UMD drive the command is skipped (returns success).
 */
s32 sceUmdExecSetLockLengthCmd(void *drive, s32 lockLen)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 cmdCell;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) == 0xB0) {
        ret = umdManReservePacketClass(247, drive);
        if (ret == 0) {
            ata = (SceAtaCtx *)(*(void **)drive);
            if (ata != NULL) {
                cmdCell = lockLen;
                desc.buf = NULL;
                ata->desc2 = &desc;
                ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 247, (s32)&cmdCell);
                if (ret == 0)
                    ret = sceAtaCheckPacketCmdComplete(ata, 0);
            } else {
                ret = 0x80010016;
            }
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x6af8  0x77E81350 - vendor CLEAR CACHE INFO (opcode 0xF3); UMD drive only.
 * The caller supplies the command block; no data phase.
 */
s32 sceUmdExecClearCacheInfoCmd(void *drive, void *cdb)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) == 0xB0) {
        ret = umdManReservePacketClass(243, drive);
        if (ret == 0) {
            ata = (SceAtaCtx *)(*(void **)drive);
            if (ata != NULL) {
                desc.buf = NULL;
                ata->desc2 = &desc;
                ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 243, (s32)cdb);
                if (ret == 0)
                    ret = sceAtaCheckPacketCmdComplete(ata, 0);
            } else {
                ret = 0x80010016;
            }
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x6be8  0xB01F65CE - ATAPI SEEK (opcode 0x2B). The seek argument is the
 * one-word command payload; mode must be a non-negative signed byte. No data.
 */
s32 sceUmdExecSeekCmd(void *drive, s32 seekArg, s32 mode)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 cmdCell;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || (s8)mode < 0)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(43, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            cmdCell = seekArg;
            desc.buf = NULL;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 43, (s32)&cmdCell);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdComplete(ata, 0);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x6ccc  0x50A22288 - SET CD SPEED (opcode 0xBB). This is a genuine CD command,
 * so it is skipped on a UMD drive (signature 0xB0) and issued only to a plain
 * optical drive. The byte-limit register is seeded from a fixed 8 KiB request;
 * there is no data transfer.
 */
s32 sceUmdExecSetCDSpeedCmd(void *drive, void *cdb)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL || cdb == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) != 0xB0) {
        desc.buf = NULL;
        ata->desc2 = &desc;
        ata->chunk = (u32)sceAtaGetByteLimitCount(8192);
        ata = (SceAtaCtx *)(*(void **)drive);
        ret = sceAtaExecPacketCmd(ata, 1, (s32)(u16)ata->chunk, 0, 0, 187, (s32)cdb);
        if (ret == 0) {
            ata = (SceAtaCtx *)(*(void **)drive);
            ret = sceAtaCheckPacketCmdComplete(ata, 0);
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x6dc4  0x4D3F98AF - vendor ADJUST DATA (opcodes 0xFC/0xFD select transfer
 * class 2/4). UMD drive only. Data-in phase with no completion poll; the
 * transfer length is the halfword at cdb+2.
 */
s32 sceUmdExecAdjustDataCmd(s32 opcode, void *drive, void *cdb, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL || cdb == NULL)
        return 0x80010016;
    if (buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (UMDMAN_ATA_SIGNATURE(ata) == 0xB0) {
        s32 cls;

        if (opcode == 0xFC)
            cls = 2;
        else if (opcode == 0xFD)
            cls = 4;
        else
            return 0x80010016;   /* retail returns here without AtaEnd */

        ata->packetClass = (u32)cls;
        desc.buf = buf;
        ata->desc2 = &desc;
        {
            s32 len = (s32)*(const u16 *)((const u8 *)cdb + 2);
            ret = sceAtaExecPacketCmd(ata, 1, 0x8000, 0, 0, opcode, (s32)cdb);
            if (ret == 0)
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x70f8  0xF861E69B - vendor READ DISC INFO (opcode 0x51); the media-status
 * byte must be non-negative and the buffer length at least 12. The ATA
 * byte-limit register is derived from the length and cached in the context.
 */
s32 sceUmdExecReadDiscInfoCmd(void *drive, s32 len, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    ata = (SceAtaCtx *)(*(void **)drive);
    if (ata == NULL)
        return 0x80010016;
    if ((s8)ata->device < 0 || len < 12)
        return 0x80010016;
    if (buf == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(81, drive);
    if (ret == 0) {
        ata = (SceAtaCtx *)(*(void **)drive);
        ata->chunk = (u32)sceAtaGetByteLimitCount(len);
        ata = (SceAtaCtx *)(*(void **)drive);
        if (ata != NULL) {
            desc.buf = buf;
            ata->desc2 = &desc;
            ret = sceAtaExecPacketCmd(ata, 1, (s32)(u16)ata->chunk, 0, 0, 81, (s32)&len);
            if (ret == 0) {
                ata = (SceAtaCtx *)(*(void **)drive);
                ret = sceAtaAccessDataPort(ata, (s32)ata->packetClass, 2, len);
                if (ret == 0) {
                    ata = (SceAtaCtx *)(*(void **)drive);
                    ret = sceAtaCheckPacketCmdComplete(ata, len);
                }
            }
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x7228  0xBEEE1B85 - run a raw ATA command described by a packet. Retail 6.60
 * only wires up selector 239 (ATA SET FEATURES); every other selector is a
 * no-op that returns success. The packet must be at least 16 bytes: the command
 * reads the feature byte at +8, two signed bytes at +4 and +0, and a word at +12.
 */
s32 sceUmdManExecAtaCmd(void *drive, s32 sel, void *cmdPkt, s32 pktLen)
{
    if (drive == NULL)
        return 0x80010016;

    if (sel == 239) {
        if (cmdPkt == NULL || (u32)pktLen < 16)
            return 0x80010016;
        return sceAtaExecSetFeaturesCmd((SceAtaCtx *)(*(void **)drive),
                                        ((u8 *)cmdPkt)[8],
                                        ((s8 *)cmdPkt)[4],
                                        ((s8 *)cmdPkt)[0],
                                        ((s32 *)cmdPkt)[3]);
    }

    return 0;
}

/* 0x4bb0 - read the "hold wakeup asserted" flag (out-of-line to match the
 * retail call site in sceUmdManLPNNegateWakeup) */
static __attribute__((noinline)) s32 umdManGetLpnWakeupHold(void)
{
    return g_lpnWakeupHold;
}

/* 0x7a28  0x02069E94 - assert the Lepton wake-up GPIO line and spin until the
 * hardware reflects it, with interrupts masked */
s32 sceUmdManLPNAssertWakeup(void)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    while ((sceGpioPortRead() & UMDMAN_LPN_WAKEUP_GPIO) == 0)
        sceGpioPortSet(UMDMAN_LPN_WAKEUP_GPIO);
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0x7aa8  0x736AE133 - negate the Lepton wake-up GPIO line (unless held) and
 * spin until the hardware reflects it, with interrupts masked */
s32 sceUmdManLPNNegateWakeup(void)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    if (umdManGetLpnWakeupHold() == 0) {
        while ((sceGpioPortRead() & UMDMAN_LPN_WAKEUP_GPIO) != 0)
            sceGpioPortClear(UMDMAN_LPN_WAKEUP_GPIO);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

// 0x7f2c  0x7bd87f0c  TODO: reverse
s32 sceUmdManGetPowerStat(void)
{
    return 0;
}

// 0x80f8  0xa684063d  TODO: reverse
s32 sceUmdManChangePowerMode(void)
{
    return 0;
}

// 0x87c0  0xbe985da1  TODO: reverse
s32 sceUmdMan_driver_BE985DA1(void)
{
    return 0;
}

/* 0x9278  0x3C8C523D - register an insert/eject UMD callback */
s32 sceUmdManRegisterInsertEjectUMDCallBack(s32 id, void *cb, void *cbArg)
{
    s32 intr;
    s32 err;
    int i;

    intr = sceKernelCpuSuspendIntr();
    err = (s32)SCE_ERROR_ERRNO_NO_MEMORY;       /* no free slot */
    for (i = 0; i < 2; i++) {
        if (g_insEjectCb[i].id == 0) {
            g_insEjectCb[i].id = id;
            g_insEjectCb[i].gp = pspGetGp();
            g_insEjectCb[i].cb = (UmdManInsEjectCbFn)cb;
            g_insEjectCb[i].cbArg = cbArg;
            err = 0;
            break;
        }
    }
    sceKernelCpuResumeIntr(intr);
    if (err != 0)
        return err;

    /* if the matching drive-status bits are already set, fire the callback now */
    if ((sceUmdGetDriveStatus() & id) != 0) {
        err = umdManDispatchInsEject(id, 1);
        if (err < 0) {
            sceUmdClearDriveStatus(0x30);
            umdManNotifyDriveStatus(8);
        }
    }
    return err;
}

/* 0x935c  0xA7536109 - unregister an insert/eject UMD callback */
s32 sceUmdManUnRegisterInsertEjectUMDCallBack(s32 id)
{
    s32 intr;
    s32 err;
    int i;

    intr = sceKernelCpuSuspendIntr();
    err = (s32)SCE_ERROR_ERRNO_FILE_NOT_FOUND;  /* id not registered */
    for (i = 0; i < 2; i++) {
        if (g_insEjectCb[i].id == id) {
            g_insEjectCb[i].cbArg = NULL;
            g_insEjectCb[i].id = 0;
            g_insEjectCb[i].cb = NULL;
            g_insEjectCb[i].gp = 0;
            err = 0;
            break;
        }
    }
    sceKernelCpuResumeIntr(intr);
    return err;
}

/* 0x96d8  0x4FB913A3 - return the ATA interrupt state flag */
s32 sceUmdManGetIntrStateFlag(void)
{
    return sceAtaGetIntrStateFlag();
}

/* 0x9808  0x2CE918B1 - return the command-timeout alarm flag */
s32 sceUmdManGetCommandTimerFlag(void)
{
    return g_cmdTimerExpired;
}

// 0xa240  0x1f9afff4  TODO: reverse
s32 sceUmdManMediaPresent(void)
{
    return 0;
}

// 0xa2d8  0x78287331  TODO: reverse
s32 sceUmdManGetDiscInfo(void)
{
    return 0;
}

// 0xa334  0xb8dc7b48  TODO: reverse
s32 sceUmdManGetDiscInfo4VSH(void)
{
    return 0;
}

/* 0xa718  0x921E7B7D - return the cached media-ready flag */
s32 sceUmdManGetReadyFlag(void)
{
    return g_cachedPresence;
}

// 0xa724  0xd1478023  TODO: reverse
s32 sceUmdManGetUmdDiscInfo(void)
{
    return 0;
}

/* 0xa730  0x0F648A61 - read the v0xA460 word (semantics TODO) */
s32 sceUmdMan_driver_0F648A61(void)
{
    return g_a460;
}

/* 0xa73c  0x806CE160 - set the v0xA460 word (semantics TODO) */
void sceUmdMan_driver_806CE160(s32 value)
{
    g_a460 = value;
}

// 0xab3c  0x3a6de7d6  TODO: reverse
s32 sceUmdMan_driver_3A6DE7D6(void)
{
    return 0;
}

// 0xb460  0x57fdac38  TODO: reverse
s32 sceUmdMan_driver_57FDAC38(void)
{
    return 0;
}

/* 0xb49c  0x80D31D5D - register the single impose callback (saving caller's gp) */
s32 sceUmdManRegisterImposeCallBack(void *cb, void *cbArg)
{
    s32 intr;
    s32 gp;

    intr = sceKernelCpuSuspendIntr();
    __asm__ __volatile__ ("move %0, $gp" : "=r" (gp));
    g_imposeCbGp  = gp;
    g_imposeCbArg = cbArg;
    g_imposeCb    = cb;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0xb4f4  0x34375DB0 - clear the impose callback registration */
s32 sceUmdManUnRegisterImposeCallBack(void)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_imposeCbGp  = 0;
    g_imposeCbArg = NULL;
    g_imposeCb    = NULL;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0xb534  0x65E2B3E0 - query whether the drive is a DVD drive (via ATA) */
s32 sceUmdManIsDvdDrive(void)
{
    return sceAtaIsDvdDrive();
}

// 0xc8a4  0x17f40d76  TODO: reverse
s32 sceUmdMan_driver_17F40D76(void)
{
    return 0;
}

// 0xc8c8  0x1fe34641  TODO: reverse
s32 sceUmdManSoftReset(void)
{
    return 0;
}

/* 0xc8e4  0x3A05AC3C - query whether the drive is a UMD drive (via ATA) */
s32 sceUmdManIsUmdDrive(void)
{
    return sceAtaIsUmdDrive();
}

// 0xe288  0x291ae376  TODO: reverse
s32 sceUmdMan_driver_291AE376(void)
{
    return 0;
}

