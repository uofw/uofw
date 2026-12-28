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
 * sceAta_driver imports resolved by NID (no published name). These thin query
 * helpers take no arguments and return an s32 status/flag.
 */
extern s32 sceAta_driver_3F4388F8(void);   /* interrupt state flag */
extern s32 sceAta_driver_8B32C14C(void);   /* drive is a DVD drive */
extern s32 sceAta_driver_E0851D1A(void);   /* drive is a UMD drive */
extern s32 sceAta_driver_61368F99(void);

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
    return sceAta_driver_61368F99();
}

// 0x55f0  0x2cbe959b  TODO: reverse
s32 sceUmdExecReqSenseCmd(void)
{
    return 0;
}

// 0x56f0  0x5219af31  TODO: reverse
s32 sceUmdExecStartStopUnitCmd(void)
{
    return 0;
}

// 0x57c8  0x1b19a313  TODO: reverse
s32 sceUmdExecInquiryCmd(void)
{
    return 0;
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

// 0x5f1c  0x14d3381c  TODO: reverse
s32 sceUmdExecTestCmd(void)
{
    return 0;
}

// 0x6058  0x8da33bbd  TODO: reverse
s32 sceUmdExecAllocateFromReadCmd(void)
{
    return 0;
}

// 0x61a8  0xcc40bed8  TODO: reverse
s32 sceUmdExecReadCapacityCmd(void)
{
    return 0;
}

// 0x62a8  0xeb0841ce  TODO: reverse
s32 sceUmdExecModSenseCmd(void)
{
    return 0;
}

// 0x63b8  0x2c5f9a65  TODO: reverse
s32 sceUmdExecModSelectCmd(void)
{
    return 0;
}

// 0x64c8  0xbd974d70  TODO: reverse
s32 sceUmdExecGetEventStatusCmd(void)
{
    return 0;
}

// 0x65c4  0x5ac94a3c  TODO: reverse
s32 sceUmdExecPreventAllowMediaCmd(void)
{
    return 0;
}

// 0x669c  0xc615d6c9  TODO: reverse
s32 sceUmdExecPrefetch10Cmd(void)
{
    return 0;
}

// 0x6788  0x406e8f99  TODO: reverse
s32 sceUmdExecReadUMDStructureCmd(void)
{
    return 0;
}

// 0x68e8  0x27c1869a  TODO: reverse
s32 sceUmdExecGetMediaInfoCmd(void)
{
    return 0;
}

// 0x6a1c  0xeebf3121  TODO: reverse
s32 sceUmdExecSetLockLengthCmd(void)
{
    return 0;
}

// 0x6af8  0x77e81350  TODO: reverse
s32 sceUmdExecClearCacheInfoCmd(void)
{
    return 0;
}

// 0x6be8  0xb01f65ce  TODO: reverse
s32 sceUmdExecSeekCmd(void)
{
    return 0;
}

// 0x6ccc  0x50a22288  TODO: reverse
s32 sceUmdExecSetCDSpeedCmd(void)
{
    return 0;
}

// 0x6dc4  0x4d3f98af  TODO: reverse
s32 sceUmdExecAdjustDataCmd(void)
{
    return 0;
}

// 0x70f8  0xf861e69b  TODO: reverse
s32 sceUmdExecReadDiscInfoCmd(void)
{
    return 0;
}

// 0x7228  0xbeee1b85  TODO: reverse
s32 sceUmdManExecAtaCmd(void)
{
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
    return sceAta_driver_3F4388F8();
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
    return sceAta_driver_8B32C14C();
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
    return sceAta_driver_E0851D1A();
}

// 0xe288  0x291ae376  TODO: reverse
s32 sceUmdMan_driver_291AE376(void)
{
    return 0;
}

