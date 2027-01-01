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
 * Reverse engineered from the retail 6.60 umdman.prx; every export has a
 * full body. Retail reference addresses (.text linked at 0) are given in
 * comments for cross-checking. The two sceAta AHB-master imports resolve
 * against sceAta_driver (see uofw PR #167).
 */

#include <common_header.h>
#include <common_imp.h>
#include <interruptman.h>
#include <threadman_kernel.h>
#include <mediaman_kernel.h>
#include <syscon.h>
#include <clockgen.h>
#include <lowio_gpio.h>
#include <lowio_ddr.h>
#include <sysmem_utils_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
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
static s32    g_dmaAlarmFired;          /* v0xA3A0 - DMA transfer-timeout alarm fired flag */
static s32    g_umdActivated;           /* v0xA39C - "driver started" flag set by the
                                         * init/start path (sub_8a18); gates Activate */
static SceUID g_dmaEvf;                  /* v0x00C0 - DMA handshake event flag id */
static SceUID g_dmaSema;                 /* v0x00D0 - DMA completion semaphore, waited on
                                          * by the SPK-restart status sync and deleted by
                                          * the term path */
static s32    g_dmaSel;                  /* v0x00E0 - current DMA operation selector */
/*
 * SPK-restart DMA scratch buffers (retail .bss at v0x0000 / v0x0100, returned by
 * the two leaf accessors used by sceUmdManSPKRestart). The restart path hands
 * their addresses to a selector-1 DMA move (one 28-byte fragment from each); the
 * buffer contents are prepared by the firmware-load path (not yet reversed).
 * Sized to the addressed range; their absolute .bss offsets are independent.
 */
static u32    g_spkDmaTableA[7];         /* v0x0000 */
static u32    g_spkDmaTableB[7];         /* v0x0100 */
/*
 * Worker-thread priority bookkeeping. umdman runs three kernel threads; the
 * priority primitive (0x266580BB) changes all three together and caches each
 * thread's previous priority so the set can be rolled back on failure. The
 * thread ids and initial priorities are installed by the init path. The role
 * names (task / callback / DVD) are inferred from the call sites and may be
 * refined once the init path is recovered.
 */
static SceUID g_taskThreadId;            /* v0xA584 */
static s32    g_taskThreadPrio;          /* v0xA58C - cached task-thread priority */
static SceUID g_cbThreadId;              /* v0xA59C */
static s32    g_cbThreadPrio;            /* v0xA5A0 - cached callback-thread priority */
static SceUID g_dvdThreadId;             /* v0xA47C */
static s32    g_dvdThreadPrio;           /* v0xA480 - cached DVD-thread priority */
static s32    g_powerState;              /* v0xA5A8 - drive power-management state; the
                                          * media-swap handler rejects a disc change while
                                          * it is 1, the power subsystem (0x291AE376 etc.)
                                          * advances it */
/*
 * Power/command dispatch queue. The power subsystem keeps a small pool of
 * pre-allocated task nodes (g_taskPool) and a FIFO of queued power-state
 * transitions (g_taskQueue). Each node carries the target power-state bit in
 * its 'type' field; g_queuedTasks mirrors the OR of all queued type bits so a
 * pending transition can be tested without walking the list. Both the queue
 * and the pool are the same 5-word list header {count, busy, current, head,
 * tail}; the pool leaves 'busy'/'current' unused. (names inferred)
 */
typedef struct UmdTaskNode {
    s32 type;                       /* +0x00 - target power-state bit */
    s32 param;                      /* +0x04 - transition parameter */
    struct UmdTaskNode *next;       /* +0x08 */
} UmdTaskNode;

typedef struct UmdTaskList {
    s32 count;                      /* +0x00 */
    s32 busy;                       /* +0x04 */
    UmdTaskNode *current;           /* +0x08 - node the worker is processing */
    UmdTaskNode *head;              /* +0x0C */
    UmdTaskNode *tail;              /* +0x10 */
} UmdTaskList;                       /* 0x14 bytes */

static UmdTaskList g_taskQueue;          /* v0xA498 - active transition queue */
static UmdTaskList g_taskPool;           /* v0xA4AC - free node pool */
static UmdTaskNode g_taskNodes[16];      /* v0xA4C0 - backing storage for the pool nodes */
static SceUID g_taskEvf;                 /* v0xA590 - event flag kicking the dispatch
                                          * worker thread when work is queued (inferred) */
static SceUID g_dispatchThreadId;        /* v0xA588 - power/command dispatch worker thread
                                          * started by the dispatcher (inferred) */
/*
 * SPK/MKI context block (v0x01C0) and the sel-9 candidate context (v0x824C),
 * modelled as word-indexed buffers because retail walks them by byte offset
 * through pointer arithmetic. The sizes span the retail .bss regions between
 * the two symbols (and from the candidate block to the next global); only the
 * field offsets accessed below carry meaning (the module's own .bss layout is
 * assigned independently). Word [0] of the SPK block is the format-version word
 * read by GetFmtVersion / SPKCheckAuth and returned (as the MKI base) by
 * SPKGetMKI; word [3] (+0x0c) is the entry count and the stride-24 entry table
 * begins at +0x28. */
static u32    g_spkCtx[(0x824C - 0x01C0) / 4];     /* v0x01C0 */
static u32    g_spkCandCtx[(0x91C0 - 0x824C) / 4]; /* v0x824C */
static s32    g_spkFwRev;                /* v0x0194 - SPK firmware revision word, stored
                                          * with a +0x30000 bias (see F31D8208 / setter) */
static s32    g_dvdDiscPresent;          /* v0x0080 - cached DVD media-present flag returned
                                          * by MediaPresent on a DVD drive (writer TODO) */
static s32    g_modePagePending;         /* v0x008C - set when the drive's mode page still needs
                                          * rewriting; cleared once umdManRewriteModePage succeeds. */
static s32    g_dvdPrevPresent;          /* v0x0084 - last DVD presence seen by the event-status
                                          * poll; negative until the first poll (change latch) */
static s32    g_dvdPresentLatch;         /* v0x0088 - DVD presence snapshot taken when a status-change
                                          * task is processed; gates the impose notify on removal */
static s32    g_discInfoWord;            /* v0x0190 - packed disc-info word: type nibble in
                                          * bits 0-3, format info in bits 4-19 (writer TODO) */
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
/*
 * Second single-registrant callback (retail globals v0xA46C/A484/A488),
 * registered by 0x3A6DE7D6 and cleared by 0x57FDAC38. The worker-thread
 * dispatcher at retail 0xabd0 invokes it with the registrant's gp active;
 * the exact event it reports is reversed with that dispatcher (reviewer may
 * refine the name).
 */
static void  *g_detectCb;                  /* v0xA46C - callback entry point */
static s32    g_detectCbGp;                /* v0xA484 - registrant's gp */
static void  *g_detectCbArg;               /* v0xA488 - user argument */
static s32    g_detectCbFlag;              /* v0xA48C - registrant flag; when negative the
                                            * detect dispatcher forces a disc-change latch */
static s32    g_notifyState;               /* v0xA3C8 - gates detect-callback notify masking */
static u8     g_cachedDiscId[10];          /* v0xA3CC - last disc's 10-byte UMD id, cached by
                                            * the media-swap handler for change detection */
static s32    g_pendingEject;              /* v0xA5AC - pending-eject latch, paired with
                                            * g_discChanged and consumed by the eject path */
static s32    g_discChanged;               /* v0xA5B0 - pending insert/eject dispatch
                                            * argument; set by the status handlers and
                                            * consumed by the mount callback thread */
static SceUID g_driveStatEvf;              /* v0x91C0 - drive-status change event flag */
static s32    g_cachedPresence;            /* v0xA45C - cached media-presence flag */
static s32    g_a460;                       /* v0xA460 - get/set via exports 0F648A61 /
                                             * 806CE160; semantics not yet reversed */
/* UMD disc-information context (v0xA3D8), returned by GetUmdDiscInfo. The sel-9
 * allocation path adjusts the two free-space counters at +0x70 / +0x74. Sized
 * to the retail region up to g_a460; only those offsets carry meaning. */
static u32    g_umdDiscInfoCtx[(0xA460 - 0xA3D8) / 4]; /* v0xA3D8 */
static s32    g_lpnWakeupHold;             /* v0xA260 - when set, LPNNegateWakeup leaves
                                            * the Lepton wakeup line asserted (setter at
                                            * 0x4bbc; TODO: confirm exact semantics) */

/*
 * UMD drive context (retail .bss at v0x91CC). sceUmdManGetUmdDrive caches the
 * sceAta device-context handle at +0x00; the insert-event tail reads a disc-id
 * pointer at +0x40. The remaining fields are recovered as the lifecycle and
 * worker-thread code is reversed, so the struct size is provisional.
 */
typedef struct {
    SceAtaCtx *ata;                  /* +0x00 cached sceAta device context (the
                                      * context whose +0x04 Stop clears) */
    u8         reserved04[0x844 - 4];/* +0x04 .. (not yet recovered; incl. +0x40
                                      * disc-id read by the insert path) */
} UmdManDrive;

/*
 * Two drive/request contexts, retail .bss at v0x91CC and v0x9A10 (0x844 apart);
 * sceUmdManStop walks them by index. Only drive 0 is populated by the exports
 * reversed so far (GetUmdDrive); drive 1 is set up by the lifecycle code.
 */
static UmdManDrive g_umdDrive[2];          /* v0x91CC, v0x9A10 */

/*
 * Lifecycle / drive-power-sequencer globals (the init/start/term paths share
 * these). Placeholder .bss ids as above; only their relative layout matters.
 */
static SceSysEventHandler g_umdSysEvent;   /* v0x0040 - power SysEvent handler, registered by
                                            * the init path and unregistered by the term path */
static s32  g_drivePoweredUp;              /* v0x008C - latched when the mode-1 power-up path of
                                            * the drive-power sequencer completes (inferred) */
static s32  g_leptonPowerPending;          /* v0x91C4 - gate read on the mode-0 power-down path
                                            * of the drive-power sequencer (inferred); set by
                                            * umdManSetLeptonPowerPending (v0x4b98) */
static s32  g_driveFixupNeeded;            /* v0xA494 - when 1, the mode-1 power-up path runs the
                                            * firmware-version data fix-up command (inferred) */
static u8   g_driveFwVer[0xA29C - 0xA264]; /* v0xA264 - drive firmware-version string, matched
                                            * against "1.020" by the fix-up path */
static u8   g_driveCmdBuf[0xA39C - 0xA29C];/* v0xA29C - AdjustData scratch/response buffer */

/*
 * module_start command/worker subsystem globals (the 0x4300 closure). These
 * back the SPK DMA command buffers and the worker-thread command queue. Only
 * their relative layout matters; .bss placeholders as above.
 */
static u32  g_cmdDataBufA[4];              /* v0x0140 - SPK DMA command buffer A (inferred) */
static u32  g_cmdDataBufB[4];              /* v0x0180 - SPK DMA command buffer B (inferred) */
static s32  g_cachedDriveStatus;           /* v0xA458 - drive status cached under an interrupt
                                            * lock by the worker/callbacks (inferred) */
static s32  g_dispatchFlag;                /* v0xA464 - worker command-dispatch flag (inferred) */
/* v0xf2f0 - sub-interrupt callback block for the drive interrupt; no per-sub
 * callbacks (all NULL). */
static SceIntrCb g_driveSubIntrFunc;
/* v0xf31c - interrupt-handler options registered for the drive interrupt. */
static SceIntrHandler g_driveIntrOpt = {
    sizeof(SceIntrHandler),
    0x0000000A,
    &g_driveSubIntrFunc,
};
static SceUID g_cbEventFlag;               /* v0xA5A4 - event flag kicking the
                                            * "SceUmdManMount" callback thread */
/* v0xA468 - set to 1 once a drive-detect sequence has completed at least once. */
static s32 g_dvdDetectDone;
static s32    g_taskCbArg;                 /* v0xA598 - second argument passed to the
                                            * per-task dispatch callback by the worker thread. */
static s32    g_qtgpInstalled;             /* v0xA490 - set once the drive's QTGP2/QTGP3 media
                                            * keys have been installed for the current disc. */
/* <<< MSGLOBAL INSERT POINT >>> */

/* GPIO line that drives the Lepton (UMD) wake-up request (bit 25) */
#define UMDMAN_LPN_WAKEUP_GPIO 0x02000000

s32   sceUmdManSPKRestart(s32 apitype);
void *sceUmdManGetUmdDrive(s32 arg);
void *sceUmdManGetUmdDiscInfo(void);

/* InitForKernel import used by the selector-9 allocation path (0xe430). */
extern s32 sceKernelApplicationType(void);

/* sceUmd export used by the notify path, not declared in mediaman_kernel.h */
extern SceUID sceUmdGetDetectUMDCallBackId(void);

/* SysMemForKernel export (0xF3BDB718): records the running disc's UMD data
 * string in the kernel's system game-info block (not declared in the headers
 * umdman includes). */
extern s32 SysMemForKernel_F3BDB718(char *discData);

/*
 * sceAta_driver imports (real 6.60 names; NIDs unchanged). These thin query
 * helpers take no arguments and return an s32 status/flag.
 */
extern s32 sceAtaGetIntrStateFlag(void);           /* 0x3F4388F8 */
extern s32 sceAtaSetIntrStateFlag(s32 flags);      /* 0x96B01017 */
extern s32 sceAtaClearIntrStateFlag(s32 flags);    /* 0x68DEA2FF */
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
extern s32 sceAtaGetIntrFlag(void);                                   /* 0x24AD2A7A */
extern s32 sceAtaSetIntrFlag(s32 flag);                               /* 0x1C81BDE8 */
extern s32 sceAtaSetDriveStat(s32 device, s32 stat);                  /* 0x110D3739 */
extern s32 sceAtaClearDriveStat(s32 device, s32 stat);                /* 0x7BBA095C */
extern s32 sceUmdGetSuspendResumeMode(void);                          /* 0x899B5C41 */
extern s32 sceAtaAhbEnableIntr(s32 arg);                              /* 0xBE6261DA */
/* 0x682ADF9A - program the ATA AHB transfer-block parameters (not in ata.h). */
extern s32 sceAtaAhbSetAtaBlock(s32 arg1, s32 arg2, s32 arg3, s32 arg4,
                                s32 arg5, s32 arg6);                  /* 0x682ADF9A */

/* 0xD225B43E - fetch the sceAta device context handle (not in ata.h). */
extern SceAtaCtx *sceAtaGetAtaDrive(void);                            /* 0xD225B43E */
extern u32 *sceAtaAhbGetAtaBlock(s32 arg);                            /* 0x489DDBE8 */

/* 0x93380AE8 - start the drive and return its command context handle. */
extern SceAtaCtx *sceAtaStart(s32 device);                            /* 0x93380AE8 */
/* 0x59FCB60A - stop the drive. */
extern s32 sceAtaStop(s32 mode);                                      /* 0x59FCB60A */
/* 0xD530C7D2 - program the ATA transfer-block control word for the drive. */
extern s32 sceAtaSetupAtaBlock(SceAtaCtx *ctx, s32 control);          /* 0xD530C7D2 */
/* 0x80FFF6B3 - flush/finalise an in-progress transfer (sceAta internal). */
extern s32 sceAtaAhbGetAHBusMaster(void *arg);                        /* 0x80FFF6B3 */

/*
 * sceAta_driver imports used only by the drive-power sequencer (not in ata.h).
 * 0x12805193 reprograms the ATA AHB bus; the other three are the bus-setup /
 * power-down helpers invoked around a drive power transition.
 */
extern s32 sceAtaAhbSetupBus(void);                                  /* 0x12805193 */
extern s32 sceAtaAhbIDEResetAssert(void);                             /* 0x4222D6F3 */
extern s32 sceAtaAhbIDEResetNegate(void);                             /* 0x4D225674 */
extern s32 sceAta_driver_A6EF2040(void);                             /* 0xA6EF2040 */
extern s32 sceAtaRegisterMediumPresentCallBack(s32 (*cb)(void));                  /* 0xB13F6489 */

/* Forward declaration: exported below (0x2CE918B1), used by the DMA engine. */
s32 sceUmdManGetCommandTimerFlag(void);
s32 sceUmdManGetReadyFlag(void);
s32 sceUmdManGetIntrStateFlag(void);

/* Exports/helpers defined further down, called by the Term drive-power sequencer. */
s32 sceUmdManChangePowerMode(void *drive, s32 mode);
s32 sceUmdManLPNNegateWakeup(void);
s32 sceUmdExecAdjustDataCmd(s32 opcode, void *drive, void *cdb, void *buf);
static s32 umdManSetDoorGpioMode(void);

/* sceSysreg_driver: the ATA bus clock is gated around each command. */
extern s32 sceSysregAtaBusClockEnable(void);                          /* 0x16909002 */
extern s32 sceSysregAtaBusClockDisable(void);                         /* 0xB6C10DF0 */

/*
 * DMA-engine leaves defined later in the file (near the DMA controller block),
 * forward-declared here because the sceUmdManSPKRestart path below precedes them.
 */
static s32  umdManDmaEngineEnable(void);
static void umdManDmaOrCtrl(u32 bits);
static s32  umdManDmaIssue(s32 sel);
static s32  umdManDmaWait(s32 sel, u32 *out, s32 arg);
static s32  umdManDmaCheckStatus(u32 *out);
static s32  umdManDmaDispatch(s32 sel, s32 len, const u32 *desc);

/*
 * Imports used only by the lifecycle back-half (module_reboot_before and its
 * SPK re-authentication helpers). sceKernelDcacheWritebackRange comes from
 * <sysmem_utils_kernel.h>; the ATAPI IE command engine's Exec/AccessDataPort
 * variants come from <ata.h>. The rest are not declared by the headers umdman
 * includes, so they stay declared locally here.
 */
extern s32  LoadExecForKernel_BC26BEEF(void *opt, s32 notUpdater);    /* 0xBC26BEEF */
extern s32  LoadExecForKernel_A5ECA6E3(s32 (*cb)(void));              /* 0xA5ECA6E3 - register pre-reboot UMD hook */
extern s32  sceKernelTerminateThread(SceUID thid);                    /* 0x616403BA */
extern s32  sceIdStorageLookup(u16 key, u32 offset, void *buf, u32 len); /* 0x6FE062D1 */
extern s32  sceSysregAtaResetEnable(void);                            /* 0x64C8E8DD */
extern s32  sceSysregAtaIoDisable(void);                              /* 0xEB5C723A */
extern s32  sceSysregAtaClkDisable(void);                             /* 0xFC5CDD48 */
extern s32  sceSysregAtaClkSelect(s32 clk);                           /* 0x9057C9E2 */
extern s32  sceKernelDipsw(u32 reg);                                  /* 0x86010FCB */
extern s32  sceAtaCheckPacketCmdCompleteIE(SceAtaCtx *ctx, s32 len);  /* 0x2F774AE3 */
extern s32  sceAtaScanDevice(void);                                   /* 0x6E639701 */
extern s32  sceAtaSetCreatAtapiCmd(void *buf);                        /* 0xC144826E */

/*
 * Private leaves of the reboot-before path, defined after it near the end of
 * the file (names of the opaque SPK helpers are inferred).
 */
static s32  umdManDisableDriveSubIntr(void);           /* v0x90c8, inferred */
static void umdManTerminateCbThread(void);             /* v0xe15c, inferred */
static s32  umdManQueryMediaPresent(void);             /* v0xa29c, inferred */
static s32  umdManSpkStart(s32 arg);                   /* v0xa5f0, inferred */
static s32  umdManSpkExec(s32 device);                 /* v0xbf2c, inferred */
static s32  umdManSpkKeyBufSize(void);                 /* v0x01cc, inferred */
static s32  umdManSpkReadIdStorage(s32 size);          /* v0x0234, inferred */
static s32  umdManSpkLoadIdStorage(void);              /* v0x2628, inferred */
static s32  umdManAtaExecPacketClass1IE(void *drive);  /* v0x4a54, inferred */
static s32  umdManExecReqSenseIE(void *drive, void *buf, s32 len); /* v0x6ff8, inferred */
static s32  umdManCacheFwVer(void *drive);             /* v0x7b10, inferred */
static void umdManSetLeptonPowerPending(s32 value);    /* v0x4b98 */

/*
 * SysMemForKernel QTGP imports (declared in sysmem_kernel.h, which is not
 * included here to avoid clashing with sysmem_utils_kernel.h).
 */
s32 sceKernelSetQTGP2(char *qtgp2);
s32 sceKernelGetQTGP3(char *qtgp3);
s32 sceKernelSetQTGP3(char *qtgp3);                                   /* 0xFC639A2B */

/* ModuleMgrForKernel boot-context queries (declared in modulemgr_kernel.h,
 * not included here). */
s32 sceKernelBootFrom(void);
s32 sceKernelInitApitype(void);

/*
 * Lifecycle helpers defined later in the file but called by
 * module_reboot_before above them, so forward-declared here.
 */
static SceUID umdManGetDriveStatEvf(void) __attribute__((noinline));
static __attribute__((noinline)) s32  umdManGetLeptonPowerPending(void);
static __attribute__((noinline)) s32  umdManGetActivated(void);
static __attribute__((noinline)) void umdManSetAtaIntrState(s32 flags);
static s32  umdManDispatchPower(s32 cmd, s32 param);
static __attribute__((noinline)) s32  umdManDrivePowerCtrl(s32 mode, s32 arg2);
static __attribute__((noinline)) s32  umdManReleaseDriveIntrHandlers(void);
s32 sceUmdManLPNAssertWakeup(void);

/*
 * Start-up helpers defined later in the file but called by module_start
 * (0x4300) above them, so forward-declared here.
 */
static void umdManSetBootFrom(s32 bootFrom);
static void umdManSetCachedDriveStatus(s32 status);
static void umdManSetCachedPresence(s32 present);
static void umdManSetDriveFixupFlag(s32 value);
static s32  umdManStartCallbackThread(void);
static void umdManDeleteCallbackThread(void);
static s32  umdManSetupDriveIntr(void);
static s32  umdManInitDoorGpio(void);
static s32  umdManRegisterReplaceCallbacks(void);
static s32  umdManRegisterInsertCallback(void);
static s32  umdManHandleMediaPresent(s32 insert);
static s32  umdManHandleMediaAbsent(s32 reason);
static s32  umdManTaskInit(s32 (*cb)(s32, s32), s32 cbArg);
static s32  umdManProcessTask(s32 type, s32 arg);
static s32  umdManProcessTaskUmd(s32 type, s32 arg);
static s32  umdManQueryMediaPresentCb(void *arg);
static s32  umdManDisableDriveSubIntrs(void);
static s32  umdManDeleteDmaSema(void);
static void umdManSetActivated(s32 flag);
s32 sceUmdManGetDiscInfo(void *info);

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

/* DMA bus-clock/busy reset helper, defined with the DMA engine below. */
static s32 umdManDmaReset(void) __attribute__((noinline));

/* ATAPI packet formatter (0x4c54), registered with sceAta via 0xC144826E by the
 * drive-command helpers; forward-declared as some call sites precede it. */
static s32 umdManFormatPacket(void *req, s32 opcode, const u8 *param);

/*
 * ATAPI command leaves defined further down but called by the earlier
 * drive-management exports (inquiry/read-ahead/cached-read probes).
 */
s32 sceUmdExecReqSenseCmd(void *drive, void *buf, s32 len);
s32 sceUmdExecInquiryCmd(void *drive, void *cdb, void *buf);
s32 sceUmdExecModSenseCmd(void *drive, void *cdb, void *buf);
s32 sceUmdExecModSelectCmd(void *drive, void *cdb, void *buf);

/* Forward declaration: exported below (0x1F9AFFF4), used by the power-mode
 * state machine (0xA684063D). */
s32 sceUmdManMediaPresent(void);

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

/* 0x94c4 - set the detect-callback notify-mode flag (kept out-of-line to match
 * the retail call site) */
static __attribute__((noinline)) void umdManSetNotifyState(s32 state)
{
    g_notifyState = state;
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
 * Fixed 32-byte disc identifier (retail rodata at v0xF328). When the disc that
 * is inserted matches this string the handler enables the masked notify mode
 * (g_notifyState = 1); every other disc clears it.
 */
static const char g_specialDiscId[32] __attribute__((nonstring)) =
    "ULJS-00001|CCCD9317C815B9F5|0001";

/*
 * Copy the drive's 10-byte UMD id into the cache. Retail inlines this as an
 * unaligned 4+4+1+1 byte move (lwl/lwr/swl/swr) at each of its three call
 * sites, so force it inline and read/write through unaligned words to match.
 */
static inline __attribute__((always_inline))
void umdManCacheDiscId(const void *discId)
{
    typedef u32 u32_unaligned __attribute__((aligned(1)));
    const u8 *s = (const u8 *)discId;

    *(u32_unaligned *)(g_cachedDiscId + 0) = *(const u32_unaligned *)(s + 0);
    *(u32_unaligned *)(g_cachedDiscId + 4) = *(const u32_unaligned *)(s + 4);
    g_cachedDiscId[8] = s[8];
    g_cachedDiscId[9] = s[9];
}

/*
 * 0x94d0 - reconcile the drive's freshly read disc id against the cached one
 * after an insert event. On a DVD drive the id is cached and compared so a disc
 * change can be detected (and rejected with 0x80210001-class status while the
 * drive is mid power transition); on a UMD drive the id is cached when the
 * caller asks (arg2 != 0). In every case that reaches the tail, the id is also
 * matched against the special-disc signature to set the notify-masking mode,
 * and the current id is registered with the kernel game-info block.
 *
 * Retail reuses SysMemForKernel_F3BDB718()'s return value as the argument to
 * sceKernelCpuResumeIntr() on the no-cache path (the suspend return is
 * discarded there); reproduced faithfully below.
 */
static s32 umdManHandleMediaSwap(void *discId, s32 arg2)
{
    s32 intr;

    if (sceAtaIsDvdDrive()) {
        if (g_cachedDiscId[0] == 0) {
            /* nothing cached yet: adopt this disc's id */
            sceKernelCpuSuspendIntr();
            intr = SysMemForKernel_F3BDB718(discId);
            umdManCacheDiscId(discId);
            g_discChanged = 1;
            sceKernelCpuResumeIntr(intr);
        } else if (memcmp(discId, g_cachedDiscId, 10) == 0) {
            /* same disc still present: just re-register it */
            intr = sceKernelCpuSuspendIntr();
            SysMemForKernel_F3BDB718(discId);
            sceKernelCpuResumeIntr(intr);
            return 0;
        } else {
            /* a different disc */
            intr = sceKernelCpuSuspendIntr();
            if (g_powerState == 1) {
                /* mid power transition: refuse the swap */
                sceUmdSetErrorStatus(0x80210007);
                sceKernelCpuResumeIntr(intr);
                return 0x80210007;
            }
            SysMemForKernel_F3BDB718(discId);
            umdManCacheDiscId(discId);
            g_discChanged = 1;
            sceKernelCpuResumeIntr(intr);
        }
    } else {
        /* UMD drive */
        intr = sceKernelCpuSuspendIntr();
        if (arg2 != 0)
            umdManCacheDiscId(discId);
        SysMemForKernel_F3BDB718(discId);
        sceKernelCpuResumeIntr(intr);
        if (arg2 == 0)
            return 0;
    }

    umdManSetNotifyState(memcmp(discId, g_specialDiscId, 32) == 0 ? 1 : 0);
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
             * Insert events (bit 0x10) finish by reconciling the swapped disc
             * through sceUmdManGetUmdDrive / umdManHandleMediaSwap.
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
/* SPK-restart DMA bridge helpers                                           */
/* ======================================================================== */

/*
 * 0x05f4 - DMA status gate used by the SPK-restart path. Rejects a negative
 * apitype, then (under a short critical section bracketed by the DMA completion
 * semaphore) inspects the engine status register (0xBDF00018): bit 0x10 marks a
 * pending transfer that must be acknowledged, bit 0x100 selects between a plain
 * status write-back and OR-ing the restart bit. apitype 0xB0 (UMD) takes the
 * acknowledge-only branch; other types also set status bit 0.
 */
static s32 umdManSpkDmaStatusSync(s32 apitype)
{
    u32 status;

    if (apitype < 0)
        return 0x80211005;

    pspSync();
    status = *(volatile u32 *)0xBDF00018;
    if ((status & 0x10) == 0)
        return (apitype == 0xB0) ? 0 : 0x80211005;

    sceKernelWaitSema(g_dmaSema, 1, NULL);
    if ((status & 0x100) != 0) {
        if (apitype == 0xB0)
            *(volatile u32 *)0xBDF00018 = *(volatile u32 *)0xBDF00018;
    } else {
        if (apitype != 0xB0)
            *(volatile u32 *)0xBDF00018 |= 1;
    }
    sceKernelSignalSema(g_dmaSema, 1);
    return 0;
}

/*
 * 0x07d8 - arm the DMA interrupt/source bits: for each set flag OR the matching
 * bit into the DMA control register (0xBDF00028), bracketed by sync. Retail
 * passes the first eight flags in a0..a3/t0..t3 and the last two on the stack;
 * the compiler marshals them as ordinary arguments here.
 */
static void umdManDmaArmSources(s32 b0, s32 b1, s32 b2, s32 b3, s32 b4,
                                s32 b5, s32 b6, s32 b7, s32 b8, s32 b9)
{
    pspSync();
    if (b0) *(volatile u32 *)0xBDF00028 |= 0x1;
    if (b1) *(volatile u32 *)0xBDF00028 |= 0x2;
    if (b2) *(volatile u32 *)0xBDF00028 |= 0x10;
    if (b3) *(volatile u32 *)0xBDF00028 |= 0x20;
    if (b4) *(volatile u32 *)0xBDF00028 |= 0x40;
    if (b5) *(volatile u32 *)0xBDF00028 |= 0x80;
    if (b6) *(volatile u32 *)0xBDF00028 |= 0x10000;
    if (b7) *(volatile u32 *)0xBDF00028 |= 0x20000;
    if (b8) *(volatile u32 *)0xBDF00028 |= 0x40000;
    if (b9) *(volatile u32 *)0xBDF00028 |= 0x80000;
    pspSync();
}

/* 0x1754 - kick the selector-11 DMA used by the restart path: OR the control
 * bits, issue selector 11 and, on success, wait for the transfer to drain. */
static s32 umdManSpkDmaKick11(void)
{
    u32 waitOut;
    s32 r;

    umdManDmaOrCtrl(0xF0003);
    r = umdManDmaIssue(11);
    if (r == 0)
        r = umdManDmaWait(11, &waitOut, 0);
    return r;
}

/* 0x17a4 / 0x17b0 - base-address accessors for the two SPK-restart DMA scratch
 * buffers (retail returns &global+0 and &global+0x100). Kept noinline so the
 * restart path's two jal call sites match. */
static void * __attribute__((noinline)) umdManSpkDmaTableA(void)
{
    return g_spkDmaTableA;
}

static void * __attribute__((noinline)) umdManSpkDmaTableB(void)
{
    return g_spkDmaTableB;
}

/* 0x1ef4 - conditional selector-2 DMA kick: only runs while the engine's
 * transfer-count register (0xBDF0001C) is below 17. On an issue success it
 * waits for the transfer; on an issue failure it samples the completion
 * status instead. */
static s32 umdManSpkDmaKick2(void)
{
    u32 statusOut;
    s32 r;

    if (*(volatile u32 *)0xBDF0001C >= 17)
        return 0;

    umdManDmaOrCtrl(0xF0003);
    r = umdManDmaIssue(2);
    if (r == 0)
        return umdManDmaWait(2, &statusOut, 0);
    return umdManDmaCheckStatus(&statusOut);
}

/* 0x1f68 - set the engine "transfer armed" bit (0x4) in control register
 * 0xBDF00038, bracketed by sync. */
static void __attribute__((noinline)) umdManDmaArmTransfer(void)
{
    u32 v = *(volatile u32 *)0xBDF00038;

    pspSync();
    *(volatile u32 *)0xBDF00038 = v | 4;
    pspSync();
}

/* 0x2c94 - run the selector-1 scatter/gather DMA move for the descriptor 'desc':
 * OR the control bits, program the descriptor (dispatch), issue selector 1 and
 * wait for completion, returning the first error encountered. */
static s32 umdManSpkDmaMove(const u32 *desc)
{
    u32 waitOut;
    s32 r;

    if (desc == NULL)
        return 0x80010016;

    umdManDmaOrCtrl(0xF0003);
    r = umdManDmaDispatch(1, 0, desc);
    if (r != 0)
        return r;
    r = umdManDmaIssue(1);
    if (r != 0)
        return r;
    return umdManDmaWait(1, &waitOut, 0);
}

/*
 * 0x1f8c  0xED53D164 - UMD/ATA controller hardware bring-up. Enables the ATA bus
 * clock and the DMA engine, kicks the selector-11 priming transfer, arms the
 * engine, then enables UMD interrupt 6 and its sub-interrupts 1..7. It builds a
 * selector-1 DMA move descriptor from the two scratch tables (one 28-byte
 * fragment each), gates it through umdManSpkDmaStatusSync, arms every DMA source
 * and, for a UMD drive (apitype 0xB0), runs the selector-2 follow-up. Finally it
 * clears the cached disc-info word.
 */
s32 sceUmdManSPKRestart(s32 apitype)
{
    u32 desc[20];
    u32 *tableA;
    u32 *tableB;
    s32 r;

    sceSysregAtaBusClockEnable();
    umdManDmaEngineEnable();
    umdManSpkDmaKick11();
    umdManDmaEngineEnable();
    umdManDmaArmTransfer();

    sceKernelEnableIntr(6);
    sceKernelEnableSubIntr(6, 1);
    sceKernelEnableSubIntr(6, 2);
    sceKernelEnableSubIntr(6, 3);
    sceKernelEnableSubIntr(6, 4);
    sceKernelEnableSubIntr(6, 5);
    sceKernelEnableSubIntr(6, 6);
    sceKernelEnableSubIntr(6, 7);

    tableA = umdManSpkDmaTableA();
    tableB = umdManSpkDmaTableB();

    /* Selector-1 move: six source fragment pointers (only the first carries a
     * non-zero 28-byte size) and four destination fragment pointers. */
    desc[0]  = (u32)(tableA + 0);
    desc[1]  = (u32)(tableA + 1);
    desc[2]  = (u32)(tableA + 2);
    desc[3]  = (u32)(tableA + 3);
    desc[4]  = (u32)(tableA + 4);
    desc[5]  = (u32)(tableA + 5);
    desc[6]  = 28;
    desc[7]  = 0;
    desc[8]  = 0;
    desc[9]  = 0;
    desc[10] = 0;
    desc[11] = 0;
    desc[12] = (u32)(tableB + 0);
    desc[13] = (u32)(tableB + 1);
    desc[14] = (u32)(tableB + 2);
    desc[15] = (u32)(tableB + 3);
    desc[16] = 28;
    desc[17] = 0;
    desc[18] = 0;
    desc[19] = 0;

    r = umdManSpkDmaStatusSync(apitype);
    if (r >= 0)
        umdManSpkDmaMove(desc);

    umdManDmaArmSources(1, 1, 1, 1, 1, 1, 1, 1, 1, 1);

    if (apitype == 0xB0)
        umdManSpkDmaKick2();

    g_discInfoWord = 0;
    return 0;
}

/*
 * 0x4300 - module entry. Lowers its own priority, reads the boot/application
 * context to pick the initial power state, resets the drive status, then
 * (unless the drive is a reboot-time Lepton drive being gated off) creates the
 * drive-status event flag, starts the callback and task threads, registers the
 * mediaman insert/eject/activate/get-info callbacks and the drive interrupt,
 * and kicks the initial power-up sequence. On any set-up failure it unwinds the
 * resources created so far and asks to be unloaded (SCE_KERNEL_NO_RESIDENT).
 */
s32 module_start(SceSize argc, const void *argp)
{
    s32 bootFrom;
    s32 apitype;
    SceUID evf;
    s32 (*cb)(s32, s32);
    s32 ret;
    s32 cbThreadStarted;
    s32 allowReplace;

    (void)argc;
    (void)argp;

    sceKernelChangeThreadPriority(0, 13);
    bootFrom = sceKernelBootFrom();
    apitype = sceKernelInitApitype();
    sceUmdClearDriveStatus(1);
    sceUmdSetDriveStatus(0);
    umdManSetBootFrom(bootFrom);

    if (bootFrom == 0x30 || bootFrom == 0x40) {
        if (apitype == 0x116 || apitype == 0x117) {
            g_powerState = 1;
            allowReplace = 0;
        } else {
            g_powerState = 0;
            allowReplace = 1;
        }
    } else if (sceKernelApplicationType() == 256) {
        g_powerState = 2;
        allowReplace = 1;
    } else {
        g_powerState = 1;
        allowReplace = 0;
    }

    sceKernelSetAllowReplaceUmd(allowReplace);

    if (apitype == 768 && sceAtaIsUmdDrive() != 0) {
        sceSysconResetDevice(2, 1);
        sceClockgenLeptonClkDisable();
        sceSysconCtrlLeptonPower(0);
        umdManSetActivated(0);
    }

    umdManSetCachedDriveStatus(0);
    umdManSetCachedPresence(0);
    umdManSetDriveFixupFlag(0);
    g_leptonPowerPending = 0;
    g_discChanged = 1;
    g_pendingEject = 1;

    evf = sceKernelCreateEventFlag("SceUmdManState", 513, 0, NULL);
    if (evf < 0)
        return SCE_KERNEL_NO_RESIDENT;
    g_driveStatEvf = evf;

    ret = SCE_KERNEL_RESIDENT;
    cbThreadStarted = 0;
    do {
        if (umdManStartCallbackThread() < 0) {
            ret = SCE_KERNEL_NO_RESIDENT;
            break;
        }
        cbThreadStarted = 1;

        if (sceAtaIsDvdDrive() != 0) {
            cb = umdManProcessTask;
        } else {
            g_lpnWakeupHold = 0;
            if (umdManInitDoorGpio() < 0) {
                ret = SCE_KERNEL_NO_RESIDENT;
                break;
            }
            cb = umdManProcessTaskUmd;
        }

        if (umdManTaskInit(cb, 0) < 0) {
            ret = SCE_KERNEL_NO_RESIDENT;
            break;
        }

        sceUmdRegisterMediaPresentCallBack(
            (s32 (*)(void *))sceUmdManMediaPresent, NULL);
        sceUmdRegisterActivateCallBack(
            (s32 (*)(s32, void *))umdManHandleMediaPresent, NULL);
        sceUmdRegisterDeactivateCallBack(
            (s32 (*)(s32, void *))umdManHandleMediaAbsent, NULL);
        sceUmdRegisterGetUMDInfoCallBack(
            (s32 (*)(SceUmdDiscInfo *))sceUmdManGetDiscInfo,
            (SceUmdDiscInfo *)umdManQueryMediaPresentCb);
        sceAtaRegisterMediumPresentCallBack(umdManQueryMediaPresent);
        umdManRegisterReplaceCallbacks();
        umdManRegisterInsertCallback();

        if (umdManSetupDriveIntr() != 0) {
            ret = SCE_KERNEL_NO_RESIDENT;
            break;
        }

        umdManSetAtaIntrState(16);
        umdManDispatchPower(1024, -1);
        umdManDispatchPower(16, -1);

        if (sceAtaIsUmdDrive() != 0 && umdManQueryMediaPresent() != 0) {
            umdManSetAtaIntrState(2);
            umdManDispatchPower(2, -1);
        }

        return SCE_KERNEL_RESIDENT;
    } while (0);

    /* Set-up failed: unwind in reverse and ask to be unloaded. */
    if (cbThreadStarted)
        umdManDeleteCallbackThread();
    sceAta_driver_A6EF2040();
    sceUmdUnRegisterReplaceCallBack();
    sceUmdUnRegisterMediaPresentCallBack();
    sceUmdUnRegisterActivateCallBack();
    sceUmdUnRegisterGetUMDInfoCallBack();
    umdManDisableDriveSubIntrs();
    umdManReleaseDriveIntrHandlers();
    umdManDeleteDmaSema();
    umdManDrivePowerCtrl(0, 0);
    sceKernelDeleteEventFlag(g_driveStatEvf);
    return ret;
}

/*
 * 0x9ddc - reboot-phase handler. Under an interrupt lock it tears the drive
 * subsystem down (disables the door sub-interrupt, drops the wake-up request,
 * stops the callback thread and parks the power state), then waits for the ATA
 * layer to report idle. If a Lepton power transition is pending it brings the
 * drive back the way the activation state requires, and when LoadExec is doing
 * a full reboot (not an in-place update) it re-authenticates the UMD drive and
 * finally gates the drive hardware off. arg0 is the LoadExec reboot parameter.
 */
s32 module_reboot_before(void *arg0, s32 arg1, s32 arg2, s32 arg3)
{
    s32 evf;
    s32 intr;
    u32 bits;

    (void)arg1;
    (void)arg2;
    (void)arg3;

    evf  = umdManGetDriveStatEvf();
    intr = sceKernelCpuSuspendIntr();
    if (sceAtaIsUmdDrive() != 0) {
        umdManDisableDriveSubIntr();
        sceUmdManLPNNegateWakeup();
    }
    umdManSetAtaIntrState(8);
    umdManSetCachedPresence(0);
    umdManTerminateCbThread();
    umdManDispatchPower(8, -1);
    sceKernelCpuResumeIntr(intr);
    sceKernelWaitEventFlag(evf, 4, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
                           &bits, NULL);

    if (umdManGetLeptonPowerPending() != 0) {
        if (umdManGetActivated() == 1) {
            umdManSpkStart(0);
            umdManDmaReset();
            sceAtaDoSoftResetBit();
        } else if (sceAtaIsUmdDrive() != 0) {
            umdManDrivePowerCtrl(1, 0);
        } else if (sceAtaIsDvdDrive() != 0) {
            sceAtaAhbIDEResetAssert();
            sceKernelDelayThread(10000);
        }
    }

    if (LoadExecForKernel_BC26BEEF(arg0, 0) > 0 && sceAtaIsUmdDrive() != 0) {
        if (umdManQueryMediaPresent() != 0)
            sceUmdManLPNAssertWakeup();
    }

    umdManReleaseDriveIntrHandlers();

    if (LoadExecForKernel_BC26BEEF(arg0, 0) == 0 && sceAtaIsUmdDrive() != 0 &&
        sceSysconGetLeptonPowerCtrl() != 0) {
        sceSysregAtaIoDisable();
        sceSysregAtaResetEnable();
        sceSysregAtaBusClockDisable();
        sceSysregAtaClkDisable();
        sceSysconResetDevice(2, 1);
        sceClockgenLeptonClkDisable();
        sceSysconCtrlLeptonPower(0);
    }

    return 0;
}

/* ---- remaining SPK / query exports ---- */

// 0x2148  0xf5b8ed7b
/* Decode the SPK format-version word into a small version code: bit 16 set
 * (0x10000) means version 1; otherwise bit 8 or bit 16 within the 0x10100
 * mask means version 2; neither means 0. The word is read through the same
 * accessor the sel-9 path uses (inlined here to a direct load). */
s32 sceUmdManGetFmtVersion(void)
{
    s32 fmt = (s32)g_spkCtx[0];

    if ((fmt & 0x10000) != 0)
        return 1;
    return (fmt & 0x10100) != 0 ? 2 : 0;
}

// 0x2478  0xfb74b6e9
/* Return the base address of the SPK media-key (MKI) buffer: the SPK context
 * block at v0x01C0, shared with GetFmtVersion/SPKCheckAuth (which read its
 * leading format-version word). umdManBuildReadDesc() (mode 8) fills a DMA
 * descriptor from this pointer. Retail: lui/addiu returning &global+0x1C0;
 * kept noinline so the call site matches the retail jal. */
void * __attribute__((noinline)) sceUmdManSPKGetMKI(void)
{
    return g_spkCtx;
}

// 0x2944  0xaef07041
/* Authentication is considered satisfied while the SPK format-version word is
 * at or below 0x10001 (a signed comparison in retail). */
s32 sceUmdManSPKCheckAuth(void)
{
    return (s32)g_spkCtx[0] <= 0x10001 ? 1 : 0;
}

// 0x2970  0xf31d8208
/* Return the stored SPK firmware revision with its +0x30000 bias removed. */
s32 sceUmdMan_driver_F31D8208(void)
{
    return g_spkFwRev - 0x30000;
}

/*
 * Forward declarations for drive-lifecycle helpers that sceUmdManInit and
 * umdManSpkDmaInit call but which are defined further down this file.
 */
static s32 umdManDmaEngineEnable(void);
static s32 umdManDrivePowerCtrl(s32 mode, s32 arg2);
static void umdManSetActivated(s32 flag);
static s32 umdManQueryMediaPresent(void);
static s32 umdManReadDoorGpioBit(void);
static s32 umdManDeleteDmaSema(void);
static s32 umdManReleaseDriveIntrHandlers(void);
static s32 umdManDisableDriveSubIntrs(void);
void sceUmdMan_driver_806CE160(s32 value);

/*
 * 0x9940 - enable the drive door/media sub-interrupt (interrupt 4, sub 24)
 * under an interrupt lock; the symmetric counterpart of
 * umdManDisableDriveSubIntrs.
 */
static __attribute__((noinline)) s32 umdManEnableDriveSubIntr(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceKernelEnableSubIntr(4, 24);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/*
 * 0x0 - initialise the SPK/DMA bridge for drive `apitype`. Creates the DMA
 * completion semaphore and handshake event flag ("SceUmdManBridge"). When the
 * hardware transfer-count register (0xBDF0001C) reads 0 it brings the DMA
 * engine up, primes it with the selector-11 transfer, arms the transfer and
 * assembles the selector-1 scatter/gather descriptor from the two SPK scratch
 * tables (gated by a status sync). It then clears the disc-info word, arms all
 * ten DMA source bits and, on the engine-idle path, runs the descriptor move.
 * Returns 0 on success or the first failing call's error code.
 */
static __attribute__((noinline)) s32 umdManSpkDmaInit(s32 apitype)
{
    SceUID sema;
    SceUID evf;
    u32 dmaCount;
    void *tableA;
    void *tableB;
    u32 desc[20];
    s32 ret;

    dmaCount = *(volatile u32 *)0xBDF0001C;

    sema = sceKernelCreateSema("SceUmdManBridge", 0, 1, 1, NULL);
    g_dmaSema = sema;
    if (sema < 0)
        return sema;

    evf = sceKernelCreateEventFlag("SceUmdManBridge", 0, 0, NULL);
    g_dmaEvf = evf;
    if (evf < 0) {
        sceKernelDeleteSema(g_dmaSema);
        return evf;
    }

    if (dmaCount == 0) {
        umdManDmaEngineEnable();
        ret = umdManSpkDmaKick11();
        if (ret != 0)
            return ret;

        umdManDmaEngineEnable();
        umdManDmaArmTransfer();
        tableA = umdManSpkDmaTableA();
        tableB = umdManSpkDmaTableB();

        desc[0]  = (u32)tableA;
        desc[1]  = (u32)((u8 *)tableA + 4);
        desc[2]  = (u32)((u8 *)tableA + 8);
        desc[3]  = (u32)((u8 *)tableA + 12);
        desc[4]  = (u32)((u8 *)tableA + 16);
        desc[5]  = (u32)((u8 *)tableA + 20);
        desc[6]  = 28;
        desc[7]  = 0;
        desc[8]  = 0;
        desc[9]  = 0;
        desc[10] = 0;
        desc[11] = 0;
        desc[12] = (u32)tableB;
        desc[13] = (u32)((u8 *)tableB + 4);
        desc[14] = (u32)((u8 *)tableB + 8);
        desc[15] = (u32)((u8 *)tableB + 12);
        desc[16] = 28;
        desc[17] = 0;
        desc[18] = 0;
        desc[19] = 0;

        ret = umdManSpkDmaStatusSync(apitype);
        if (ret != 0)
            return ret;
    }

    g_discInfoWord = 0;
    umdManDmaArmSources(1, 1, 1, 1, 1, 1, 1, 1, 1, 1);

    if (dmaCount == 0)
        return umdManSpkDmaMove(desc);
    return 0;
}

/*
 * 0x2f68  0xDA67B566 - bring a drive up for `apitype`. Zeroes both drive
 * contexts, then for apitype 192 (CD) activates the driver, enables the ATA
 * clock/IO and AHB block and initialises the SPK/DMA bridge; for apitype 176
 * (UMD) it runs the Lepton power-on, matches the wake-up line to media
 * presence, enables the ATA clock/IO and AHB block, initialises the bridge and
 * waits up to ten seconds for the drive door sense line before enabling the
 * door sub-interrupt and kicking the selector-2 DMA. On success it records
 * status 0x80210001; any failure tears the partially-initialised drive back
 * down. Other apitypes return 0x80211005.
 */
s32 sceUmdManInit(s32 apitype)
{
    s32 i;
    s32 status;
    s32 intr;

    for (i = 0; i < 2; i++) {
        u8 *d = (u8 *)&g_umdDrive[i];

        *(void **)(d + 0x40) = d + 0x3B7;
        g_umdDrive[i].ata = NULL;
        *(s32 *)(d + 0x04) = -1;
        *(s32 *)(d + 0x0C) = -1;
        *(s32 *)(d + 0x14) = -1;
        *(s32 *)(d + 0x10) = -1;
        *(s32 *)(d + 0x20) = 0;
        *(s32 *)(d + 0x24) = 0;
        memset(d + 0x28, 0, 24);
    }

    sceUmdMan_driver_806CE160(0);

    if (apitype == 176) {
        status = umdManDrivePowerCtrl(-1, 0);
        if (status != 0)
            goto teardown_subintr;

        if (umdManQueryMediaPresent() != 0)
            sceUmdManLPNAssertWakeup();
        else
            sceUmdManLPNNegateWakeup();

        sceAtaEnableClkIo(SCE_ATA_CLKIO_ALL);
        sceAtaAhbSetAtaBlock(1, 32, 0, 1, 1, 2);
    } else if (apitype == 192) {
        umdManSetActivated(1);
        sceAtaEnableClkIo(SCE_ATA_CLKIO_ALL);
        sceAtaAhbSetAtaBlock(1, 32, 0, 1, 1, 1);
    } else {
        return 0x80211005;
    }

    status = umdManSpkDmaInit(apitype);
    if (status != 0)
        goto teardown_release;

    if (apitype == 176) {
        u32 startTime = sceKernelGetSystemTimeLow();

        while (umdManReadDoorGpioBit() == 0) {
            if ((sceKernelGetSystemTimeLow() - startTime) > 0x989680) {
                status = 0x80211022;
                goto teardown_full;
            }
            sceKernelDelayThread(10000);
        }

        umdManEnableDriveSubIntr();
        status = umdManSpkDmaKick2();
        if (status < 0)
            goto teardown_full;
    }

    intr = sceKernelCpuSuspendIntr();
    g_errorStatus = 0x80210001;
    sceKernelCpuResumeIntr(intr);
    return status;

teardown_full:
    umdManDeleteDmaSema();
teardown_release:
    umdManReleaseDriveIntrHandlers();
    umdManDrivePowerCtrl(0, 0);
teardown_subintr:
    umdManDisableDriveSubIntrs();
    return status;
}

/* 0x8af0 - read the "driver started" flag (kept out-of-line to match the
 * retail call site). */
static __attribute__((noinline)) s32 umdManGetActivated(void)
{
    return g_umdActivated;
}

/*
 * 0x3510  0xCB794884 - activate the UMD drive. Requires the driver to have been
 * started (g_umdActivated) and media to be present; if a drive-status change is
 * in progress (ATA interrupt-state bit 1), clears and waits on the drive-status
 * event flag for it to settle, then reports 0 when the drive is ready or the
 * last error status otherwise.
 */
s32 sceUmdManActivate(void)
{
    s32 intr;
    s32 ret;

    if (umdManGetActivated() == 0)
        return 0xC0210006;
    if (sceUmdManMediaPresent() == 0)
        return 0x80210003;

    intr = sceKernelCpuSuspendIntr();
    if ((sceUmdManGetIntrStateFlag() & 2) != 0) {
        sceKernelClearEventFlag(g_driveStatEvf, ~1);
        sceKernelCpuResumeIntr(intr);
        ret = sceKernelWaitEventFlag(g_driveStatEvf, 1, SCE_KERNEL_EW_OR,
                                     NULL, NULL);
        if (ret < 0)
            return ret;
    } else {
        sceKernelCpuResumeIntr(intr);
    }

    if (sceUmdManGetReadyFlag() == 1)
        return 0;
    return g_errorStatus;
}

/*
 * 0x24fc - read the UMD DMA engine status register (0xBDF00018) and decode the
 * attached drive's ATAPI signature: the low 9 status bits equal to 0x111 mark a
 * CD/DVD drive (0xC0); anything else is a UMD drive (0xB0).
 */
static s32 umdManReadDriveSignature(void) __attribute__((noinline));
static s32 umdManReadDriveSignature(void)
{
    u32 status;

    pspSync();
    status = *(volatile u32 *)0xBDF00018;
    pspSync();
    return ((status & 0x1FF) == 0x111) ? 0xC0 : 0xB0;
}

/* 0x37f4 - thin forwarder to umdManReadDriveSignature (kept out-of-line to
 * match the retail call chain). */
static s32 umdManGetDriveSignature(void) __attribute__((noinline));
static s32 umdManGetDriveSignature(void)
{
    return umdManReadDriveSignature();
}

/*
 * 0x35e0  0x8CFED611 - start the UMD drive (drive id 0): bring the sceAta drive
 * up, record its command context, stamp the drive id and the detected drive
 * signature into the context, and program the ATA transfer block. Returns the
 * drive handle, or NULL if the drive could not be started.
 */
void *sceUmdManStart(s32 device)
{
    UmdManDrive *drive;
    SceAtaCtx *ata;
    u32 control;

    drive = sceUmdManGetUmdDrive(device);
    if (drive == NULL)
        return NULL;

    ata = sceAtaStart(device);
    drive->ata = ata;
    if (ata == NULL)
        return NULL;

    ata->device = (u8)device;
    control = UMDMAN_ATA_SIGNATURE(ata) | umdManGetDriveSignature();
    *(u32 *)((u8 *)ata + 0x08) = control;
    if (sceAtaSetupAtaBlock(ata, control) != 0)
        return NULL;
    return drive;
}

/*
 * 0x2e4 - enable the UMD DMA engine: if its enable register (0xBDF00008) is
 * clear, set bit 0. A shared leaf of the stop / restart paths.
 */
static s32 umdManDmaEngineEnable(void) __attribute__((noinline));
static s32 umdManDmaEngineEnable(void)
{
    pspSync();
    if (*(volatile u32 *)0xBDF00008 == 0) {
        *(volatile u32 *)0xBDF00008 |= 1;
        pspSync();
    }
    return 0;
}

/*
 * 0x365c  0xCAD31025 - stop the drive(s) and clear the pending-request field
 * (+0x04 of the sceAta command context) of the selected drive. 'mode' 1 stops
 * drive 1, 16 stops both drives, anything else stops drive 0 (also finalising
 * any in-progress sceAta transfer first). The drive is reset and the DMA engine
 * re-enabled in every case.
 */
void sceUmdManStop(s32 mode)
{
    u8 buf[16];
    int i;

    if (mode == 1) {
        umdManDmaReset();
        umdManDmaEngineEnable();
        sceAtaStop(0);
        *(s32 *)((u8 *)g_umdDrive[1].ata + 4) = 0;
    } else if (mode == 16) {
        umdManDmaReset();
        umdManDmaEngineEnable();
        sceAtaStop(128);
        for (i = 0; i < 2; i++)
            *(s32 *)((u8 *)g_umdDrive[i].ata + 4) = 0;
    } else {
        sceAtaAhbGetAHBusMaster(buf);
        umdManDmaReset();
        umdManDmaEngineEnable();
        sceAtaStop(0);
        *(s32 *)((u8 *)g_umdDrive[0].ata + 4) = 0;
    }
}

/*
 * 0xdb68 - set the task thread's priority, caching the previous value. Returns
 * the previous (cached) priority on success, or the error from the priority
 * change. Kept out-of-line so the retail jal call sites are reproduced.
 */
static __attribute__((noinline)) s32 umdManSetTaskThreadPriority(s32 priority)
{
    s32 oldPriority = g_taskThreadPrio;
    s32 ret = sceKernelChangeThreadPriority(g_taskThreadId, priority);
    if (ret < 0)
        return ret;
    g_taskThreadPrio = priority;
    return oldPriority;
}

/*
 * 0xe180 - set the callback thread's priority, caching the previous value.
 * Same shape as umdManSetTaskThreadPriority.
 */
static __attribute__((noinline)) s32 umdManSetCbThreadPriority(s32 priority)
{
    s32 oldPriority = g_cbThreadPrio;
    s32 ret = sceKernelChangeThreadPriority(g_cbThreadId, priority);
    if (ret < 0)
        return ret;
    g_cbThreadPrio = priority;
    return oldPriority;
}

/*
 * 0xb3ec - set the DVD thread's priority, caching the previous value. Unlike
 * the other two this is a no-op on non-DVD media: the cached priority is
 * returned unchanged when the drive is not a DVD drive.
 */
static __attribute__((noinline)) s32 umdManSetDvdThreadPriority(s32 priority)
{
    s32 oldPriority = g_dvdThreadPrio;
    s32 ret;

    if (sceAtaIsDvdDrive() == 0)
        return oldPriority;

    ret = sceKernelChangeThreadPriority(g_dvdThreadId, priority);
    if (ret < 0)
        return ret;
    g_dvdThreadPrio = priority;
    return oldPriority;
}

/*
 * 0x371c  0x266580BB - change all three worker threads' priorities as a unit:
 * the task thread to the requested priority, the callback thread to
 * priority + 1 and the DVD thread to priority - 1. If a later change fails the
 * earlier ones are restored. Returns the task thread's previous priority on
 * success, or the first error encountered.
 */
s32 sceUmdManChangeStateMachineThreadPriority(s32 priority)
{
    s32 taskOldPriority;
    s32 ret;

    taskOldPriority = umdManSetTaskThreadPriority(priority);
    if (taskOldPriority < 0)
        return taskOldPriority;

    ret = umdManSetCbThreadPriority(priority + 1);
    if (ret < 0) {
        umdManSetTaskThreadPriority(taskOldPriority);
        return ret;
    }

    ret = umdManSetDvdThreadPriority(priority - 1);
    if (ret < 0) {
        umdManSetCbThreadPriority(taskOldPriority + 1);
        umdManSetTaskThreadPriority(taskOldPriority);
        return ret;
    }

    return taskOldPriority;
}

/*
 * 0x37a8  0x47E2B6D8 - return the UMD drive context, refreshing its cached
 * sceAta handle. Only the zero request is served; the handle is re-fetched and
 * stored, and the context is returned only when a handle is present.
 */
void *sceUmdManGetUmdDrive(s32 arg)
{
    void *ret = NULL;

    if (arg == 0) {
        SceAtaCtx *ata = sceAtaGetAtaDrive();
        g_umdDrive[0].ata = ata;
        if (ata != NULL)
            ret = &g_umdDrive[0];
    }
    return ret;
}

/*
 * 0x3810  0xD372D6F3 - probe whether the drive is ready with an ATAPI TEST UNIT
 * READY (opcode 0). No data phase; the packet class is set directly to 1.
 */
s32 sceUmdManCheckDeviceReady(void *drive)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (*(void **)drive == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    ata->packetClass = 1;
    ata->desc2 = &desc;
    ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 0, (s32)0);

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * 0x38c4  0xE779ECEF - run an ATAPI INQUIRY (allocation length in allocLen),
 * retrying under a two-second command alarm. A busy result (0x8021100F) is
 * followed by a REQUEST SENSE into the drive context scratch before retrying;
 * a fired command timer aborts with 0x80010074.
 */
s32 sceUmdManGetInquiry(void *drive, s32 allocLen, void *buf)
{
    u8 cdb[16];
    SceUID alarmId;
    s32 ret;

    cdb[0] = 0;
    cdb[1] = 0;
    cdb[2] = (u8)allocLen;

    alarmId = sceUmdManSetAlarm(2000000);
    for (;;) {
        ret = 0x80010074;
        if (sceUmdManGetCommandTimerFlag() == 1)
            break;
        ret = sceUmdExecInquiryCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(10000);
    }
    sceUmdManCancelAlarm(alarmId);
    return ret;
}

/*
 * The five read-ahead / cache tuning calls below share one shape: they are
 * no-ops on a DVD drive, then drive a vendor MODE SENSE (opcode 8, page byte
 * count 22) under a 20-second command alarm, flip one bit (or write a few
 * bytes) in the returned mode page, and write it back with a MODE SELECT
 * (opcode 16). A busy status (0x8021100F) triggers a REQUEST SENSE into the
 * drive-context scratch (drive + 40) before the next attempt, 0x80211020
 * fails out as 0x80210001, and a fired command timer aborts with 0x80010074.
 * The retail code only cancels the alarm on the success path.
 */

/*
 * 0x39a8  0x1EC3FD42 - switch the drive to uncached reads by setting bit 0 of
 * mode-page byte 10. The MODE SENSE loop here does NOT poll the command timer.
 */
s32 sceUmdManSetUnCachedRead(void *drive)
{
    u8 cdb[16];
    u8 buf[22];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;

    cdb[1] = 8;
    cdb[4] = 22;
    cdb[5] = 0;
    cdb[0] = 8;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        ret = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(3000);
    }

    if ((buf[10] & 1) != 0)
        return 0;
    buf[10] |= 1;
    cdb[0] = 16;

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(3000);
    }
    sceUmdManCancelAlarm(alarmId);
    return 0;
}

/*
 * 0x3b48  0x88162E10 - switch back to cached reads. The page is written back
 * unchanged whenever bit 0 of byte 10 is set; the alarm is cancelled and
 * re-armed across the MODE SENSE / MODE SELECT phases.
 */
s32 sceUmdManSetCachedRead(void *drive)
{
    u8 cdb[16];
    u8 buf[22];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;

    cdb[1] = 8;
    cdb[4] = 22;
    cdb[5] = 0;
    cdb[0] = 8;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(3000);
    }

    sceUmdManCancelAlarm(alarmId);
    if ((buf[10] & 1) == 0)
        return 0;
    cdb[0] = 16;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(3000);
    }
    sceUmdManCancelAlarm(alarmId);
    return 0;
}

/*
 * 0x3d10  0x43894A44 - enable read-ahead by clearing bit 5 of mode-page byte
 * 20. Does nothing if the bit is already clear.
 */
s32 sceUmdManSetEnableReadAhead(void *drive)
{
    u8 cdb[16];
    u8 buf[22];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;

    cdb[1] = 8;
    cdb[4] = 22;
    cdb[5] = 0;
    cdb[0] = 8;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(3000);
    }

    sceUmdManCancelAlarm(alarmId);
    if ((buf[20] & 0x20) == 0)
        return 0;
    buf[20] &= ~0x20;
    cdb[0] = 16;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(3000);
    }
    sceUmdManCancelAlarm(alarmId);
    return 0;
}

/*
 * 0x3ee4  0xF62A8245 - program the read-ahead sizes. Three 16-bit values are
 * written big-endian into mode-page bytes 12..17. MODE SENSE is retried until
 * byte 8 bit 3 reports the page is valid; the MODE SELECT phase polls at 1 ms.
 */
s32 sceUmdManSetReadAheadSize(void *drive, s32 arg1, s32 arg2, s32 arg3)
{
    u8 cdb[16];
    u8 buf[22] = { 0 };
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;

    cdb[1] = 8;
    cdb[4] = 22;
    cdb[5] = 0;
    cdb[0] = 8;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (ret == 0) {
            if ((buf[8] & 8) != 0)
                break;
        } else if ((u32)ret == 0x8021100F) {
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        } else if ((u32)ret == 0x80211020) {
            return 0x80210001;
        }
        sceKernelDelayThread(3000);
    }

    sceUmdManCancelAlarm(alarmId);
    buf[12] = (u8)((u32)arg1 >> 8);
    buf[13] = (u8)arg1;
    buf[14] = (u8)((u32)arg2 >> 8);
    buf[15] = (u8)arg2;
    buf[16] = (u8)((u32)arg3 >> 8);
    buf[17] = (u8)arg3;
    cdb[0] = 16;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    return 0;
}

/*
 * 0x4108  0xCADCF4E0 - disable read-ahead by setting bit 5 of mode-page byte
 * 20. Both loops poll at 1 ms; the MODE SENSE loop also treats 0x8021100D the
 * same as a busy status.
 */
s32 sceUmdManSetDisableReadAhead(void *drive)
{
    u8 cdb[16];
    u8 buf[22];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;

    cdb[1] = 8;
    cdb[4] = 22;
    cdb[5] = 0;
    cdb[0] = 8;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F || (u32)ret == 0x8021100D)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(1000);
    }

    sceUmdManCancelAlarm(alarmId);
    if ((buf[20] & 0x20) != 0)
        return 0;
    buf[20] |= 0x20;
    cdb[0] = 16;
    alarmId = sceUmdManSetAlarm(20000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1)
            return 0x80010074;
        ret = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        else if ((u32)ret == 0x80211020)
            return 0x80210001;
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    return 0;
}

/* 0x2f48 - SPK entry match predicate. An entry matches the request only if
 * its key1 is negative (a wildcard-flagged entry) and the bitwise-OR of the
 * two request words equals the entry key0. */
static s32
umdManSpkMatchKey(u32 key0, s32 key1, u32 arg0, u32 arg1)
{
    if (key1 >= 0)
        return 0;
    return ((arg0 | arg1) == key0) ? 1 : 0;
}

/* 0x2e1c - scan the SPK context's stride-24 entry table ('count' entries,
 * the first 16 bytes past 'table') for one that matches the request; return 1
 * on the first match, 0 if none. */
static s32
umdManSpkMatchReq(u32 *table, s32 count, u32 arg0, u32 arg1)
{
    u32 *entry = table + 4;             /* +0x10 */
    s32  i;

    for (i = 0; i < count; i++, entry += 6) {   /* stride 0x18 */
        if (umdManSpkMatchKey(entry[0], (s32)entry[1], arg0, arg1) == 1)
            return 1;
    }
    return 0;
}

/* 0x2904 - validate a request against the live SPK context: the OR of the two
 * request words must match a wildcard entry in the context table. */
static s32
umdManSpkValidateReq(u32 arg0, u32 arg1)
{
    return (umdManSpkMatchReq(g_spkCtx + 6, (s32)g_spkCtx[3], arg0, arg1) == 1)
               ? 1 : 0;
}

/* 0x49ec  0x32FB5BB9 - validate a UMD media request. DVD media is always
 * accepted; otherwise require present media and a request that matches the
 * SPK context. The first argument is ignored (as in retail). */
s32 sceUmdManValidateUMD(s32 unused, u32 *req)
{
    (void)unused;
    if (req == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 1;
    if (sceUmdManMediaPresent() == 0)
        return 0;
    return umdManSpkValidateReq(req[1], req[2]);
}

/* 0x4b20  0x40BE225B - return the last recorded error status word */
s32 sceUmdManGetErrorStatus(void)
{
    return g_errorStatus;
}

/* 0x4b8c - read the Lepton power-pending gate (inferred). */
static __attribute__((noinline)) s32 umdManGetLeptonPowerPending(void)
{
    return g_leptonPowerPending;
}

/* 0xc848 - read the firmware-fix-up gate (inferred). */
static __attribute__((noinline)) s32 umdManGetDriveFixupFlag(void)
{
    return g_driveFixupNeeded;
}

/* 0x7ba8 - address of the drive firmware-version string buffer. */
static __attribute__((noinline)) void *umdManGetDriveFwVerBuf(void)
{
    return g_driveFwVer;
}

/* 0x7bb4 - address of the AdjustData command/response buffer. */
static __attribute__((noinline)) void *umdManGetDriveCmdBuf(void)
{
    return g_driveCmdBuf;
}

/* 0x8a18 - interrupt-locked setter of the "driver activated" flag. */
static __attribute__((noinline)) void umdManSetActivated(s32 flag)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_umdActivated = flag;
    sceKernelCpuResumeIntr(intr);
}

/* 0x93dc - clear both insert/eject callback slots. */
static __attribute__((noinline)) void umdManClearInsEjectCallbacks(void)
{
    s32 i;

    for (i = 0; i < 2; i++) {
        g_insEjectCb[i].id = 0;
        g_insEjectCb[i].gp = 0;
        g_insEjectCb[i].cbArg = NULL;
        g_insEjectCb[i].cb = NULL;
    }
}

/* 0x917c - put GPIO port 26 into mode 2 under an interrupt lock (inferred). */
static __attribute__((noinline)) s32 umdManReleasePort26Gpio(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(26, 2);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x91c4 - enable the door GPIO (port 24) input interrupt (inferred). */
static __attribute__((noinline)) s32 umdManEnableDoorGpioIntr(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(24, 1);
    if (ret >= 0)
        ret = sceGpioSetIntrMode(24, 4);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x9230 - drive GPIO port 25 to mode 0 under an interrupt lock (inferred). */
static __attribute__((noinline)) s32 umdManDriveDoorGpioLow(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(25, 0);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x99d0 - put GPIO port 25 into mode 2 under an interrupt lock (inferred). */
static __attribute__((noinline)) s32 umdManSetPort25GpioMode(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(25, 2);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x9868 - release the door GPIO: port 26, then door port 24, to mode 2 (inferred). */
static __attribute__((noinline)) s32 umdManReleaseDoorGpio(void)
{
    s32 intr;
    s32 ret;

    umdManReleasePort26Gpio();
    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(24, 2);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x1d54 - release the drive sub-interrupt handlers (intr 6, sub 1..7). */
static __attribute__((noinline)) s32 umdManReleaseDriveSubIntrs(void)
{
    s32 ret;

    sceKernelDisableSubIntr(6, 1);
    sceKernelDisableSubIntr(6, 2);
    sceKernelDisableSubIntr(6, 3);
    sceKernelDisableSubIntr(6, 4);
    sceKernelDisableSubIntr(6, 5);
    sceKernelDisableSubIntr(6, 6);
    sceKernelDisableSubIntr(6, 7);

    ret = sceKernelReleaseSubIntrHandler(6, 1); if (ret < 0) return ret;
    ret = sceKernelReleaseSubIntrHandler(6, 2); if (ret < 0) return ret;
    ret = sceKernelReleaseSubIntrHandler(6, 3); if (ret < 0) return ret;
    ret = sceKernelReleaseSubIntrHandler(6, 4); if (ret < 0) return ret;
    ret = sceKernelReleaseSubIntrHandler(6, 5); if (ret < 0) return ret;
    ret = sceKernelReleaseSubIntrHandler(6, 6); if (ret < 0) return ret;
    ret = sceKernelReleaseSubIntrHandler(6, 7);
    return ret < 0 ? ret : 0;
}

/* 0x9814 - disable the DMA sub-interrupts (intr 4, sub 24 and 26). */
static __attribute__((noinline)) s32 umdManDisableDriveSubIntrs(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    sceKernelDisableSubIntr(4, 24);
    ret = sceKernelDisableSubIntr(4, 26);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x2660 - final DMA kick, then delete the DMA completion semaphore. */
static __attribute__((noinline)) s32 umdManDeleteDmaSema(void)
{
    s32 ret;

    ret = umdManSpkDmaKick11();
    sceKernelDeleteSema(g_dmaSema);
    return ret;
}

/* 0x98b8 - release the drive interrupt handlers and the power SysEvent handler. */
static __attribute__((noinline)) s32 umdManReleaseDriveIntrHandlers(void)
{
    s32 intr;

    umdManClearInsEjectCallbacks();
    if (sceAtaIsUmdDrive() != 0) {
        intr = sceKernelCpuSuspendIntr();
        sceKernelReleaseSubIntrHandler(4, 24);
        sceKernelReleaseSubIntrHandler(4, 26);
        sceKernelCpuResumeIntr(intr);
        umdManReleaseDoorGpio();
    }
    umdManReleaseDriveSubIntrs();
    sceKernelReleaseIntrHandler(6);
    return sceKernelUnregisterSysEventHandler(&g_umdSysEvent);
}

/*
 * 0x45ec - firmware-version-gated data fix-up. A drive whose firmware version is
 * not "1.020" is issued an AdjustData command under a 20s alarm, retrying every
 * 500us; a drive command that reports sense error 0x8021100F is cleared with a
 * REQUEST SENSE before the next attempt. DVD drives and the matching firmware
 * version need no fix-up (inferred name).
 */
static __attribute__((noinline)) s32 umdManDriveFwFixup(s32 opcode, void *drive)
{
    void *buf;
    void *fw;
    u16 cdb[2];
    SceUID alarm;
    s32 ret;

    buf = umdManGetDriveCmdBuf();
    fw = umdManGetDriveFwVerBuf();
    if (drive == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;
    if (strncmp((const char *)fw, "1.020", 5) == 0)
        return 0;

    cdb[0] = 0;
    cdb[1] = 256;
    alarm = sceUmdManSetAlarm(20000000);
    for (;;) {
        ret = 0x80010074;
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            ret = 0x802110A0;
            sceAtaDoSoftResetBit();
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1)
            break;
        ret = sceUmdExecAdjustDataCmd(opcode, drive, cdb, buf);
        if (ret == 0)
            break;
        if (ret == (s32)0x8021100F)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(500);
    }
    sceUmdManCancelAlarm(alarm);
    return ret;
}

/*
 * 0x7bc0 - the drive power sequencer. `mode` selects the transition: 1 powers the
 * drive up (Lepton power on, clocks, reset, SPK restart), -1 brings the Lepton
 * power up without the full drive bring-up, and 0 powers the drive down. It runs
 * at thread priority 8 and restores the caller's priority on exit (inferred name).
 */
static __attribute__((noinline)) s32 umdManDrivePowerCtrl(s32 mode, s32 arg2)
{
    void *drive;
    s32 curPrio;
    s32 tid;
    s32 ret;

    (void)arg2;
    drive = sceUmdManGetUmdDrive(0);
    if (drive == NULL)
        return 0x80010016;
    curPrio = sceKernelGetThreadCurrentPriority();
    tid = sceKernelGetThreadId();
    sceKernelChangeThreadPriority(tid, 8);

    if (mode == 1)
        goto mode1;
    if (mode == -1)
        goto modeNeg;

    /* ---- mode 0: power the drive down ---- */
    if (sceAtaIsUmdDrive() != 0) {
        if (sceSysconGetLeptonPowerCtrl() != 0)
            goto chk;
        umdManSetActivated(0);
        goto restore;
    }
chk:
    if (*(volatile u32 *)0xBD600010 != 0 && umdManGetLeptonPowerPending() != 0)
        goto pdPower;
    if (sceAtaIsUmdDrive() != 0) {
        umdManSetPort25GpioMode();
        umdManSetDoorGpioMode();
    }
clkOff:
    sceAtaDisableClkIo(SCE_ATA_CLKIO_ALL);
    if (sceAtaIsUmdDrive() != 0) {
        sceSysconResetDevice(2, 1);
        sceClockgenLeptonClkDisable();
        sceSysconCtrlLeptonPower(0);
    }
    umdManSetActivated(0);
    umdManSetCachedPresence(0);
restore:
    sceKernelChangeThreadPriority(tid, curPrio);
    return 0;

pdPower:
    if (sceAtaIsUmdDrive() != 0)
        sceUmdManLPNNegateWakeup();
    sceUmdManChangePowerMode(drive, 256);
    if (sceAtaIsUmdDrive() != 0) {
        sceUmdManLPNNegateWakeup();
        umdManSetPort25GpioMode();
    }
    sceAtaAhbIDEResetAssert();
    goto clkOff;

modeNeg:
    if (sceAtaIsUmdDrive() == 0) {
        umdManSetActivated(1);
        goto restore;
    }
    if (sceSysconGetLeptonPowerCtrl() == 1) {
        umdManSetActivated(1);
        goto restore;
    }
    ret = sceSysconCtrlLeptonPower(1);
    if (ret < 0)
        goto err;
    ret = sceClockgenLeptonClkEnable();
    if (ret < 0)
        goto err;
    ret = sceSysconResetDevice(2, 0);
    if (ret < 0)
        goto err;
    umdManSetActivated(1);
    goto restore;
err:
    sceKernelChangeThreadPriority(tid, curPrio);
    return ret;

mode1:
    if (sceAtaIsUmdDrive() != 0) {
        umdManDriveDoorGpioLow();
        sceUmdManLPNNegateWakeup();
        if (sceSysconGetLeptonPowerCtrl() == 1) {
            umdManSetActivated(1);
            goto restore;
        }
        ret = sceSysconCtrlLeptonPower(1);
        if (ret < 0)
            goto err;
        ret = sceClockgenLeptonClkEnable();
        if (ret < 0)
            goto err;
        ret = sceSysconResetDevice(2, 0);
        if (ret < 0)
            goto err;
    }
    sceUmdSetDriveStatus(8);
    sceAtaEnableClkIo(SCE_ATA_CLKIO_ALL);
    sceUmdManSPKRestart(sceAtaIsDvdDrive() != 0 ? 192 : 176);
    sceAtaAhbIDEResetNegate();
    sceAtaAhbSetupBus();
    if (sceAtaIsUmdDrive() != 0) {
        sceKernelDelayThread(300000);
    } else {
        u8 st;
        s32 delay = 2000;

        do {
            sceKernelDelayThread(delay);
            delay = 1;
            st = *(volatile u8 *)0xBD70000E;
        } while ((s8)st < 0);
    }
    sceAtaWaitBusBusy1();
    umdManSetActivated(1);
    if (sceAtaIsUmdDrive() == 0)
        goto restore;
    umdManEnableDoorGpioIntr();
    if (umdManGetDriveFixupFlag() == 1)
        umdManDriveFwFixup(253, drive);
    g_drivePoweredUp = 1;
    goto restore;
}

/* 0x4bc8  0x0D3EA203 - tear the driver down: drop the sceUmd callbacks and the
 * sceAta hook, disable/release the drive interrupts, delete the DMA semaphore and
 * power the drive down. */
s32 sceUmdManTerm(void)
{
    sceAta_driver_A6EF2040();
    sceUmdUnRegisterReplaceCallBack();
    sceUmdUnRegisterMediaPresentCallBack();
    sceUmdUnRegisterActivateCallBack();
    sceUmdUnRegisterGetUMDInfoCallBack();
    umdManDisableDriveSubIntrs();
    umdManReleaseDriveIntrHandlers();
    umdManDeleteDmaSema();
    umdManDrivePowerCtrl(0, 0);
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

/* ======================================================================
 * UMD DMA / MediaEngine "read engine" (retail DMA controller @ 0xBDF00000).
 * WIP (reversed bottom-up): the pure MMIO leaves and the DMA transfer-timer
 * alarm cluster are in place; the descriptor builder, state machines, op
 * dispatcher and Read10/ReadMKI entries are still being added. Do NOT build
 * with -Werror until the subtree is complete (callers of these statics land
 * with Read10), see NOTES-umdman.md "ATOMIC Read10 COMMIT" for the plan.
 * ====================================================================== */

/* 0x9a78 - alarm handler for the DMA transfer timer: flags that it fired. */
static SceUInt umdManDmaAlarmHandler(void *common)
{
    (void)common;
    g_dmaAlarmFired = 1;
    return 0;
}

/* 0x97d0 - arm the DMA transfer-timeout alarm, clearing the "fired" flag. */
static SceUID umdManDmaSetAlarm(SceUInt usec)
{
    g_dmaAlarmFired = 0;
    return sceKernelSetAlarm(usec, umdManDmaAlarmHandler, NULL);
}

/* 0x9768 - cancel the DMA transfer-timeout alarm, clearing the "fired" flag. */
static s32 umdManDmaCancelAlarm(SceUID alarmId)
{
    g_dmaAlarmFired = 0;
    return sceKernelCancelAlarm(alarmId);
}

/* 0x97fc - read the DMA transfer-timeout "fired" flag. */
static __attribute__((noinline)) s32 umdManDmaGetAlarmFlag(void)
{
    return g_dmaAlarmFired;
}

/* 0x0918 - snapshot the DMA descriptor-engine state register (0xBDF00020). */
static __attribute__((noinline)) void umdManDmaSnapshotState(u32 *out)
{
    pspSync();
    *out = *(volatile u32 *)0xBDF00020;
    pspSync();
}

/* 0x2708 - set/clear the DMA run-enable bit (0xBDF00094). */
static __attribute__((noinline)) void umdManDmaSetRun(s32 enable)
{
    pspSync();
    *(volatile u32 *)0xBDF00094 = enable & 1;
    pspSync();
}

/* 0x1ed0 - OR bits into the DMA control register (0xBDF00028). */
static __attribute__((noinline)) void umdManDmaOrCtrl(u32 bits)
{
    pspSync();
    *(volatile u32 *)0xBDF00028 |= bits;
    pspSync();
}

/* 0x05dc - is the DMA channel still busy? (bit 0 of 0xBDF0001C) */
static __attribute__((noinline)) s32 umdManDmaBusy(void)
{
    u32 v;
    pspSync();
    v = *(volatile u32 *)0xBDF0001C;
    pspSync();
    return v & 1;
}

/* 0x0318 - read the DMA completion status (0xBDF00030) into *out and map the
 * status code to a driver error (0 = success / idle). */
static __attribute__((noinline)) s32 umdManDmaCheckStatus(u32 *out)
{
    u32 status;

    if (out == NULL)
        return 0x80010016;

    pspSync();
    status = *(volatile u32 *)0xBDF00030;
    *out = status;

    if (status == 0)
        return 0;
    if (status == 1)
        return 0x80211023;
    if ((status >= 2 && status <= 8) || status == 0xA)
        return 0x80211021;
    if (status == 9 || status == 0xB)
        return 0xC0212006;
    if (status == 12 || status == 13)
        return 0x80211022;
    return 0;
}

/* 0x0b88 - program the four scatter/gather descriptors into the DMA
 * controller (0xBDF00040..0x5C, address fields masked to the 29-bit physical
 * range) and trigger a transfer of 'len' bytes (0xBDF00090). The descriptor
 * block holds four addresses at +0..+12 and four sizes at +16..+28. */
static __attribute__((noinline)) s32 umdManDmaProgram(s32 len, const u32 *desc)
{
    u32 addr0 = desc[0], addr1 = desc[1], addr2 = desc[2], addr3 = desc[3];
    u32 size0 = desc[4], size1 = desc[5], size2 = desc[6], size3 = desc[7];

    pspSync();
    *(volatile u32 *)0xBDF00040 = addr0 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00044 = size0;
    *(volatile u32 *)0xBDF00048 = addr1 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0004C = size1;
    *(volatile u32 *)0xBDF00050 = addr2 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00054 = size2;
    *(volatile u32 *)0xBDF00058 = addr3 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0005C = size3;
    pspSync();
    pspSync();
    *(volatile u32 *)0xBDF00090 = len;
    pspSync();
    return 0;
}

/* 0x04cc - re-enable the ATA bus clock and, when the engine is running with
 * the relevant status bits set, drain the busy latch (0xBDF00014 bit 0) before
 * releasing it. Returns 0x80211016 if the engine is already busy. */
static __attribute__((noinline)) s32 umdManDmaReset(void)
{
    u32 reg14, reg1c, reg10;

    sceSysregAtaBusClockEnable();
    pspSync();
    reg14 = *(volatile u32 *)0xBDF00014;
    reg1c = *(volatile u32 *)0xBDF0001C;
    reg10 = *(volatile u32 *)0xBDF00010;
    if ((reg1c & 1) != 0 && (reg10 & 0xA) != 0) {
        if (reg14 != 0) {
            pspSync();
            return 0x80211016;
        }
        for (;;) {
            *(volatile u32 *)0xBDF00014 |= 1;
            if (*(volatile u32 *)0xBDF00014 == 0)
                break;
            sceKernelDelayThread(100);
        }
        sceAtaAhbSetAHBusMaster(0);
    }
    pspSync();
    return 0;
}

/* 0x03a8 - issue the DMA operation 'sel': enable the interrupt sources, arm
 * the transfer-timeout alarm, then spin until the channel is no longer busy
 * (polling the command-timer flag to bail out on timeout). On success latch
 * the selector into 0xBDF00010 (with the 0x100 start bit). */
static __attribute__((noinline)) s32 umdManDmaIssue(s32 sel)
{
    SceUID alarmId;

    sel &= 0xF;
    if (sel == 0 || sel >= 13)
        return 0x80211006;
    if ((sceAtaGetIntrFlag() & 2) != 0 && sel == 10)
        return 0x80211006;

    umdManDmaOrCtrl(0xE0073);
    alarmId = umdManDmaSetAlarm(0x7270E00);
    while (umdManDmaBusy() == 1) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceKernelClearEventFlag(g_dmaEvf, 0xFFFFF80F);
            umdManDmaCancelAlarm(alarmId);
            return 0x80211007;
        }
        sceKernelDelayThread(80);
    }
    umdManDmaCancelAlarm(alarmId);
    sceKernelClearEventFlag(g_dmaEvf, 0xFFFFF80F);
    pspSync();
    g_dmaSel = sel;
    *(volatile u32 *)0xBDF00010 = sel | 0x100;
    pspSync();
    return 0;
}

/* 0x2a70 - wait for the DMA operation 'sel' to complete. Selector picks a
 * strategy (jump table): a blocking event-flag wait, a fixed 3s-timeout wait,
 * or (sel 8/10, the bulk transfers) a transfer-length-scaled overall timeout
 * with a 1s inner poll loop that also watches the hard-timeout alarm and the
 * drive-door bit. Returns the mapped completion status, or an error. */
static s32 umdManDmaStateWait(s32 sel, s32 arg)
{
    u32 state;
    u32 outBits;
    SceUInt timeout;
    u32 status;
    SceUID alarmId;
    u32 len;
    SceUInt alarmUsec;
    s32 ret;

    (void)arg;
    umdManDmaSnapshotState(&state);
    if ((u32)sel >= 13)
        return 0;

    switch (sel) {
    case 1:
        sceKernelWaitEventFlag(g_dmaEvf, 1072, 1, &outBits, NULL);
        break;

    case 8:
    case 10:
        if (sel == 8) {
            alarmUsec = 30000000;
        } else {
            len = *(volatile u32 *)0xBDF00090;
            if (len < 8192)
                alarmUsec = 30000000;
            else if (len <= 0xFFFF)
                alarmUsec = 60000000;
            else if (len <= 0x1FFFF)
                alarmUsec = 90000000;
            else if (len <= 0x3FFFF)
                alarmUsec = 120000000;
            else if (len <= 0x7FFFF)
                alarmUsec = 150000000;
            else
                alarmUsec = 180000000;
        }
        alarmId = umdManDmaSetAlarm(alarmUsec);
        for (;;) {
            timeout = 1000000;
            if (umdManDmaGetAlarmFlag() == 1) {
                umdManDmaReset();
                return 0x80010074;
            }
            ret = sceKernelWaitEventFlag(g_dmaEvf, 1072, 1, &outBits, &timeout);
            if ((outBits & 0x420) != 0) {
                umdManDmaCancelAlarm(alarmId);
                return 0x80211020;
            }
            if (ret == 0) {
                umdManDmaCancelAlarm(alarmId);
                break;
            }
            if (ret != (s32)0x800201A8)
                continue;
            if ((*(volatile u8 *)0xBD70000E & 1) == 0)
                continue;
            umdManDmaCancelAlarm(alarmId);
            return 0x8021100F;
        }
        break;

    case 0:
    case 11:
        return 0;

    default:   /* 2,3,4,5,6,7,9,12 */
        timeout = 3000000;
        if (sceKernelWaitEventFlag(g_dmaEvf, 1072, 1, &outBits, &timeout) != 0)
            return 0x802110B1;
        break;
    }

    return umdManDmaCheckStatus(&status);
}

/* 0x0578 - run the DMA wait for 'sel' into *out, then re-enable the AHB
 * interrupt sources. On success the final controller status is read back
 * into *out; on error the raw wait result is returned. */
static s32 umdManDmaWait(s32 sel, u32 *out, s32 arg)
{
    s32 r;

    *out = 0;
    r = umdManDmaStateWait(sel, arg);
    if (r != 0) {
        sceAtaAhbEnableIntr(0x1330000);
        return r;
    }
    umdManDmaCheckStatus(out);
    sceAtaAhbEnableIntr(0x1330000);
    return 0;
}

/* 0x06c8 - program descriptor bank 2 (0xBDF00060..0x8C): six (address, size)
 * pairs, addresses masked to the 29-bit physical range. */
static __attribute__((noinline)) s32
umdManDmaProgramBank2(u32 addr0, u32 sz0, u32 addr1, u32 sz1, u32 addr2, u32 sz2,
                      u32 addr3, u32 sz3, u32 addr4, u32 sz4, u32 addr5, u32 sz5)
{
    pspSync();
    *(volatile u32 *)0xBDF00060 = addr0 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00064 = sz0;
    *(volatile u32 *)0xBDF00068 = addr1 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0006C = sz1;
    *(volatile u32 *)0xBDF00070 = addr2 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00074 = sz2;
    *(volatile u32 *)0xBDF00078 = addr3 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0007C = sz3;
    *(volatile u32 *)0xBDF00080 = addr4 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00084 = sz4;
    *(volatile u32 *)0xBDF00088 = addr5 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0008C = sz5;
    pspSync();
    return 0;
}

/* 0x17bc / 0x17c4 / 0x17cc - DMA dispatch hooks for the control selectors.
 * Retail leaves these as no-ops (placeholders); kept as distinct calls. */
static __attribute__((noinline)) s32 umdManDmaHook0(void) { return 0; }
static __attribute__((noinline)) s32 umdManDmaHook1(const void *desc) { (void)desc; return 0; }
static __attribute__((noinline)) s32 umdManDmaHook2(s32 len, const void *desc) { (void)len; (void)desc; return 0; }

/* 0x0a78 - selector 1 mover: program descriptor bank 2 from the first six
 * (address, size) pairs, then descriptor bank 1 (0xBDF00040..0x5C) from the
 * next four pairs. 'd' is the 20-word descriptor block (addresses at word
 * indices 0-5 & 12-15, sizes at 6-11 & 16-19). */
static __attribute__((noinline)) s32 umdManDmaMoveSel1(const u32 *d)
{
    umdManDmaProgramBank2(d[0], d[6], d[1], d[7], d[2], d[8],
                          d[3], d[9], d[4], d[10], d[5], d[11]);
    pspSync();
    *(volatile u32 *)0xBDF00040 = d[12] & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00044 = d[16];
    *(volatile u32 *)0xBDF00048 = d[13] & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0004C = d[17];
    *(volatile u32 *)0xBDF00050 = d[14] & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00054 = d[18];
    *(volatile u32 *)0xBDF00058 = d[15] & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0005C = d[19];
    pspSync();
    return 0;
}

/* 0x0c5c - selector 9 mover tail: program descriptor bank 2 only. */
static __attribute__((noinline)) s32 umdManDmaMoveSel9(const u32 *d)
{
    umdManDmaProgramBank2(d[0], d[6], d[1], d[7], d[2], d[8],
                          d[3], d[9], d[4], d[10], d[5], d[11]);
    return 0;
}

/* 0x0cbc - selector 8 mover: program descriptor bank 1 and trigger a transfer
 * of 'len' bytes (identical to the selector-10 programmer). */
static __attribute__((noinline)) s32 umdManDmaProgram8(s32 len, const u32 *desc)
{
    u32 addr0 = desc[0], addr1 = desc[1], addr2 = desc[2], addr3 = desc[3];
    u32 size0 = desc[4], size1 = desc[5], size2 = desc[6], size3 = desc[7];

    pspSync();
    *(volatile u32 *)0xBDF00040 = addr0 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00044 = size0;
    *(volatile u32 *)0xBDF00048 = addr1 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0004C = size1;
    *(volatile u32 *)0xBDF00050 = addr2 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00054 = size2;
    *(volatile u32 *)0xBDF00058 = addr3 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0005C = size3;
    pspSync();
    pspSync();
    *(volatile u32 *)0xBDF00090 = len;
    pspSync();
    return 0;
}

/* 0x0d90 - selectors 4/5 mover: program descriptor bank 1 without triggering. */
static __attribute__((noinline)) s32 umdManDmaMoveSel45(const u32 *desc)
{
    u32 addr0 = desc[0], addr1 = desc[1], addr2 = desc[2], addr3 = desc[3];
    u32 size0 = desc[4], size1 = desc[5], size2 = desc[6], size3 = desc[7];

    pspSync();
    *(volatile u32 *)0xBDF00040 = addr0 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00044 = size0;
    *(volatile u32 *)0xBDF00048 = addr1 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0004C = size1;
    *(volatile u32 *)0xBDF00050 = addr2 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF00054 = size2;
    *(volatile u32 *)0xBDF00058 = addr3 & 0x1FFFFFFF;
    *(volatile u32 *)0xBDF0005C = size3;
    pspSync();
    return 0;
}

/* 0x1bbc - OR a decoded set of disc-information bits into g_discInfoWord under
 * an interrupt lock. */
static __attribute__((noinline)) void umdManOrDiscInfoWord(u32 bits)
{
    s32 intr = sceKernelCpuSuspendIntr();
    g_discInfoWord |= (s32)bits;
    sceKernelCpuResumeIntr(intr);
}

/* 0x17ec - decode an SPK entry's type code into the disc-information word. When
 * the entry's companion field is negative, map 'code' to a packed set of bits
 * and OR them into g_discInfoWord (unmapped codes contribute nothing); a
 * non-negative 'flag' leaves the word untouched. The mapping groups the code
 * ranges 0x00-0x0a, 0x10-0x1a, 0x20-0x2a, 0x30-0x3a and 0x40-0x4a (each plus a
 * trailing 0x..f) onto the 0x10|, 0x40|, identity, 0x100| and 0x200| bit
 * groups, with a few 0x1000xxxx/0x2000000f special codes on top. */
static __attribute__((noinline)) void
umdManSpkDecodeDiscCode(u32 code, s32 flag)
{
    u32 bits;

    if (flag >= 0)
        return;

    switch (code) {
    case 0x00: bits = 0x10; break;
    case 0x01: bits = 0x11; break;
    case 0x02: bits = 0x12; break;
    case 0x03: bits = 0x13; break;
    case 0x04: bits = 0x14; break;
    case 0x05: bits = 0x15; break;
    case 0x06: bits = 0x16; break;
    case 0x07: bits = 0x17; break;
    case 0x08: bits = 0x18; break;
    case 0x09: bits = 0x19; break;
    case 0x0a: bits = 0x1a; break;
    case 0x0f: bits = 0x1f; break;
    case 0x10: bits = 0x40; break;
    case 0x11: bits = 0x41; break;
    case 0x12: bits = 0x42; break;
    case 0x13: bits = 0x43; break;
    case 0x14: bits = 0x44; break;
    case 0x15: bits = 0x45; break;
    case 0x16: bits = 0x46; break;
    case 0x17: bits = 0x47; break;
    case 0x18: bits = 0x48; break;
    case 0x19: bits = 0x49; break;
    case 0x1a: bits = 0x4a; break;
    case 0x1f: bits = 0x4f; break;
    case 0x20: bits = 0x20; break;
    case 0x21: bits = 0x21; break;
    case 0x22: bits = 0x22; break;
    case 0x23: bits = 0x23; break;
    case 0x24: bits = 0x24; break;
    case 0x25: bits = 0x25; break;
    case 0x26: bits = 0x26; break;
    case 0x27: bits = 0x27; break;
    case 0x28: bits = 0x28; break;
    case 0x29: bits = 0x29; break;
    case 0x2a: bits = 0x2a; break;
    case 0x2f: bits = 0x2f; break;
    case 0x30: bits = 0x100; break;
    case 0x31: bits = 0x101; break;
    case 0x32: bits = 0x102; break;
    case 0x33: bits = 0x103; break;
    case 0x34: bits = 0x104; break;
    case 0x35: bits = 0x105; break;
    case 0x36: bits = 0x106; break;
    case 0x37: bits = 0x107; break;
    case 0x38: bits = 0x108; break;
    case 0x39: bits = 0x109; break;
    case 0x3a: bits = 0x10a; break;
    case 0x3f: bits = 0x10f; break;
    case 0x40: bits = 0x200; break;
    case 0x41: bits = 0x201; break;
    case 0x42: bits = 0x202; break;
    case 0x43: bits = 0x203; break;
    case 0x44: bits = 0x204; break;
    case 0x45: bits = 0x205; break;
    case 0x46: bits = 0x206; break;
    case 0x47: bits = 0x207; break;
    case 0x48: bits = 0x208; break;
    case 0x49: bits = 0x209; break;
    case 0x4a: bits = 0x20a; break;
    case 0x4f: bits = 0x20f; break;
    case 0x1000000f: bits = 0x100f; break;
    case 0x1000001f: bits = 0x200f; break;
    case 0x1000002f: bits = 0x400f; break;
    case 0x1000003f: bits = 0x1000f; break;
    case 0x1000004f: bits = 0x2000f; break;
    default: bits = 0; break;
    }

    umdManOrDiscInfoWord(bits);
}

/* 0x2134 - store the SPK firmware revision with its +0x30000 bias. */
static __attribute__((noinline)) void umdManSetSpkFwRev(s32 value)
{
    g_spkFwRev = value + 0x30000;
}

/* 0x1048 - build the selector-9 scatter/gather descriptor by pairing each SPK
 * table entry with a matching candidate DMA resource. For every entry (up to
 * 'count') the type code is folded into the disc-information word; entries with
 * a non-negative companion field claim the "positive" descriptor pair, negative
 * ones the "negative" pair, matching the first free candidate (identified by
 * equal code/flag and matching sign) in 'candCtx'. Each filled pair records the
 * candidate slot address, the entry's data pointer and the fixed 16-byte size.
 * Returns 0 once both pairs are filled, else 0xc0212006. */
static __attribute__((noinline)) s32
umdManSpkAllocMatch(u32 *table, s32 count, u32 *candCtx, s32 ncand, u32 *out)
{
    u32 *entry    = table + 4;          /* &table + 16 -> first stride-24 entry */
    u32 *candBase = candCtx + 2;        /* &candCtx + 8 */
    u32 *slotBase = candBase + (u32)ncand * 2 + 4; /* &candCtx + 8 + ncand*8 + 16 */
    u32 i;

    out[1] = 0;   /* +0x04 */
    out[2] = 0;   /* +0x08 */
    out[3] = 0;   /* +0x0c */
    out[5] = 0;   /* +0x14 */
    if (count == 0)
        goto validate;

    for (i = 0; i < (u32)count; i++, entry += 6) {
        u32  code    = entry[0];
        s32  flag    = (s32)entry[1];
        u32 *dataPtr = entry + 2;       /* &entry + 8 */
        u32 *cand    = candBase;
        u32 *slot    = slotBase;
        u32  j;

        umdManSpkDecodeDiscCode(code, flag);

        if (flag >= 0) {
            if (out[2] == 0 && out[5] == 0) {
                for (j = 0; j < (u32)ncand; j++, cand += 2, slot += 4) {
                    if ((s32)cand[1] < 0)
                        continue;
                    if (cand[0] == code && (s32)cand[1] == flag) {
                        out[2]  = (u32)slot;    /* +0x08 */
                        out[11] = 16;           /* +0x2c */
                        out[5]  = (u32)dataPtr; /* +0x14 */
                        out[8]  = 16;           /* +0x20 */
                        break;
                    }
                }
            }
        } else {
            if (out[1] == 0 && out[3] == 0) {
                for (j = 0; j < (u32)ncand; j++, cand += 2, slot += 4) {
                    if ((s32)cand[1] >= 0)
                        continue;
                    if (cand[0] == code && (s32)cand[1] == flag) {
                        out[1] = (u32)slot;     /* +0x04 */
                        out[9] = 16;            /* +0x24 */
                        out[3] = (u32)dataPtr;  /* +0x0c */
                        out[7] = 16;            /* +0x1c */
                        break;
                    }
                }
            }
        }

        if (out[0] != 0 && out[1] != 0 && out[2] != 0 &&
            out[3] != 0 && out[4] != 0 && out[5] != 0)
            break;
    }

validate:
    if (out[0] == 0 || out[1] == 0 || out[2] == 0 ||
        out[3] == 0 || out[4] == 0 || out[5] == 0)
        return (s32)0xc0212006;
    return 0;
}

/* 0x0e48 - selector 9 (media-allocation DMA path): size the transfer from the
 * candidate count, then build the scatter/gather descriptor for the SPK table.
 * 'ctxA' is the SPK/MKI context (v0x01C0), 'ctxB' the candidate context
 * (v0x824C) whose leading word is the candidate count, and 'desc' the DMA
 * descriptor to fill. The upper half of the SPK format-version word selects the
 * descriptor-layout variant; variant 1 also reconciles the disc free-space
 * counters against the table entry (one bookkeeping formula for a normal boot,
 * another when running as a game, sceKernelApplicationType()==256). */
static __attribute__((noinline)) s32
umdManDmaSel9Prepare(u32 *ctxA, u32 *ctxB, u32 *desc)
{
    u32  fmt   = ctxA[0];
    u32  cb    = ctxB[0];
    s32  count = (s32)ctxA[3];              /* +0x0c */
    s32  ncand = (s32)((cb * 5) / 6) - 1;
    u32  hi16  = (fmt >> 16) & 0xFFFF;
    u32 *table = ctxA + 6;                  /* &ctxA + 0x18 */

    if (desc == 0)
        return 0x80010016;

    desc[6]  = cb * 20 + 52;   /* +0x18 - transfer size of the first element */
    desc[10] = 16;             /* +0x28 */
    desc[0]  = (u32)ctxB;      /* +0x00 */

    if (hi16 == 1) {
        u32 *disc = (u32 *)sceUmdManGetUmdDiscInfo();
        s32  need = (s32)ctxA[8 + (u32)count * 6];
        u32 *slot;

        if (((fmt >> 4) & 1) != 0)
            slot = &ctxA[9 + (u32)count * 6];   /* 0x24 + count*24 */
        else
            slot = &ctxA[4 + (u32)count * 6];   /* 0x10 + count*24 */

        if (sceKernelApplicationType() == 256) {
            u32 old70 = disc[28];   /* +0x70 */
            u32 old74 = disc[29];   /* +0x74 */

            desc[4] = (u32)slot;    /* +0x10 */
            umdManSetSpkFwRev(need);
            disc[29] = old74 - (u32)need;
            disc[28] = (old70 < (u32)need) ? (old74 - (u32)need)
                                           : (old70 - (u32)need);
        } else {
            desc[4] = (u32)table;   /* +0x10 */
            umdManSetSpkFwRev(0);
            disc[29] = (u32)(need - 1);
            if (disc[28] >= (u32)need)
                disc[28] = (u32)(need - 1);
        }
    } else {
        desc[4] = (u32)table;       /* +0x10 */
        umdManSetSpkFwRev(0);
    }

    return umdManSpkAllocMatch(table, count, ctxB + 9, ncand, desc);
}

/* 0x0938 - DMA operation dispatcher: route selector 'sel' to its descriptor
 * programmer / mover. 'len' feeds the triggering selectors, 'desc' is the
 * descriptor block. Selector 10 (Read) programs bank 1 and triggers. */
static s32 umdManDmaDispatch(s32 sel, s32 len, const u32 *desc)
{
    s32 r = 0;

    if ((sceAtaGetIntrFlag() & 2) != 0 && sel == 10)
        return 0x80211006;

    if ((u32)sel < 13) {
        switch (sel) {
        case 1:
            return umdManDmaMoveSel1(desc);
        case 4:
        case 5:
            return umdManDmaMoveSel45(desc);
        case 8:
            return umdManDmaProgram8(len, desc);
        case 9:
            r = umdManDmaSel9Prepare(g_spkCtx, g_spkCandCtx, (u32 *)desc);
            if (r != 0)
                return r;
            return umdManDmaMoveSel9(desc);
        case 10:
            return umdManDmaProgram(len, desc);
        case 2:
        case 3:
        case 6:
        case 7:
        case 11:
        case 12:
            return 0;
        default:   /* selector 0 */
            break;
        }
    }

    /* selector 0, or out of range: run the (no-op) dispatch hooks */
    umdManDmaHook0();
    umdManDmaHook1(desc);
    umdManDmaHook2(len, desc);
    return 0;
}

/* 0x734c - build the eight-word DMA scatter-gather descriptor at 'desc'.
 * mode 8 points the descriptor at the MKI buffer (write-back/invalidated for
 * DMA); mode 10 (the sector read path) selects one of eight scatter layouts by
 * 'layout', arranging the caller's three buffer bases and 'len'. Layout 0 and
 * any layout >= 8 leave the descriptor untouched. */
static __attribute__((noinline)) void
umdManBuildReadDesc(s32 mode, u32 *desc, u32 base0, u32 len,
                    u32 base1, u32 base2, s32 layout)
{
    u32 mki;

    if (mode == 10) {
        switch ((u32)layout) {
        case 1:
            desc[0] = base0; desc[1] = base0 + 4; desc[2] = base0 + 8; desc[3] = base0 + 12;
            desc[4] = 2048;  desc[5] = 0;         desc[6] = 0;          desc[7] = 0;
            break;
        case 2:
            desc[0] = base1; desc[1] = base1 + 4; desc[2] = base1 + 8; desc[3] = base1 + 12;
            desc[4] = len;   desc[5] = 0;         desc[6] = 0;          desc[7] = 0;
            break;
        case 3:
            desc[0] = base0; desc[1] = base1;     desc[2] = base1 + 4;  desc[3] = base1 + 8;
            desc[4] = 2048;  desc[5] = len;       desc[6] = 0;          desc[7] = 0;
            break;
        case 4:
            desc[0] = base2; desc[1] = base2 + 4; desc[2] = base2 + 8; desc[3] = base2 + 12;
            desc[4] = 2048;  desc[5] = 0;         desc[6] = 0;          desc[7] = 0;
            break;
        case 5:
            desc[0] = base0; desc[1] = base2;     desc[2] = base2 + 4;  desc[3] = base2 + 8;
            desc[4] = 2048;  desc[5] = 2048;      desc[6] = 0;          desc[7] = 0;
            break;
        case 6:
            desc[0] = base1; desc[1] = base2;     desc[2] = base2;      desc[3] = base2 + 4;
            desc[4] = len;   desc[5] = 2048;      desc[6] = 0;          desc[7] = 0;
            break;
        case 7:
            desc[0] = base0; desc[1] = base1;     desc[2] = base2;      desc[3] = base2 + 4;
            desc[4] = 2048;  desc[5] = len;       desc[6] = 2048;       desc[7] = 0;
            break;
        default:   /* layout 0, or out of range: leave the descriptor as-is */
            break;
        }
    } else if (mode == 8) {
        mki = (u32)sceUmdManSPKGetMKI();
        sceKernelDcacheWritebackInvalidateRange((const void *)mki, len);
        desc[0] = mki; desc[1] = mki + 4; desc[2] = mki + 8; desc[3] = mki + 12;
        desc[4] = len; desc[5] = 0;       desc[6] = 0;       desc[7] = 0;
    }
}

/*
 * 0x58d0  0xE3716915 - issue an ATAPI READ (opcode 0x28) and move the sectors
 * off the disc through the UMD DMA engine. 'cdb' is the caller's command block
 * (its sector count lives at +0x08); 'buf0'/'buf1'/'buf2' and 'scatterLen'
 * describe the scatter-gather target, arranged by 'layout'. The read length per
 * sector depends on the drive signature (UMD sectors are 2064 bytes, CD sectors
 * 2048). On any engine failure the drive is reset or the door/media-change state
 * is probed, and a specific UMD error code is returned.
 */
s32 sceUmdExecRead10Cmd(void *drive, void *cdb, u32 buf0, u32 scatterLen,
                        u32 buf1, u32 buf2, s32 layout)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc cmdDesc;
    u32 dmaDesc[8];
    u32 waitOut;
    s32 secCnt;
    u32 sec2048;
    u32 len;
    s32 door;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL || cdb == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(40, drive);
    if (ret != 0)
        goto end;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (ata == NULL) {
        ret = 0x80010016;
        goto end;
    }

    ata->desc2 = &cmdDesc;
    *(u32 *)cmdDesc.taskFile = 40;
    cmdDesc.buf = (void *)buf0;
    ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 40, (s32)cdb);
    if (ret != 0) {
        if ((u32)ret == 0x8021100F) {
            door = *(volatile u8 *)0xBD700001;
            if ((door & 0xF0) == 0xF0 && sceUmdManGetReadyFlag() != 0)
                goto doorfail;
            goto end;
        }
        goto classify74;
    }

    /* data phase: build the DMA descriptor and size the transfer */
    secCnt = *(u16 *)((u8 *)cdb + 8);
    umdManBuildReadDesc(10, dmaDesc, buf0, scatterLen, buf1, buf2, layout);
    ata = (SceAtaCtx *)(*(void **)drive);
    sec2048 = (u32)secCnt << 11;
    if (*(s32 *)((u8 *)ata + 8) == 0xB0)
        len = sec2048 + ((u32)secCnt << 4);   /* UMD sector = 2064 bytes */
    else if (*(s32 *)((u8 *)ata + 8) == 0xC0)
        len = sec2048;                         /* CD sector = 2048 bytes */
    else {
        ret = 0x80211005;
        goto end;
    }

    ret = sceAtaCheckXferReady((s8)ata->device, 2, 8);
    if (ret != 0) {
        if ((u32)ret == 0x8021100F)
            goto doorxfer;
        goto classify74;
    }

    sceAtaAhbSetAHBMasterCtl();
    sceAtaAhbSetAHBusMaster(1);
    umdManDmaSetRun(1);

    ret = umdManDmaDispatch(10, (s32)len, dmaDesc);
    if (ret != 0) {
        if ((u32)ret == 0x8021100F)
            goto doorrecovery;
        goto classify74;
    }

    ret = umdManDmaIssue(10);
    if (ret != 0) {
        umdManDmaReset();
        if ((u32)ret == 0x8021100F)
            goto doorrecovery;
        goto classify74;
    }

    ret = umdManDmaWait(10, &waitOut, layout);
    if (ret != 0) {
        umdManDmaReset();
        if ((u32)ret == 0x8021100F)
            goto doorrecovery;
        if ((u32)ret == 0x80010074)
            goto doorfail;
        sceAtaDoSoftResetBit();
        goto end;
    }

    ret = sceAtaCheckPacketCmdComplete(ata, (s32)sec2048);
    if (ret == 0)
        goto end;
    umdManDmaReset();
    if ((u32)ret == 0x8021100F)
        goto doorxfer;
    if ((u32)ret == 0x80010074)
        ret = 0x802110D0;
    goto end;

doorxfer:
    door = *(volatile u8 *)0xBD700001;
    if ((door & 0xF0) == 0xF0)
        goto doorfail;
    goto end;

doorrecovery:
    door = *(volatile u8 *)0xBD700001;
    (void)*(volatile u8 *)0xBD700007;
    if ((door & 0xF0) == 0xF0)
        ret = 0x802110D0;
    goto end;

classify74:
    if ((u32)ret != 0x80010074)
        goto end;
doorfail:
    ret = 0x802110D0;

end:
    umdManAtaEnd(drive, ret);
    if (ret >= 0)
        sceDdrFlush(1);
    else
        sceKernelDelayThread(100);
    return ret;
}

/*
 * 0x5c34  0x6D17FD57 - issue an ATAPI READ MKI (opcode 0xF1) and move the
 * media key information off the disc through the UMD DMA engine. Only UMD media
 * (drive signature 0xB0) carries an MKI; 'cdb' is the command block, 'count' the
 * number of key blocks, and 'buf' the ATAPI data buffer. The DMA target itself
 * is the MKI staging buffer owned by the SPK layer (resolved inside the
 * descriptor builder), so a UMD sector is 2064 bytes here as well.
 */
s32 sceUmdExecReadMKICmd(void *drive, void *cdb, s32 count, void *buf)
{
    SceAtaCtx *ata;
    SceAtaCmdDesc cmdDesc;
    u32 dmaDesc[8];
    u32 waitOut;
    u32 descLen;
    u32 len;
    s32 door;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL || buf == NULL)
        return 0x80010016;
    if (cdb == NULL || count <= 0)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ret = umdManReservePacketClass(241, drive);
    descLen = (u32)count << 11;
    if (ret != 0)
        goto end;

    ata = (SceAtaCtx *)(*(void **)drive);
    if (ata == NULL) {
        ret = 0x80010016;
        goto end;
    }

    ata->desc2 = &cmdDesc;
    *(u32 *)cmdDesc.taskFile = 241;
    cmdDesc.buf = buf;
    ret = sceAtaExecPacketCmd(ata, 1, 8192, 0, 0, 241, (s32)cdb);
    if (ret != 0)
        goto classify;

    /* data phase: stage the MKI buffer and size the UMD transfer */
    umdManBuildReadDesc(8, dmaDesc, 0, descLen, (u32)buf, 0, 2);
    ata = (SceAtaCtx *)(*(void **)drive);
    if (*(s32 *)((u8 *)ata + 8) != 0xB0) {
        ret = 0x80010016;
        goto end;
    }

    len = descLen + ((u32)count << 4);   /* UMD sector = 2064 bytes */
    ret = sceAtaCheckXferReady((s8)ata->device, 2, 8);
    if (ret != 0)
        goto classify;

    sceAtaAhbSetAHBMasterCtl();
    sceAtaAhbSetAHBusMaster(1);
    umdManDmaSetRun(1);

    ret = umdManDmaDispatch(8, (s32)len, dmaDesc);
    if (ret != 0) {
        if ((u32)ret == 0x8021100F)
            goto doorrecovery;
        goto classify74;
    }

    ret = umdManDmaIssue(8);
    if (ret != 0) {
        umdManDmaReset();
        if ((u32)ret == 0x8021100F)
            goto doorrecovery;
        goto classify74;
    }

    ret = umdManDmaWait(8, &waitOut, 2);
    if (ret != 0) {
        umdManDmaReset();
        (void)*(volatile u8 *)0xBD700007;
        if ((u32)ret == 0x8021100F)
            goto doorcheck;
        if ((u32)ret == 0x80010074)
            goto doorfail;
        sceAtaDoSoftResetBit();
        goto end;
    }

    ret = sceAtaCheckPacketCmdComplete(ata, 4096);
    if (ret == 0)
        goto end;
    umdManDmaReset();
    if ((u32)ret == 0x8021100F)
        goto doorcheck;
    if ((u32)ret == 0x80010074)
        ret = 0x802110D0;
    goto end;

doorrecovery:
    door = *(volatile u8 *)0xBD700001;
    (void)*(volatile u8 *)0xBD700007;
    if ((door & 0xF0) == 0xF0)
        ret = 0x802110D0;
    goto end;

classify:
    if ((u32)ret == 0x8021100F)
        goto doorcheck;
classify74:
    if ((u32)ret == 0x80010074)
        goto doorfail;
    goto end;

doorcheck:
    door = *(volatile u8 *)0xBD700001;
    if ((door & 0xF0) != 0xF0)
        goto end;
doorfail:
    ret = 0x802110D0;

end:
    umdManAtaEnd(drive, ret);
    return ret;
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

/*
 * 0x7f2c  0x7BD87F0C - query the drive power state with an ATAPI GET EVENT
 * STATUS NOTIFICATION (allocation length 8) and cache the decoded power-mode
 * bitmask in the drive context at +4. The command is retried under a 10-second
 * alarm; a fired timer soft-resets the drive and re-arms rather than aborting,
 * a busy status (0x8021100F) issues a REQUEST SENSE, and the status byte
 * (response byte 5) is mapped differently for UMD and DVD media.
 */
s32 sceUmdManGetPowerStat(s32 arg)
{
    void *drive;
    u8 cdb[16];
    u8 buf[8];
    SceUID alarmId;
    s32 ret;
    s32 status;
    s32 mapped;

    if (arg != 0)
        return 0x80010013;
    drive = sceUmdManGetUmdDrive(0);
    if (drive == NULL)
        return 0x80010016;

    cdb[0] = 8;
    cdb[1] = 0;
    cdb[2] = 4;
    cdb[3] = 1;
    alarmId = sceUmdManSetAlarm(10000000);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(10000000);
        }
        ret = sceUmdExecGetEventStatusCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F) {
            sceKernelDelayThread(5000);
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        }
        sceKernelDelayThread(50000);
    }
    sceUmdManCancelAlarm(alarmId);

    status = buf[5];
    if (sceAtaIsDvdDrive() != 0) {
        switch (status) {
        case 1:  mapped = 1;   break;
        case 2:  mapped = 8;   break;
        case 3:  mapped = 64;  break;
        case 4:  mapped = 256; break;
        default: return 0x80010016;
        }
    } else {
        switch (status) {
        case 1:  mapped = 1;   break;
        case 2:  mapped = 8;   break;
        case 3:  mapped = 64;  break;
        case 4:  mapped = 256; break;
        case 5:  mapped = 2;   break;
        case 6:  mapped = 8;   break;
        case 7:  mapped = 16;  break;
        case 8:  mapped = 32;  break;
        case 9:  mapped = 64;  break;
        case 10: mapped = 64;  break;
        default: return 0x80010016;
        }
    }
    *(s32 *)((u8 *)drive + 4) = mapped;
    return 0;
}

/* 0x7a88 - sample the drive door/tray-motion sense line (GPIO bit 24). */
static s32 umdManReadDoorGpioBit(void)
{
    return (sceGpioPortRead() >> 24) & 1;
}

/* 0x9988 - reprogram the UMD door GPIO (port 24, mode 2) with interrupts
 * masked; this runs once the drive has reached the active/door-ready state. */
static s32 umdManSetDoorGpioMode(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(24, 2);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/*
 * 0x831c - drive the UMD into its active/ready power state: issue a START STOP
 * UNIT (retried under a 5-second watchdog), then poll GET EVENT STATUS under a
 * 10-second alarm until the drive reports a door-ready sub-state (response
 * byte 5 == 4 or 5). Finally wait for the door GPIO to settle, reprogram it and
 * delay. A fired watchdog soft-resets the drive and re-arms; a busy status
 * issues a REQUEST SENSE. Used by the non-DVD power-mode 256 transition.
 */
static s32 umdManStartUnitWaitDoor(void *drive, void *startCdb)
{
    u8 cdb[16];
    u8 buf[16];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL || startCdb == NULL)
        return 0x80010016;

    alarmId = sceUmdManSetAlarm(5000000);
    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(5000000);
        }
        ret = sceUmdExecStartStopUnitCmd(drive, startCdb);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100FU) {
            sceKernelDelayThread(5000);
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        }
        sceKernelDelayThread(50000);
    }
    sceUmdManCancelAlarm(alarmId);
    sceKernelDelayThread(50000);

    cdb[0] = 8;
    cdb[1] = 0;
    cdb[2] = 4;
    cdb[3] = 1;
    alarmId = sceUmdManSetAlarm(10000000);
    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            if (buf[5] == 4 || buf[5] == 5) {
                (void)*(volatile u8 *)0xBD700007;
                goto done;
            }
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(10000000);
        }
        ret = sceUmdExecGetEventStatusCmd(drive, cdb, buf);
        if (ret != 0) {
            if ((u32)ret == 0x8021100FU) {
                sceKernelDelayThread(5000);
                sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
            }
            sceKernelDelayThread(50000);
            continue;
        }
        if ((buf[4] & 0xf) == 1 && (buf[5] == 4 || buf[5] == 5)) {
            (void)*(volatile u8 *)0xBD700007;
            while (umdManReadDoorGpioBit() != 0)
                ;
            goto done;
        }
        sceKernelDelayThread(50000);
    }
done:
    sceUmdManCancelAlarm(alarmId);
    umdManSetDoorGpioMode();
    sceKernelDelayThread(10000);
    return 0;
}

/*
 * 0x8570 - drive the UMD to the power sub-state identified by targetState:
 * issue a START STOP UNIT (retried under a 5-second watchdog), then poll GET
 * EVENT STATUS under a 10-second alarm until the drive reports that sub-state
 * (response byte 5 == targetState). Both loops abort with 0x80210003 if the
 * media disappears. Used by the non-DVD power-mode 8/16/32 transitions.
 */
static s32 umdManStartUnitWaitState(void *drive, void *startCdb, s32 targetState)
{
    u8 cdb[16];
    u8 buf[16];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL || startCdb == NULL)
        return 0x80010016;

    alarmId = sceUmdManSetAlarm(5000000);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            sceUmdManCancelAlarm(alarmId);
            return 0x80210003;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(5000000);
        }
        ret = sceUmdExecStartStopUnitCmd(drive, startCdb);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100FU) {
            sceKernelDelayThread(5000);
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        }
        sceKernelDelayThread(50000);
    }
    sceUmdManCancelAlarm(alarmId);

    cdb[0] = 8;
    cdb[1] = 0;
    cdb[2] = 4;
    cdb[3] = 1;
    alarmId = sceUmdManSetAlarm(10000000);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            ret = 0x80210003;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(10000000);
        }
        ret = sceUmdExecGetEventStatusCmd(drive, cdb, buf);
        if (ret != 0) {
            if ((u32)ret == 0x8021100FU) {
                sceKernelDelayThread(5000);
                sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
            }
            sceKernelDelayThread(50000);
            continue;
        }
        if ((buf[4] & 0xf) == 1 && buf[5] == targetState)
            break;
        sceKernelDelayThread(50000);
    }
    sceUmdManCancelAlarm(alarmId);
    return ret;
}

/*
 * 0x80f8  0xA684063D - change the UMD drive power mode. The current mode is
 * confirmed with a GET EVENT STATUS (sceUmdManGetPowerStat) and cached at
 * drive+4; if it already matches, nothing is done. Otherwise a START STOP UNIT
 * command block {1, <condition>, 0} is built and the transition is driven: a
 * DVD drive issues the command inline under a watchdog retry loop, while a UMD
 * drive delegates to the GET-EVENT-STATUS state-machine helpers. The accepted
 * modes and their START STOP UNIT power conditions differ by drive type.
 */
s32 sceUmdManChangePowerMode(void *drive, s32 mode)
{
    u8 cdb[16];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    ret = sceUmdManGetPowerStat(0);
    if (ret != 0)
        return ret;
    if (*(s32 *)((u8 *)drive + 4) == mode)
        return 0;

    cdb[0] = 1;
    cdb[2] = 0;

    if (sceAtaIsDvdDrive() != 0) {
        switch (mode) {
        case 8:   cdb[1] = 32; break;
        case 64:  cdb[1] = 48; break;
        case 256: return 0;             /* the DVD drive handles this itself */
        default:  return 0x80010016;
        }
        alarmId = sceUmdManSetAlarm(5000000);
        for (;;) {
            if (sceUmdManGetCommandTimerFlag() == 1) {
                (void)*(volatile u8 *)0xBD70000E;
                sceAtaDoSoftResetBit();
                alarmId = sceUmdManSetAlarm(5000000);
            }
            ret = sceUmdExecStartStopUnitCmd(drive, cdb);
            if (ret == 0)
                break;
            if ((u32)ret == 0x8021100FU) {
                sceKernelDelayThread(5000);
                sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
            }
            sceKernelDelayThread(50000);
        }
        *(s32 *)((u8 *)drive + 4) = mode;
        sceUmdManCancelAlarm(alarmId);
    } else {
        switch (mode) {
        case 8:   cdb[1] = 32;  ret = umdManStartUnitWaitState(drive, cdb, 2); break;
        case 16:  cdb[1] = 96;  ret = umdManStartUnitWaitState(drive, cdb, 7); break;
        case 32:  cdb[1] = 112; ret = umdManStartUnitWaitState(drive, cdb, 8); break;
        case 256: cdb[1] = 80;  ret = umdManStartUnitWaitDoor(drive, cdb);     break;
        default:  return 0x80010016;
        }
    }

    if (ret == 0)
        *(s32 *)((u8 *)drive + 4) = mode;
    return ret;
}

/*
 * 0x8afc - fill the vendor setup mode page held in 'buf' ahead of the MODE
 * SELECT phase of sceUmdMan_driver_BE985DA1. The common word0 is stored as a
 * big-endian 32-bit value at byte 12 (with the page length byte 11 set to 2);
 * the remaining parameters depend on the drive signature: a UMD drive (0xB0)
 * takes two big-endian words at bytes 20 and 24, a CD drive (0xC0) a single
 * word at byte 16. Any other signature is rejected with 0x80010016.
 */
static int umdManFillSetupModePage(u32 sig, u32 word0, u32 umdWord1,
                                   u32 umdWord2, u32 cdWord, u8 *buf)
    __attribute__((noinline));
static int umdManFillSetupModePage(u32 sig, u32 word0, u32 umdWord1,
                                   u32 umdWord2, u32 cdWord, u8 *buf)
{
    buf[11] = 2;
    buf[12] = (u8)(word0 >> 24);
    buf[13] = (u8)(word0 >> 16);
    buf[14] = (u8)(word0 >> 8);
    buf[15] = (u8)word0;

    if (sig == 0xB0) {
        buf[20] = (u8)(umdWord1 >> 24);
        buf[21] = (u8)(umdWord1 >> 16);
        buf[22] = (u8)(umdWord1 >> 8);
        buf[23] = (u8)umdWord1;
        buf[24] = (u8)(umdWord2 >> 24);
        buf[25] = (u8)(umdWord2 >> 16);
        buf[26] = (u8)(umdWord2 >> 8);
        buf[27] = (u8)umdWord2;
        return 0;
    }
    if (sig == 0xC0) {
        buf[16] = (u8)(cdWord >> 24);
        buf[17] = (u8)(cdWord >> 16);
        buf[18] = (u8)(cdWord >> 8);
        buf[19] = (u8)cdWord;
        return 0;
    }
    return 0x80010016;
}

/*
 * 0x87c0  0xBE985DA1 - vendor setup MODE SENSE / MODE SELECT round trip. The
 * drive's vendor setup page (page byte 26, transfer length 28 on a UMD drive
 * or 20 otherwise) is first read with a MODE SENSE (opcode 0x5A), then the
 * parameter words are written into it (umdManFillSetupModePage) and the page is
 * written back with a MODE SELECT (opcode 0x55) whose command byte 0 carries
 * 'modeFlag' bit 0 under 0x10. Each phase retries under a five-second command
 * alarm: a fired command timer soft-resets the ATA bus and re-arms a one-second
 * alarm, a busy status (0x8021100F) issues a REQUEST SENSE into the drive
 * context scratch (drive + 40), and 0x80211020 fails out as 0x80210001. The
 * MODE SELECT phase waits a millisecond between attempts; the MODE SENSE phase
 * spins without delay.
 */
s32 sceUmdMan_driver_BE985DA1(void *drive, u32 word0, u32 umdWord1,
                              u32 umdWord2, u32 cdWord, s32 modeFlag)
{
    u8 cdb[16];
    u8 buf[32];
    SceUID alarmId;
    s32 ret;

    if (drive == NULL)
        return 0x80010016;

    /* phase 1: MODE SENSE the vendor setup page into buf */
    cdb[0] = 8;
    cdb[1] = 26;
    *(u16 *)(cdb + 4) =
        (UMDMAN_ATA_SIGNATURE((SceAtaCtx *)(*(void **)drive)) == 0xB0) ? 28 : 20;

    alarmId = sceUmdManSetAlarm(5000000);
    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(1000000);
        }
        ret = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (ret == 0)
            break;
        if ((u32)ret == 0x8021100F) {
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        } else if ((u32)ret == 0x80211020) {
            sceUmdManCancelAlarm(alarmId);
            return 0x80210001;
        }
    }
    sceUmdManCancelAlarm(alarmId);

    ret = umdManFillSetupModePage(
        UMDMAN_ATA_SIGNATURE((SceAtaCtx *)(*(void **)drive)),
        word0, umdWord1, umdWord2, cdWord, buf);
    if (ret != 0)
        return ret;

    /* phase 2: MODE SELECT the modified page back */
    cdb[0] = (u8)((modeFlag & 1) | 0x10);
    *(u16 *)(cdb + 4) =
        (UMDMAN_ATA_SIGNATURE((SceAtaCtx *)(*(void **)drive)) == 0xB0) ? 28 : 20;

    alarmId = sceUmdManSetAlarm(5000000);
    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(1000000);
        }
        ret = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (ret == 0) {
            sceUmdManCancelAlarm(alarmId);
            return 0;
        }
        if ((u32)ret == 0x8021100F) {
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        } else if ((u32)ret == 0x80211020) {
            sceUmdManCancelAlarm(alarmId);
            return 0x80210001;
        }
        sceKernelDelayThread(1000);
    }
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

/* 0xb454 - DVD media-present query: just the cached flag. */
static s32 umdManDvdMediaPresent(void)
{
    return g_dvdDiscPresent;
}

/* 0xc860 - UMD media-present query: sample the presence GPIO (bit 26) with
 * interrupts masked around the read. */
static s32 umdManUmdMediaPresent(void)
{
    s32 intr;
    s32 gpio;

    intr = sceKernelCpuSuspendIntr();
    gpio = sceGpioPortRead();
    sceKernelCpuResumeIntr(intr);
    return (gpio >> 26) & 1;
}

/* 0xa240  0x1f9afff4 - report whether media is present. If the ATA interrupt
 * state flag shows a pending change/error (bits 0, 2 or 3), report "not
 * present"; otherwise consult the drive-type-specific presence source. */
s32 sceUmdManMediaPresent(void)
{
    if ((sceAtaGetIntrStateFlag() & 0xd) != 0)
        return 0;
    if (sceAtaIsDvdDrive() != 0)
        return umdManDvdMediaPresent();
    return umdManUmdMediaPresent();
}

/* 0xb754 - fill the caller's disc-info block (format info only) from the
 * packed disc-info word when media is present, otherwise clear it. */
static s32 umdManReadDiscInfo(void *info)
{
    if (info == NULL)
        return 0x80010016;
    if (sceUmdManMediaPresent() == 0) {
        *(s32 *)((u8 *)info + 4) = 0;
        return 0;
    }
    *(s32 *)((u8 *)info + 4) = g_discInfoWord & 0x000FFFF0;
    return 0;
}

/* 0xb7c0 - VSH variant of umdManReadDiscInfo: also exposes the disc type
 * nibble, and reports -1 for it when no media is present. */
static s32 umdManReadDiscInfo4Vsh(void *info)
{
    if (info == NULL)
        return 0x80010016;
    if (sceUmdManMediaPresent() == 0) {
        *(s32 *)((u8 *)info + 8) = -1;
        *(s32 *)((u8 *)info + 4) = 0;
        return 0;
    }
    *(s32 *)((u8 *)info + 8) = g_discInfoWord & 0xf;
    *(s32 *)((u8 *)info + 4) = g_discInfoWord & 0x000FFFF0;
    return 0;
}

/* 0xa2d8  0x78287331 - query disc info (non-DVD only; a DVD drive yields 0). */
s32 sceUmdManGetDiscInfo(void *info)
{
    if (info == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;
    return umdManReadDiscInfo(info);
}

/* 0xa334  0xb8dc7b48 - VSH variant of sceUmdManGetDiscInfo. */
s32 sceUmdManGetDiscInfo4VSH(void *info)
{
    if (info == NULL)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;
    return umdManReadDiscInfo4Vsh(info);
}

/* 0xa718  0x921E7B7D - return the cached media-ready flag */
s32 sceUmdManGetReadyFlag(void)
{
    return g_cachedPresence;
}

// 0xa724  0xd1478023
/* Return the base address of the UMD disc-information context (v0xA3D8). */
void *sceUmdManGetUmdDiscInfo(void)
{
    return g_umdDiscInfoCtx;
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

/* 0x4b14 - return the drive-status change event-flag id. */
static SceUID umdManGetDriveStatEvf(void) __attribute__((noinline));
static SceUID umdManGetDriveStatEvf(void)
{
    return g_driveStatEvf;
}

/*
 * 0xab3c  0x3A6DE7D6 - register the detect callback (saving the caller's gp,
 * like the impose registry). A NULL callback is rejected with 0x80010016. On a
 * DVD drive the drive-status event flag is pulsed (bit 16) once registered so a
 * waiter re-evaluates immediately.
 */
s32 sceUmdMan_driver_3A6DE7D6(void *cb, void *cbArg)
{
    s32 intr;
    s32 gp;

    if (cb == NULL)
        return 0x80010016;

    intr = sceKernelCpuSuspendIntr();
    __asm__ __volatile__ ("move %0, $gp" : "=r" (gp));
    g_detectCbGp  = gp;
    g_detectCbArg = cbArg;
    g_detectCb    = cb;
    sceKernelCpuResumeIntr(intr);

    if (sceAtaIsDvdDrive() != 0)
        sceKernelSetEventFlag(umdManGetDriveStatEvf(), 16);
    return 0;
}

/* 0xb460  0x57FDAC38 - clear the detect callback registration. */
void sceUmdMan_driver_57FDAC38(void)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_detectCbGp  = 0;
    g_detectCbArg = NULL;
    g_detectCb    = NULL;
    sceKernelCpuResumeIntr(intr);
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

/* 0xc8a4  0x17f40d76 - wait for the ATA bus to go idle, then soft-reset. */
s32 sceUmdMan_driver_17F40D76(void)
{
    sceAtaWaitBusBusyIE();
    return sceAtaDoSoftResetBit();
}

/* 0xc8c8  0x1fe34641 - issue an ATA soft reset to the drive */
s32 sceUmdManSoftReset(void)
{
    return sceAtaDoSoftResetBit();
}

/* 0xc8e4  0x3A05AC3C - query whether the drive is a UMD drive (via ATA) */
s32 sceUmdManIsUmdDrive(void)
{
    return sceAtaIsUmdDrive();
}

/* 0xdbc4 - append a task node to the tail of a list header (inferred). */
static void umdManTaskListAppend(UmdTaskList *list, UmdTaskNode *node)   /* inferred */
{
    if (node == NULL)
        return;
    if (list->tail != NULL)
        list->tail->next = node;
    else
        list->head = node;
    list->tail = node;
    list->count++;
    node->next = NULL;
}

/* 0xdca8 - take a node from the free pool and push a power-state transition to
 * the FRONT of the dispatch queue (urgent), recording its type bit and waking
 * the worker when the queue was previously empty. (inferred) */
static s32 umdManQueueTaskFront(s32 type, s32 param)   /* inferred */
{
    UmdTaskNode *node;
    s32 queued;

    node = g_taskPool.head;
    if (node == NULL)
        return 0x80000022;
    queued = g_queuedTasks;
    if (node->next == NULL)
        g_taskPool.tail = NULL;
    g_taskPool.head = node->next;
    g_taskPool.count--;
    node->next = g_taskQueue.head;
    node->param = param;
    node->type = type;
    g_taskQueue.head = node;
    if (g_taskQueue.tail == NULL)
        g_taskQueue.tail = node;
    g_taskQueue.count++;
    if (queued == 0)
        sceKernelSetEventFlag(g_taskEvf, 1);
    g_queuedTasks = queued | type;
    return 0;
}

/* 0xdbf8 - take a node from the free pool and append a power-state transition
 * to the BACK of the dispatch queue (ordered), recording its type bit and
 * waking the worker when the queue was previously empty. (inferred) */
static s32 umdManQueueTaskBack(s32 type, s32 param)   /* inferred */
{
    UmdTaskNode *node;
    s32 queued;

    node = g_taskPool.head;
    if (node == NULL)
        return 0x80000022;
    if (node->next == NULL)
        g_taskPool.tail = NULL;
    g_taskPool.count--;
    g_taskPool.head = node->next;
    node->param = param;
    node->type = type;
    umdManTaskListAppend(&g_taskQueue, node);
    queued = g_queuedTasks;
    if (queued == 0) {
        sceKernelSetEventFlag(g_taskEvf, 1);
        queued = g_queuedTasks;
    }
    g_queuedTasks = queued | type;
    return 0;
}

/* 0xdd74 - cancel every queued transition whose type matches 'mask', returning
 * each node to the free pool, clearing the matching bits from g_queuedTasks,
 * and clearing the worker event flag once the queue drains. (inferred) */
static s32 umdManCancelTasks(s32 mask)   /* inferred */
{
    UmdTaskNode *node;
    UmdTaskNode *prev;
    UmdTaskNode *next;

    if ((g_queuedTasks & mask) == 0)
        return 0;
    node = g_taskQueue.head;
    prev = NULL;
    while (node != NULL) {
        if ((node->type & mask) != 0) {
            next = node->next;
            if (prev == NULL)
                g_taskQueue.head = next;
            else
                prev->next = next;
            if (next == NULL)
                g_taskQueue.tail = prev;
            g_taskQueue.count--;
            umdManTaskListAppend(&g_taskPool, node);
            node = next;
        } else {
            prev = node;
            node = node->next;
        }
    }
    g_queuedTasks &= ~mask;
    if (g_taskQueue.head == NULL)
        sceKernelClearEventFlag(g_taskEvf, 0xFFFFFFFE);
    return 0;
}

/* 0x96f4 - set the ATA interrupt-state flag (thin wrapper, inferred). */
static __attribute__((noinline)) void umdManSetAtaIntrState(s32 flags)   /* inferred */
{
    sceAtaSetIntrStateFlag(flags);
}

/* 0x9710 - clear bits in the ATA interrupt-state flag (thin wrapper, inferred). */
static __attribute__((noinline)) void umdManClearAtaIntrState(s32 flags)   /* inferred */
{
    sceAtaClearIntrStateFlag(flags);
}

/* 0xd108 - drive power-state transition dispatcher. 'cmd' selects a target
 * power-state bit; the dispatcher reconciles it against the already-queued
 * transitions (g_queuedTasks) and the device's current state, cancelling
 * conflicting queued ops, enqueuing the new transition front/back, toggling
 * the ATA interrupt-state flag, and kicking the dispatch worker thread.
 * Returns 0, the mutex-cancel status (cmd 8), or 0x80000100 for a bad cmd.
 * (control flow verified against retail; behaviour/names inferred) */
static s32 umdManDispatchPower(s32 cmd, s32 param)   /* inferred */
{
    s32 intr;
    s32 ret;
    s32 queued;
    s32 state;
    UmdTaskNode *cur;

    ret = 0;
    intr = sceKernelCpuSuspendIntr();

    switch (cmd) {
    case 1:
        queued = g_queuedTasks;
        if (((queued >> 2) & 1) != 0) {
            state = (g_umdDev != NULL) ? g_umdDev[0] : -1;
            if (state != 1)
                umdManClearAtaIntrState(1);
        } else if (((queued >> 1) & 1) != 0) {
            umdManCancelTasks(2);
            cur = g_taskQueue.current;
            if (((cur != NULL) ? cur->type : -1) != 2)
                umdManClearAtaIntrState(2);
            cur = g_taskQueue.current;
            if (((cur != NULL) ? cur->type : -1) != 1)
                umdManClearAtaIntrState(1);
        } else {
            if ((queued & 1) == 0)
                umdManQueueTaskFront(1, param);
            if (umdManGetLeptonPowerPending() != 0 &&
                g_umdDev != NULL && g_umdDev[0] == 2)
                sceKernelStartThread(g_dispatchThreadId, 0, NULL);
        }
        break;
    case 2:
        queued = g_queuedTasks;
        if (((queued >> 2) & 1) != 0) {
            state = (g_umdDev != NULL) ? g_umdDev[0] : -1;
            if (state != 2)
                umdManClearAtaIntrState(2);
        } else {
            umdManCancelTasks(2);
            umdManQueueTaskBack(2, param);
            if (umdManGetLeptonPowerPending() != 0 &&
                g_umdDev != NULL && g_umdDev[0] == 1)
                sceKernelStartThread(g_dispatchThreadId, 0, NULL);
        }
        break;
    case 4:
        queued = g_queuedTasks;
        if (((queued >> 2) & 1) == 0)
            umdManQueueTaskFront(4, param);
        umdManCancelTasks(1043);
        cur = g_taskQueue.current;
        if (((cur != NULL) ? cur->type : -1) != 2)
            umdManClearAtaIntrState(2);
        cur = g_taskQueue.current;
        if (((cur != NULL) ? cur->type : -1) != 1)
            umdManClearAtaIntrState(1);
        cur = g_taskQueue.current;
        state = (cur != NULL) ? cur->type : -1;
        if (state == 1024) {
            cur = g_taskQueue.current;
            state = (cur != NULL) ? cur->type : -1;
            if (state != 16)
                umdManClearAtaIntrState(16);
        } else {
            umdManClearAtaIntrState(16);
        }
        if (umdManGetLeptonPowerPending() == 0)
            break;
        cur = g_taskQueue.current;
        if (cur == NULL)
            break;
        if ((u32)(cur->type - 1) < 2)
            sceKernelStartThread(g_dispatchThreadId, 0, NULL);
        break;
    case 8:
        ret = sceKernelCancelMutex(g_umdManMutex, 0, NULL);
        if (((g_queuedTasks >> 3) & 1) == 0)
            umdManQueueTaskFront(8, param);
        if (umdManGetLeptonPowerPending() == 0)
            break;
        if (g_umdDev == NULL)
            break;
        if ((u32)(g_umdDev[0] - 1) < 2)
            sceKernelStartThread(g_dispatchThreadId, 0, NULL);
        break;
    case 16:
        queued = g_queuedTasks;
        if (((queued >> 10) & 1) != 0 || ((queued >> 4) & 1) != 0)
            umdManQueueTaskBack(16, param);
        else
            umdManQueueTaskFront(16, param);
        break;
    case 256:
        queued = g_queuedTasks;
        if (((queued >> 9) & 1) != 0) {
            umdManCancelTasks(512);
        } else {
            umdManCancelTasks(256);
            umdManQueueTaskBack(256, param);
        }
        break;
    case 512:
        queued = g_queuedTasks;
        if (((queued >> 8) & 1) != 0) {
            if (sceKernelApplicationType() != 256)
                umdManCancelTasks(256);
        } else {
            umdManCancelTasks(512);
            umdManQueueTaskBack(512, param);
        }
        break;
    case 1024:
        if (((g_queuedTasks >> 10) & 1) == 0)
            umdManQueueTaskFront(1024, param);
        break;
    default:
        ret = 0x80000100;
        break;
    }

    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0xe288  0x291AE376 - resume the drive power subsystem when it is idle and the
 * drive has just been inserted/swapped: if no power transition is in progress
 * (g_powerState == 0) and the drive reports present (bit1) and swapped (bit3),
 * hand the subsystem an urgent power-up; then mark the subsystem advanced and
 * re-enable UMD replacement. (behaviour inferred) */
s32 sceUmdMan_driver_291AE376(void)
{
    s32 intr;
    s32 status;

    intr = sceKernelCpuSuspendIntr();
    if (g_powerState == 0) {
        status = sceUmdGetDriveStatus();
        if ((status & 2) != 0 && (status & 8) != 0) {
            umdManSetAtaIntrState(2);
            umdManDispatchPower(2, -1);
        }
        g_powerState = 2;
        sceKernelSetAllowReplaceUmd(1);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* ===================================================================== *
 *  Reboot-before leaves (private; opaque SPK helper names are inferred)
 * ===================================================================== */

/*
 * v0x90c8 - disable the drive's door/media sub-interrupt (sub-interrupt 26 of
 * interrupt 4) under an interrupt lock.
 */
static s32 umdManDisableDriveSubIntr(void)   /* inferred */
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret  = sceKernelDisableSubIntr(4, 26);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* v0xe15c - terminate the UMD callback worker thread. */
static void umdManTerminateCbThread(void)   /* inferred */
{
    sceKernelTerminateThread(g_cbThreadId);
}

/* v0xa29c - report whether media is present, using the drive-type-specific
 * presence check. */
static s32 umdManQueryMediaPresent(void)   /* inferred */
{
    if (sceAtaIsDvdDrive() != 0)
        return umdManDvdMediaPresent();
    return umdManUmdMediaPresent();
}

/*
 * v0xa254 - GetUMDInfo-callback media-present probe. Registered by module_start
 * as the second argument of sceUmdRegisterGetUMDInfoCallBack. Returns 0 unless
 * called with a NULL argument, in which case it reports drive presence the same
 * way umdManQueryMediaPresent does.
 */
static s32 umdManQueryMediaPresentCb(void *arg)   /* inferred */
{
    if (arg != NULL)
        return 0;
    if (sceAtaIsDvdDrive() != 0)
        return umdManDvdMediaPresent();
    return umdManUmdMediaPresent();
}

/* v0x4b98 - set the pending-Lepton-power-transition flag, clamping a negative
 * request to 0. */
static void umdManSetLeptonPowerPending(s32 value)   /* inferred */
{
    g_leptonPowerPending = value < 0 ? 0 : value;
}

/*
 * v0x01cc - size (rounded up to a 512-byte multiple) of the id-storage key
 * buffer: a 192-byte header plus 20 bytes per key, the key count coming from
 * id-storage leaf 0x102 at offset 0x8C.
 */
static s32 umdManSpkKeyBufSize(void)   /* inferred */
{
    s32 count = 0;
    s32 ret;
    s32 size;

    ret = sceIdStorageLookup(0x102, 0x8C, &count, 4);
    if (ret < 0)
        return ret;
    size = count * 20 + 192;
    if ((size & 0x1FF) != 0)
        return ((size >> 9) + 1) << 9;
    return (size >> 9) << 9;
}

/*
 * v0x0234 - read the id-storage key leaves (0x102, 0x103, ...) into the SPK
 * key buffer (retail v0x81C0), then flush the data cache over what was read.
 */
static s32 umdManSpkReadIdStorage(s32 size)   /* inferred */
{
    u8 *buf = (u8 *)g_spkCtx + 0x8000;   /* retail v0x81C0 */
    s32 count;
    s32 i;

    count = (size & 0x1FF) != 0 ? (size >> 9) + 1 : size >> 9;
    for (i = 0; i < count; i++) {
        s32 ret = sceIdStorageLookup((u16)(258 + i), 0, buf + i * 512, 512);
        if (ret < 0)
            return ret;
    }
    sceKernelDcacheWritebackRange(buf, (u32)(count << 9));
    sceKernelDelayThread(5000);
    return 0;
}

/* v0x2628 - load the id-storage keys into the SPK key buffer. */
static s32 umdManSpkLoadIdStorage(void)   /* inferred */
{
    s32 size;

    size = umdManSpkKeyBufSize();
    if (size < 0)
        return size;
    return umdManSpkReadIdStorage(size);
}

/*
 * v0x4a54 - issue a bare interrupt-enabled ATAPI PACKET command (transfer
 * class 1, no data phase). Used by the SPK re-auth poll loop to kick the drive
 * and read back its command status.
 */
static s32 umdManAtaExecPacketClass1IE(void *drive)   /* inferred */
{
    SceAtaCtx *ata;
    SceAtaCmdDesc desc;
    s32 ret;

    if (drive == NULL || *(void **)drive == NULL)
        return 0x80010016;

    ret = umdManAtaBegin(drive);
    if (ret != 0)
        return ret;

    ata = (SceAtaCtx *)(*(void **)drive);
    ata->packetClass = 1;
    ata->desc2 = &desc;
    ret = sceAtaExecPacketCmdIE(ata, 1, 8192, 0, 0, 0, 0);

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * v0x6ff8 - interrupt-enabled REQUEST SENSE (the IE twin of
 * sceUmdExecReqSenseCmd): sense data lands in the caller's buffer, len drives
 * both the command block and the data-port transfer.
 */
static s32 umdManExecReqSenseIE(void *drive, void *buf, s32 len)   /* inferred */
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
            ret = sceAtaExecPacketCmdIE(ata, 1, 8192, 0, 0, 3, (s32)&cmd);
            if (ret == 0)
                ret = sceAtaAccessDataPortIE(ata, (s32)ata->packetClass, 2, len);
            if (ret == 0)
                ret = sceAtaCheckPacketCmdCompleteIE(ata, len);
        } else {
            ret = 0x80010016;
        }
    }

    umdManAtaEnd(drive, ret);
    return ret;
}

/*
 * v0x7b10 - run an ATAPI INQUIRY and cache the 20-byte firmware-version field
 * (inquiry bytes 36..55) in g_driveFwVer for the power-up fix-up path.
 */
static s32 umdManCacheFwVer(void *drive)   /* inferred */
{
    u8  inq[56];
    s32 ret;

    if (drive == NULL)
        return 0x80010016;
    ret = sceUmdManGetInquiry(drive, sizeof(inq), inq);
    if (ret != 0)
        return ret;
    memcpy(g_driveFwVer, &inq[36], 20);
    return 0;
}

/*
 * v0xbf2c - re-authenticate the UMD drive after a Lepton power transition.
 * Brings the drive up (or re-fetches it if power is already pending), stamps
 * the drive id into the ATA context, loads the id-storage keys, then issues
 * the PACKET command inside an alarm-bounded poll loop that requests sense and
 * inspects the drive status until the command completes, times out or is
 * cancelled. On success it reloads the keys once more and refreshes the cached
 * firmware version.
 */
static s32 umdManSpkExec(s32 device)   /* inferred */
{
    void *drive;
    SceUID alarmId;
    s32 r;
    s32 ret = 0;

    if (umdManGetLeptonPowerPending() != 0) {
        drive = sceUmdManGetUmdDrive(device);
        if (drive == NULL || *(void **)drive == NULL)
            return 0x80010016;
    } else {
        drive = sceUmdManStart(device);
        if (drive == NULL || *(void **)drive == NULL)
            return 0x8021100B;
        sceAtaScanDevice();
        sceAtaSelectDevice((s8)device);
        sceAtaSetCreatAtapiCmd((void *)umdManFormatPacket);   /* retail v0x4C54 */
        *(u8 *)(*(void **)drive) = (u8)device;
        if (umdManSpkLoadIdStorage() != 0)
            return 0xC0212007;
    }

    /* v0xbff4: reset the bus and start the alarm-bounded poll loop. */
    sceAtaWaitBusBusyIE();
    (void)*(volatile u8 *)0xBD70000E;
    sceAtaDoSoftResetBit();
    alarmId = sceUmdManSetAlarm(10000000);
    *(u32 *)((u8 *)drive + 0x28) = 0;

    for (;;) {
        *(u32 *)((u8 *)drive + 0x2C) = 0;
        *(u32 *)((u8 *)drive + 0x30) = 0;
        *(u32 *)((u8 *)drive + 0x34) = 0;
        *(u16 *)((u8 *)drive + 0x38) = 0;

        if (sceUmdManGetCommandTimerFlag() == 1) {
            /* v0xc170: timed out. */
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            return 0x80010074;
        }

        r = umdManAtaExecPacketClass1IE(drive);
        ret = r;
        if ((u32)r == 0x80210003 || (u32)r == 0x802110A0 ||
            (u32)r == 0x802110A1) {
            /* v0xc0fc/c100: command dispatched - record the geometry. */
            *(u32 *)((u8 *)drive + 0x10) = 32;
            *(u32 *)((u8 *)drive + 0x0C) = 16;
            ret = 0;
            break;
        }
        if ((u32)r == 0x80010016)
            break;   /* v0xc090: cancelled - keep the error. */

        /* v0xc098: not finished - back off, request sense, inspect status. */
        sceKernelDelayThread(50000);
        umdManExecReqSenseIE(drive, (u8 *)drive + 0x28, 18);
        {
            u8  hw  = *(volatile u8 *)0xBD70000E;
            s32 drq = (hw >> 7) ^ 1;
            if ((*(u8 *)((u8 *)drive + 0x2A) & 0xf) == 2 &&
                *(u16 *)((u8 *)drive + 0x34) == 0x23A && drq != 0) {
                *(u32 *)((u8 *)drive + 0x10) = 32;
                *(u32 *)((u8 *)drive + 0x0C) = 16;
                ret = 0;
                break;
            }
        }
        sceKernelDelayThread(50000);
        *(u32 *)((u8 *)drive + 0x28) = 0;
    }

    /* v0xc110: tear the command down; reload keys unless power is pending. */
    sceUmdManCancelAlarm(alarmId);
    sceAtaWaitBusBusyIE();
    (void)*(volatile u8 *)0xBD70000E;
    sceAtaDoSoftResetBit();
    if (umdManGetLeptonPowerPending() == 0) {
        ret = umdManSpkLoadIdStorage();
        if (ret != 0)
            return 0xC0212007;
        umdManCacheFwVer(drive);
        umdManSetLeptonPowerPending(1);
    }
    sceSysregAtaBusClockDisable();
    return ret;
}

/*
 * v0xa5f0 - run SPK re-authentication for the UMD drive only (arg must be 0;
 * a DVD drive needs none).
 */
static s32 umdManSpkStart(s32 arg)   /* inferred */
{
    if (arg != 0)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;
    return umdManSpkExec(0);
}

/* ======================================================================== */
/* module_start command/worker subsystem (0x4300 closure)                   */
/* The functions below make up the UMD worker-thread command subsystem,      */
/* reachable only from module_start. They are reversed leaves-first.         */
/* ======================================================================== */

/* 0x4b08 - store the BootFrom media kind. */
static __attribute__((noinline)) void umdManSetBootFrom(s32 bootFrom)
{
    g_bootFrom = bootFrom;
}

/* 0xc854 - set the drive firmware fix-up flag. */
static __attribute__((noinline)) void umdManSetDriveFixupFlag(s32 value)
{
    g_driveFixupNeeded = value;
}

/* 0x2744 - read the packed disc-information word. */
static __attribute__((noinline)) s32 umdManGetDiscInfoWord(void)
{
    return g_discInfoWord;
}

/* 0x9080 - enable the DMA-completion drive sub-interrupt (interrupt 4, sub 26)
 * under an interrupt lock; returns the sub-interrupt id. */
static __attribute__((noinline)) s32 umdManEnableDriveSubIntr26(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceKernelEnableSubIntr(4, 26);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x25dc - OR bits into the DMA interrupt-source register 0xBDF00024. */
static __attribute__((noinline)) void umdManDmaOrIntr24(u32 bits)
{
    pspSync();
    *(volatile u32 *)0xBDF00024 |= bits;
    pspSync();
}

/* 0x2750 - OR bits into the DMA interrupt-source register 0xBDF0002C. */
static __attribute__((noinline)) void umdManDmaOrIntr2C(u32 bits)
{
    pspSync();
    *(volatile u32 *)0xBDF0002C |= bits;
    pspSync();
}

/* Forward declarations of larger closure members defined further down. */
static s32 umdManWorker(s32 intrNum, u32 *ctx, s32 handlerArg); /* 0x9ac0 */
static s32 umdManRegisterAtaSubIntrs(void); /* 0x8d00 */

/* 0x26f0 - return the pointer registered as the common argument of the drive
 * sub-interrupt handlers (the DMA selector slot). */
static void *umdManGetDmaSelPtr(void)
{
    return &g_dmaSel;
}

/* 0x4b2c - store a driver error code into g_errorStatus under an interrupt
 * lock, remapping the two "no disc present" codes (0x802110A0/0x802110A1) to
 * the generic 0x80210003. */
static void umdManSetErrorStatus(s32 code)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    if ((u32)(code + 0x7FDEEF60) < 2)
        g_errorStatus = 0x80210003;
    else
        g_errorStatus = code;
    sceKernelCpuResumeIntr(intr);
}

/* 0x9110 - configure the drive sub-interrupt GPIO (port 26): port mode 1 and
 * interrupt mode 4, under an interrupt lock (inferred). */
static s32 umdManEnablePort26GpioIntr(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sceGpioSetPortMode(26, 1);
    if (ret >= 0)
        ret = sceGpioSetIntrMode(26, 4);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0x8cb8 - bring up the door-detect GPIOs: enable the door (port 24) interrupt,
 * configure the port-26 sub-interrupt GPIO, then drive the door GPIO low;
 * returns the first non-zero error (inferred). */
static s32 umdManInitDoorGpio(void)
{
    s32 ret;

    ret = umdManEnableDoorGpioIntr();
    if (ret != 0)
        return ret;
    ret = umdManEnablePort26GpioIntr();
    if (ret != 0)
        return ret;
    return umdManDriveDoorGpioLow();
}

/* 0xa6a4 - cache the drive status under an interrupt lock (inferred). */
static void umdManSetCachedDriveStatus(s32 status)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    g_cachedDriveStatus = status;
    sceKernelCpuResumeIntr(intr);
}

/* 0xa6d8 - read the cached drive status (inferred). */
static s32 umdManGetCachedDriveStatus(void)
{
    return g_cachedDriveStatus;
}

/*
 * 0x2d2c/0x2d54/0x2d7c/0x2da4/0x2dcc/0x2df4 - the six DMA drive sub-interrupt
 * handlers (interrupt 6, sub-interrupts 1..6). Each simply sets the matching
 * completion bit in the DMA handshake event flag and returns 0.
 */
static s32 umdManDmaSubIntrHandler1(void)
{
    sceKernelSetEventFlag(g_dmaEvf, 0x10);
    return 0;
}

static s32 umdManDmaSubIntrHandler2(void)
{
    sceKernelSetEventFlag(g_dmaEvf, 0x20);
    return 0;
}

static s32 umdManDmaSubIntrHandler3(void)
{
    sceKernelSetEventFlag(g_dmaEvf, 0x40);
    return 0;
}

static s32 umdManDmaSubIntrHandler4(void)
{
    sceKernelSetEventFlag(g_dmaEvf, 0x80);
    return 0;
}

static s32 umdManDmaSubIntrHandler5(void)
{
    sceKernelSetEventFlag(g_dmaEvf, 0x100);
    return 0;
}

static s32 umdManDmaSubIntrHandler6(void)
{
    sceKernelSetEventFlag(g_dmaEvf, 0x200);
    return 0;
}

/*
 * 0x1e48 - the seventh DMA drive sub-interrupt handler (interrupt 6, sub 7).
 * It reads back the completion status, and when the engine reports state 6 or
 * 7 it re-issues DMA operation 12 (and re-reads the status if that starts a
 * transfer). In every case it sets the 0x400 completion bit and returns 0.
 * The registered argument points at the DMA selector slot (see
 * umdManGetDmaSelPtr).
 */
static s32 umdManDmaSubIntrHandler7(s32 subIntr, u32 *arg)
{
    u32 statusOut;
    u32 state;

    (void)subIntr;
    umdManDmaCheckStatus(&statusOut);
    state = *arg;
    if (state == 6 || state == 7) {
        if (umdManDmaIssue(12) != 0) {
            u32 statusOut2;
            umdManDmaCheckStatus(&statusOut2);
        }
    }
    sceKernelSetEventFlag(g_dmaEvf, 0x400);
    return 0;
}

/* 0x1bf8 - register and enable the seven DMA drive sub-interrupt handlers
 * (interrupt 6, sub-interrupts 1..7), each sharing the DMA selector slot as
 * its argument. Bails out with the error if any registration fails. */
static s32 umdManRegisterDriveSubIntrs(void)
{
    void *arg = &g_dmaSel;
    s32 ret;

    ret = sceKernelRegisterSubIntrHandler(6, 1, umdManDmaSubIntrHandler1, arg);
    if (ret < 0)
        return ret;
    ret = sceKernelRegisterSubIntrHandler(6, 2, umdManDmaSubIntrHandler2, arg);
    if (ret < 0)
        return ret;
    ret = sceKernelRegisterSubIntrHandler(6, 3, umdManDmaSubIntrHandler3, arg);
    if (ret < 0)
        return ret;
    ret = sceKernelRegisterSubIntrHandler(6, 4, umdManDmaSubIntrHandler4, arg);
    if (ret < 0)
        return ret;
    ret = sceKernelRegisterSubIntrHandler(6, 5, umdManDmaSubIntrHandler5, arg);
    if (ret < 0)
        return ret;
    ret = sceKernelRegisterSubIntrHandler(6, 6, umdManDmaSubIntrHandler6, arg);
    if (ret < 0)
        return ret;
    ret = sceKernelRegisterSubIntrHandler(6, 7, umdManDmaSubIntrHandler7, arg);
    if (ret < 0)
        return ret;

    sceKernelEnableSubIntr(6, 1);
    sceKernelEnableSubIntr(6, 2);
    sceKernelEnableSubIntr(6, 3);
    sceKernelEnableSubIntr(6, 4);
    sceKernelEnableSubIntr(6, 5);
    sceKernelEnableSubIntr(6, 6);
    sceKernelEnableSubIntr(6, 7);
    return 0;
}

/* 0x9a24 - the drive interrupt handler (interrupt 6, type 2): run the worker
 * dispatcher with the kernel-supplied handler arguments and return -1 so the
 * interrupt stays hooked. */
static s32 umdManDriveIntrHandler(s32 arg0, u32 *arg1, s32 arg2)
{
    umdManWorker(arg0, arg1, arg2);
    return -1;
}

/* 0x8ba4 - bring up the UMD drive interrupt (interrupt 6): register the
 * system-event handler and the drive interrupt handler, register and enable
 * the DMA sub-interrupts, start the worker when a UMD drive is present, then
 * enable the interrupt. Any failure rolls back the pieces set up so far. */
static s32 umdManSetupDriveIntr(void)
{
    void *dmaSel;
    s32 ret;

    dmaSel = umdManGetDmaSelPtr();
    umdManClearInsEjectCallbacks();
    umdManSetNotifyState(0);

    ret = sceKernelRegisterSysEventHandler(&g_umdSysEvent);
    if (ret != 0)
        return ret;

    ret = sceKernelRegisterIntrHandler(6, 2, umdManDriveIntrHandler, dmaSel,
                                       &g_driveIntrOpt);
    if (ret < 0) {
        sceKernelUnregisterSysEventHandler(&g_umdSysEvent);
        return ret;
    }

    ret = umdManRegisterDriveSubIntrs();
    if (ret != 0) {
        sceKernelUnregisterSysEventHandler(&g_umdSysEvent);
        sceKernelReleaseIntrHandler(6);
        return ret;
    }

    if (sceAtaIsUmdDrive() != 0) {
        ret = umdManRegisterAtaSubIntrs();
        if (ret != 0) {
            sceKernelUnregisterSysEventHandler(&g_umdSysEvent);
            umdManReleaseDriveSubIntrs();
            sceKernelReleaseIntrHandler(6);
            return ret;
        }
    }

    ret = sceKernelEnableIntr(6);
    if (ret >= 0)
        return 0;

    sceKernelUnregisterSysEventHandler(&g_umdSysEvent);
    umdManReleaseDriveSubIntrs();
    sceKernelReleaseIntrHandler(6);
    return ret;
}

/* 0x9a8c - ATA DMA sub-interrupt handler (interrupt 4, sub 24): read the GPIO
 * port under an interrupt lock to acknowledge the source, then return 0
 * (inferred). */
static s32 umdManDmaGpioIntrHandler(void)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    sceGpioPortRead();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0x8d84 - door/media sub-interrupt handler (interrupt 4, sub 26). When the
 * ATA interrupt-state "abort" bit (0x4) is set, clear the fix-up flag and mask
 * the sub-interrupt. Otherwise, if media is present, mark the state busy and
 * dispatch a power-up; if media is gone, tear down the cached drive state,
 * report a media-removed error and dispatch a power-down. (inferred) */
static s32 umdManMediaChangeHandler(void)
{
    if (sceAtaGetIntrStateFlag() & 0x4) {
        umdManSetDriveFixupFlag(0);
        umdManDisableDriveSubIntr();
        return 0;
    }

    if (umdManQueryMediaPresent()) {
        sceAtaSetIntrStateFlag(2);
        umdManDispatchPower(2, -1);
        return 0;
    }

    if (umdManGetActivated() == 1)
        sceUmdManLPNNegateWakeup();

    sceAtaSetIntrStateFlag(1);
    umdManSetCachedPresence(0);
    umdManSetDriveFixupFlag(0);
    sceUmdClearDriveStatus(0x36);
    umdManNotifyDriveStatus(1);
    sceUmdSetErrorStatus(0x80210003);
    umdManDispatchPower(1, -1);
    return 0;
}

/* 0x8d00 - register the ATA DMA sub-interrupt handlers (interrupt 4,
 * sub-interrupts 24 and 26) and leave the door/media sub-interrupt (26)
 * masked. Rolls back the first registration if the second fails. */
static s32 umdManRegisterAtaSubIntrs(void)
{
    s32 ret;

    ret = sceKernelRegisterSubIntrHandler(4, 24, umdManDmaGpioIntrHandler, NULL);
    if (ret < 0)
        return ret;

    ret = sceKernelRegisterSubIntrHandler(4, 26, umdManMediaChangeHandler, NULL);
    if (ret < 0) {
        sceKernelReleaseSubIntrHandler(4, 24);
        return ret;
    }

    umdManDisableDriveSubIntr();
    return ret;
}

/*
 * 0x9ac0 - interrupt-6 dispatch worker. Snapshot the DMA engine state and, for
 * each pending source bit (in hardware priority order), acknowledge it in the
 * DMA interrupt registers and invoke the matching registered sub-interrupt
 * handler via sceKernelCallSubIntrHandler. A sub-handler that returns non-zero
 * stops the dispatch and is reported. 'ctx' is the registered handler argument;
 * its first word is forwarded to each sub-handler.
 */
static s32 umdManWorker(s32 intrNum, u32 *ctx, s32 handlerArg)
{
    u32 state;
    s32 ret;

    umdManDmaSnapshotState(&state);

    if (state & 0x2) {
        umdManDmaOrIntr2C(0x2);
        ret = sceKernelCallSubIntrHandler(intrNum, 2, *ctx, handlerArg);
        umdManDmaOrIntr24(0x2);
        if (ret != 0)
            return ret;
    }
    if (state & 0x10) {
        umdManDmaOrIntr2C(0x10);
        ret = sceKernelCallSubIntrHandler(intrNum, 3, *ctx, handlerArg);
        umdManDmaOrIntr24(0x10);
        if (ret != 0)
            return ret;
    }
    if (state & 0x20) {
        umdManDmaOrIntr2C(0x20);
        ret = sceKernelCallSubIntrHandler(intrNum, 4, *ctx, handlerArg);
        umdManDmaOrIntr24(0x20);
        if (ret != 0)
            return ret;
    }
    if (state & 0x40) {
        umdManDmaOrIntr2C(0x40);
        ret = sceKernelCallSubIntrHandler(intrNum, 5, *ctx, handlerArg);
        umdManDmaOrIntr24(0x40);
        if (ret != 0)
            return ret;
    }
    if (state & 0x80) {
        umdManDmaOrIntr2C(0x80);
        ret = sceKernelCallSubIntrHandler(intrNum, 6, *ctx, handlerArg);
        umdManDmaOrIntr24(0x80);
        if (ret != 0)
            return ret;
    }
    if (state & 0x20000) {
        umdManDmaOrIntr2C(0x20000);
        umdManDmaOrIntr24(0x20000);
        ret = sceKernelCallSubIntrHandler(intrNum, 7, *ctx, handlerArg);
        umdManDmaOrIntr24(0x20000);
        if (ret != 0)
            return ret;
    }
    if (state & 0x40000) {
        umdManDmaOrIntr2C(0x40000);
        umdManDmaOrIntr24(0x40000);
        ret = sceKernelCallSubIntrHandler(intrNum, 7, *ctx, handlerArg);
        umdManDmaOrIntr24(0x40000);
        if (ret != 0)
            return ret;
    }
    if (state & 0x80000) {
        umdManDmaOrIntr2C(0x80000);
        ret = sceKernelCallSubIntrHandler(intrNum, 7, *ctx, handlerArg);
        umdManDmaOrIntr24(0x80000);
        if (ret != 0)
            return ret;
    }
    if (state & 0x1) {
        umdManDmaOrIntr2C(0x1);
        ret = sceKernelCallSubIntrHandler(intrNum, 1, *ctx, handlerArg);
        umdManDmaOrIntr24(0x1);
        if (ret != 0)
            return ret;
        return 0;
    }
    if (state & 0x10000) {
        umdManDmaOrIntr2C(0x10000);
        ret = sceKernelCallSubIntrHandler(intrNum, 7, *ctx, handlerArg);
        umdManDmaOrIntr24(0x10000);
        if (ret != 0)
            return ret;
    }
    return 0;
}

/* 0xe1dc - UMD-replacement "end" callback (also registered as the LoadExec
 * pre-reboot hook). When a power transition is pending (g_powerState == 1) and
 * the drive reports present (bit1) with an abort error latched, hand the power
 * subsystem an urgent power-up; then mark it advanced and re-enable UMD
 * replacement. (behaviour inferred) */
static s32 umdManOnReplaceEnd(void)
{
    s32 intr;
    s32 status;

    intr = sceKernelCpuSuspendIntr();
    if (g_powerState == 1) {
        status = sceUmdGetDriveStatus();
        if ((status & 2) != 0 && sceUmdGetErrorStatus() == (s32)0x80210007) {
            umdManSetAtaIntrState(2);
            umdManDispatchPower(2, -1);
        }
        g_powerState = 2;
        sceKernelSetAllowReplaceUmd(1);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0xe39c - UMD-replacement "start" callback. When the subsystem is advanced
 * (g_powerState == 2): if the drive still reports a disc (bit5) block further
 * replacement (g_powerState = 1, disallow replace); otherwise reject the
 * request with 0x80210001. (behaviour inferred) */
static s32 umdManOnReplaceStart(void)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = 0;
    if (g_powerState == 2) {
        if ((sceUmdGetDriveStatus() & 0x20) == 0) {
            ret = 0x80210001;
        } else {
            g_powerState = 1;
            sceKernelSetAllowReplaceUmd(0);
        }
    }
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* 0xe368 - UMD-replacement callback dispatcher: command 2 ends a replacement,
 * any other command starts one. */
static s32 umdManReplaceCallback(s32 cmd)
{
    if (cmd == 2)
        return umdManOnReplaceEnd();
    return umdManOnReplaceStart();
}

/* 0xe314 - register the UMD-replacement callback and the LoadExec pre-reboot
 * hook. */
static s32 umdManRegisterReplaceCallbacks(void)
{
    sceUmdRegisterReplaceCallBack(umdManReplaceCallback);
    LoadExecForKernel_A5ECA6E3(umdManOnReplaceEnd);
    return 0;
}

/* 0xe344 - register the media-insert power-resume callback
 * (sceUmdMan_driver_291AE376). */
static s32 umdManRegisterInsertCallback(void)
{
    sceUmd_76D356F9(sceUmdMan_driver_291AE376);
    return 0;
}

/*
 * ATAPI packet (CDB) formatters. Each takes a request object whose 16-byte
 * packet buffer is pointed to by the word at +0x0C, and fills in the fixed
 * fields for one SCSI/ATAPI opcode. They reject a NULL request, NULL packet
 * buffer or (where a parameter block is used) NULL parameter with 0x80010016.
 * The 16-bit length fields are stored big-endian in the packet.
 */

/* 0x503c - MODE SELECT (10), opcode 0x55. */
static s32 umdManFormatModeSelect10(void *req, const u8 *param)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0x55;
    cdb[1] = param[0];
    cdb[7] = param[5];              /* parameter-list length, big-endian */
    cdb[8] = param[4];
    return 0;
}

/* 0x5090 - MECHANISM STATUS, opcode 0xBD. */
static s32 umdManFormatMechanismStatus(void *req, s32 allocLen)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL)
        return 0x80010016;
    cdb[9] = (u8)allocLen;
    cdb[0] = 0xBD;
    cdb[8] = (u8)(allocLen >> 8);
    return 0;
}

/* 0x50c4 - READ FORMAT CAPACITIES, opcode 0x23. */
static s32 umdManFormatReadFormatCapacities(void *req, s32 allocLen)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL)
        return 0x80010016;
    cdb[8] = (u8)allocLen;
    cdb[0] = 0x23;
    cdb[7] = (u8)(allocLen >> 8);
    return 0;
}

/* 0x50f8 - REQUEST SENSE, opcode 0x03. */
static s32 umdManFormatRequestSense(void *req, s32 allocLen)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL)
        return 0x80010016;
    cdb[4] = (u8)allocLen;
    cdb[0] = 0x03;
    return 0;
}

/* 0x5124 - INQUIRY, opcode 0x12. */
static s32 umdManFormatInquiry(void *req, const u8 *param)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0x12;
    cdb[1] = param[0];
    cdb[2] = param[1];
    cdb[4] = param[2];
    return 0;
}

/* 0x5174 - GET EVENT STATUS NOTIFICATION, opcode 0x4A. */
static s32 umdManFormatGetEventStatus(void *req, const u8 *param)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0x4A;
    cdb[1] = param[3] & 1;
    cdb[4] = param[2];
    cdb[7] = param[1];             /* allocation length, big-endian */
    cdb[8] = param[0];
    return 0;
}

/* 0x51d4 - MODE SENSE (10), opcode 0x5A. */
static s32 umdManFormatModeSense10(void *req, const u8 *param)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0x5A;
    cdb[1] = param[0];
    cdb[2] = param[1];
    cdb[7] = param[5];             /* allocation length, big-endian */
    cdb[8] = param[4];
    return 0;
}

/* 0x5394 - READ DISC INFORMATION, opcode 0x51. */
static s32 umdManFormatReadDiscInfo(void *req, s32 allocLen)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL)
        return 0x80010016;
    cdb[8] = (u8)allocLen;
    cdb[0] = 0x51;
    cdb[7] = (u8)(allocLen >> 8);
    return 0;
}

/* 0x53c8 - store a bare opcode byte into the request's packet buffer. */
static s32 umdManFormatOpcodeByte(s32 opcode, void *req)
{
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)req + 0x0C);
    if (cdb == NULL)
        return 0x80010016;
    cdb[0] = (u8)opcode;
    return 0;
}

/* 0x17d4 - accessor for SPK DMA command buffer A. */
static u32 *umdManGetCmdDataBufA(void)
{
    return g_cmdDataBufA;
}

/* 0x17e0 - accessor for SPK DMA command buffer B. */
static u32 *umdManGetCmdDataBufB(void)
{
    return g_cmdDataBufB;
}

/*
 * Vendor-specific UMD packet (0xF0..0xFD) CDB formatters. Each takes the
 * per-request sub-object (whose packet buffer is at +0x0C) and a parameter
 * block, and lays out one opcode's CDB. NULL request/packet/param -> 0x80010016.
 */

/* 0x7850 - vendor opcode 0xF0. */
static s32 umdManFmtPacketF0(void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0xF0;
    cdb[1] = param[6];
    cdb[2] = param[5];
    cdb[3] = param[4];
    cdb[4] = param[3];
    cdb[5] = param[2];
    cdb[6] = param[1];
    cdb[7] = param[0];
    return 0;
}

/* 0x795c - vendor opcode 0xF1. */
static s32 umdManFmtPacketF1(void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0xF1;
    cdb[1] = param[4];
    cdb[2] = param[5];
    cdb[4] = param[1];
    cdb[5] = param[0];
    cdb[6] = param[3];
    cdb[7] = param[2];
    cdb[8] = param[6];
    return 0;
}

/* 0x7728 - vendor opcode 0xF2. */
static s32 umdManFmtPacketF2(void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0xF2;
    cdb[1] = param[6] & 3;
    cdb[2] = param[5];
    cdb[3] = param[4];
    cdb[4] = param[1];
    cdb[5] = param[0];
    cdb[6] = param[3];
    cdb[7] = param[2];
    return 0;
}

/* 0x77e8 - vendor opcode 0xF3. */
static s32 umdManFmtPacketF3(void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0xF3;
    cdb[1] = param[6];
    cdb[2] = param[1];
    cdb[3] = param[0];
    cdb[4] = param[3];
    cdb[5] = param[2];
    return 0;
}

/* 0x77a8 - vendor opcode 0xF4. */
static s32 umdManFmtPacketF4(void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0xF4;
    cdb[1] = param[0];
    return 0;
}

/* 0x79d4 - vendor opcode 0xF9. */
static s32 umdManFmtPacketF9(void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = 0xF9;
    cdb[1] = param[0];
    cdb[2] = param[3];
    cdb[3] = param[2];
    return 0;
}

/* 0x7648 - vendor opcodes 0xF5/0xFA/0xFB (12-byte CDB; opcode passed in). */
static s32 umdManFmtPacket12(s32 opcode, void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = (u8)opcode;
    cdb[1] = param[0];
    cdb[2] = param[3];
    cdb[3] = param[2];
    cdb[4] = param[7];
    cdb[5] = param[6];
    cdb[6] = param[5];
    cdb[7] = param[4];
    cdb[8] = param[11];
    cdb[9] = param[10];
    cdb[10] = param[9];
    cdb[11] = param[8];
    return 0;
}

/* 0x78c8 - vendor opcodes 0xF6/0xF7/0xF8 (opcode passed in; two layouts). */
static s32 umdManFmtPacketF6(s32 opcode, void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = (u8)opcode;
    if (opcode == 0xF6) {
        cdb[1] = param[6];
        cdb[2] = param[3];
        cdb[3] = param[2];
        cdb[4] = param[1];
        cdb[5] = param[0];
        return 0;
    }
    if (opcode == 0xF7 || opcode == 0xF8) {
        cdb[1] = param[1];
        cdb[2] = param[0];
        return 0;
    }
    return 0x8021101d;
}

/* 0x76e0 - vendor opcodes 0xFC/0xFD (opcode passed in). */
static s32 umdManFmtPacketFC(s32 opcode, void *sub, const u8 *param)
{
    u8 *cdb;

    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;
    cdb[0] = (u8)opcode;
    cdb[7] = param[3];             /* 16-bit length, big-endian */
    cdb[8] = param[2];
    return 0;
}

/* 0x752c - format a vendor UMD packet (opcodes 0xF0..0xFD) into the request's
 * sub-object (req+0x1C) packet buffer, from the parameter block. */
static s32 umdManFormatVendorPacket(s32 opcode, void *req, const u8 *param)
{
    void *sub;

    if (req == NULL)
        return 0x80010016;
    sub = *(void **)((u8 *)req + 0x1C);
    if (sub == NULL)
        return 0x80010016;
    if ((u32)(opcode - 0xF0) >= 14)
        return 0x8021101d;
    switch (opcode) {
    case 0xF0: return umdManFmtPacketF0(sub, param);
    case 0xF1: return umdManFmtPacketF1(sub, param);
    case 0xF2: return umdManFmtPacketF2(sub, param);
    case 0xF3: return umdManFmtPacketF3(sub, param);
    case 0xF4: return umdManFmtPacketF4(sub, param);
    case 0xF5:
    case 0xFA:
    case 0xFB: return umdManFmtPacket12(opcode, sub, param);
    case 0xF6:
    case 0xF7:
    case 0xF8: return umdManFmtPacketF6(opcode, sub, param);
    case 0xF9: return umdManFmtPacketF9(sub, param);
    case 0xFC:
    case 0xFD: return umdManFmtPacketFC(opcode, sub, param);
    }
    return 0x8021101d;
}

/*
 * 0x2eb8 - prime a DMA data-request descriptor 'req' for selector 'sel'.
 * Selector 4 uses command data buffer A (8-byte transfer); selector 5 uses
 * buffer B (16-byte transfer). The descriptor holds the four scatter pointers
 * into the chosen buffer, the transfer length at +0x10, and zeroed status
 * words. Any other selector is rejected with 0x8021101d.
 */
static s32 umdManSetupDataRequest(s32 sel, void *req)
{
    u32 *r = (u32 *)req;
    u8 *buf;
    s32 len;

    if (sel == 4) {
        buf = (u8 *)umdManGetCmdDataBufA();
        len = 8;
    } else if (sel == 5) {
        buf = (u8 *)umdManGetCmdDataBufB();
        len = 16;
    } else {
        return 0x8021101d;
    }
    r[4] = (u32)len;              /* +0x10 transfer length */
    r[7] = 0;                     /* +0x1C */
    r[0] = (u32)buf;              /* four scatter pointers into buf */
    r[1] = (u32)(buf + 4);
    r[2] = (u32)(buf + 8);
    r[3] = (u32)(buf + 12);
    r[5] = 0;                     /* +0x14 */
    r[6] = 0;                     /* +0x18 */
    return 0;
}

/*
 * 0x12e8/0x136c/0x141c/0x16c4 - issue one fixed DMA command, identified by its
 * dispatcher selector, and wait for completion. Each gates the ATA bus clock,
 * refuses to run while the drive is mid-transfer (interrupt-state bit 2), arms
 * the DMA control register, then dispatches / issues / waits. The selector-4
 * and -5 variants first stage a data-request descriptor; selector 5 also
 * writes back buffer B before the transfer; selector 9 pulls its descriptor
 * from the SPK contexts inside the dispatcher.
 */

/* 0x12e8 - selector 3. */
static s32 umdManIssueDmaSel3(void)
{
    u32 out[8];
    s32 r;

    sceSysregAtaBusClockEnable();
    sceUmdManGetUmdDrive(0);
    if ((sceUmdManGetIntrStateFlag() & 4) != 0)
        return 0x80211017;
    umdManDmaOrCtrl(0xF0003);
    umdManDmaReset();
    r = umdManDmaIssue(3);
    if (r != 0)
        return r;
    return umdManDmaWait(3, out, 0);
}

/* 0x136c - selector 4. */
static s32 umdManIssueDmaSel4(void)
{
    u32 req[8];
    u32 out[8];
    s32 r;

    sceSysregAtaBusClockEnable();
    sceUmdManGetUmdDrive(0);
    if ((sceUmdManGetIntrStateFlag() & 4) != 0)
        return 0x80211017;
    umdManDmaOrCtrl(0xF0003);
    r = umdManSetupDataRequest(4, req);
    if (r != 0)
        return r;
    r = umdManDmaDispatch(4, 8, req);
    if (r != 0)
        return r;
    r = umdManDmaIssue(4);
    if (r != 0)
        return r;
    return umdManDmaWait(4, out, 0);
}

/* 0x141c - selector 5. */
static s32 umdManIssueDmaSel5(void)
{
    u32 req[8];
    u32 out[8];
    s32 r;

    sceSysregAtaBusClockEnable();
    sceUmdManGetUmdDrive(0);
    if ((sceUmdManGetIntrStateFlag() & 4) != 0)
        return 0x80211017;
    umdManDmaOrCtrl(0xF0003);
    r = umdManSetupDataRequest(5, req);
    if (r != 0)
        return r;
    r = umdManDmaDispatch(5, 16, req);
    if (r != 0)
        return r;
    sceKernelDcacheWritebackInvalidateRange(g_cmdDataBufB, 16);
    r = umdManDmaIssue(5);
    if (r != 0)
        return r;
    return umdManDmaWait(5, out, 0);
}

/* 0x16c4 - selector 9 (SPK). */
static s32 umdManIssueDmaSel9(void)
{
    u32 desc[12] = {0};   /* populated by the selector-9 preparer in the dispatcher */
    u32 out[8];
    s32 r;

    sceSysregAtaBusClockEnable();
    umdManDmaOrCtrl(0xF0003);
    if ((sceUmdManGetIntrStateFlag() & 4) != 0)
        return 0x80211017;
    r = umdManDmaDispatch(9, 0, desc);
    if (r != 0)
        return r;
    r = umdManDmaIssue(9);
    if (r != 0)
        return r;
    return umdManDmaWait(9, out, 0);
}

/*
 * 0x14dc - read the media key information off the disc with sense-driven retry.
 * Builds the ATAPI command block from the caller's parameters, arms the 10 s
 * command-timeout alarm, clears the SPK staging buffer, then loops issuing
 * READ MKI until it succeeds or a terminal sense comes back. On a timeout the
 * loop soft-resets the drive and re-arms before retrying. NOT READY / medium
 * not present (sense 2, ASC 0x3A) yields 0x802110A0 (and records 16/32 in the
 * request); a decryption fault (sense 9, ASC 0x05) yields 0xC0210004.
 */
static s32 umdManReadMKIRetry(void *req, u16 cdbWord0, u16 count, u8 b4, u8 b5, u8 b6)
{
    u8 params[8];
    u8 sense[20];
    SceUID alarmId;
    s32 r;
    s32 senseKey;

    if (req == NULL)              /* g_spkCtx is a fixed buffer, never NULL */
        return 0x80010016;
    *(u16 *)&params[0] = cdbWord0;
    *(u16 *)&params[2] = count;
    params[4] = b4;
    params[5] = b5;
    params[6] = b6;
    sceSysregAtaBusClockEnable();
    umdManDmaOrCtrl(0xF0013);
    if ((sceUmdManGetIntrStateFlag() & 4) != 0)
        return 0x80211017;
    alarmId = umdManDmaSetAlarm(10000000);
    g_discInfoWord = 0;
    memset(g_spkCtx, 0, 0x8000);
    sceKernelDcacheWritebackInvalidateRange(g_spkCtx, (u32)count << 11);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            umdManDmaReset();
            sceAtaDoSoftResetBit();
            alarmId = umdManDmaSetAlarm(10000000);
        }
        if (sceUmdManMediaPresent() == 0)
            return 0x80210003;             /* leaves the alarm armed, as retail */
        r = sceUmdExecReadMKICmd(req, params, count, g_spkCtx);
        if (r == 0)
            break;
        sceUmdExecReqSenseCmd(req, sense, 18);
        senseKey = sense[2] & 0xf;
        if (senseKey == 9) {
            if (sense[12] == 5) {
                r = 0xC0210004;
                break;
            }
        } else if (senseKey == 2) {
            if (sense[12] == 0x3A) {
                *(s32 *)((u8 *)req + 12) = 16;
                *(s32 *)((u8 *)req + 16) = 32;
                r = 0x802110A0;
                break;
            }
        }
        sceKernelDelayThread(1000);
    }
    umdManDmaCancelAlarm(alarmId);
    return r;
}

/*
 * 0x4d3c - map an ATAPI opcode to its packet-format class (1/2/4/8), or 0 for
 * an unknown opcode. Opcodes below 240 index the standard table; the vendor
 * UMD opcodes (>= 240) index the second table.
 */
static s32 umdManClassifyOpcode(s32 opcode)
{
    const u8 (*tbl)[2];
    s32 n, i;

    if (opcode < 240) {
        tbl = g_packetClass16;
        n = 16;
    } else {
        tbl = g_packetClass240;
        n = 11;
    }
    for (i = 0; i < n; i++) {
        if (tbl[i][0] == opcode)
            return tbl[i][1];
    }
    return 0;
}

/*
 * 0x5230 - build the CDB for the READ-family packet commands (0x28 READ(10),
 * 0x34 (pre)fetch, 0xAD read structure). The 32-bit LBA at param[0..3] is laid
 * out big-endian in cdb[2..5]; the per-opcode tails place the transfer length
 * and flags. READ(10) ORs the streaming bit into cdb[9] when the request's
 * mode word (+0x08) is 176.
 */
static s32 umdManFormatReadPacket(s32 opcode, void *req, const u8 *param)
{
    void *sub;
    u8 *cdb;

    if (req == NULL)
        return 0x80010016;
    sub = *(void **)((u8 *)req + 0x1C);
    if (sub == NULL)
        return 0x80010016;
    cdb = *(u8 **)((u8 *)sub + 0x0C);
    if (cdb == NULL || param == NULL)
        return 0x80010016;

    cdb[0] = (u8)opcode;
    cdb[2] = param[3];            /* big-endian LBA from param[0..3] */
    cdb[3] = param[2];
    cdb[4] = param[1];
    cdb[5] = param[0];

    if (opcode == 0x34) {
        cdb[6] = 0;
        cdb[1] = param[10];
        cdb[7] = param[9];
        cdb[8] = param[8];
    } else if (opcode == 0x28) {
        cdb[6] = 0;
        cdb[1] = param[10];
        cdb[7] = param[9];
        cdb[8] = param[8];
        if (*(s32 *)((u8 *)req + 8) == 176)
            cdb[9] = param[11] | 0x80;
    } else if (opcode == 0xAD) {
        cdb[6] = param[14];
        cdb[7] = param[12];
        cdb[8] = param[9];
        cdb[9] = param[8];
        cdb[10] = param[13];
        cdb[11] = param[11];
    } else {
        return 0x8021101d;
    }
    return 0;
}

/*
 * 0x53f0 - class-1 packet formatter: the short mandatory commands plus the
 * SET CD SPEED / SEEK / vendor passthroughs. 'req' is the outer request whose
 * +0x1C sub-object carries the 0x0C CDB pointer.
 */
static s32 umdManFormatPacketClass1(s32 opcode, void *req, const u8 *param)
{
    void *sub;
    u8 *cdb;
    s32 r;

    switch (opcode) {
    case 0x00:
    case 0x25:
        return umdManFormatOpcodeByte(opcode, *(void **)((u8 *)req + 0x1C));
    case 0x34:
        r = umdManFormatReadPacket(0x34, req, param);
        return (r != 0) ? r : 0;
    case 0xF3:
    case 0xF6:
    case 0xF7:
    case 0xF8:
        r = umdManFormatVendorPacket(opcode, req, param);
        return (r != 0) ? r : 0;
    case 0x1B:
        sub = *(void **)((u8 *)req + 0x1C);
        if (sub == NULL)
            return 0x80010016;
        cdb = *(u8 **)((u8 *)sub + 0x0C);
        if (cdb == NULL || param == NULL)
            return 0x80010016;
        cdb[0] = (u8)opcode;
        cdb[1] = param[0];
        cdb[4] = param[1];
        cdb[5] = param[2];
        return 0;
    case 0x1E:
        sub = *(void **)((u8 *)req + 0x1C);
        if (sub == NULL)
            return 0x80010016;
        cdb = *(u8 **)((u8 *)sub + 0x0C);
        if (cdb == NULL || param == NULL)
            return 0x80010016;
        cdb[0] = (u8)opcode;
        cdb[4] = param[0];
        return 0;
    case 0x2B: {
        u32 lba;
        sub = *(void **)((u8 *)req + 0x1C);
        lba = *(const u32 *)param;
        if (sub == NULL)
            return 0x80010016;
        cdb = *(u8 **)((u8 *)sub + 0x0C);
        if (cdb == NULL)
            return 0x80010016;
        cdb[0] = (u8)opcode;
        cdb[2] = (u8)(lba >> 24);
        cdb[3] = (u8)(lba >> 16);
        cdb[4] = (u8)(lba >> 8);
        cdb[5] = (u8)lba;
        return 0;
    }
    case 0xBB:
        sub = *(void **)((u8 *)req + 0x1C);
        if (sub == NULL)
            return 0x80010016;
        cdb = *(u8 **)((u8 *)sub + 0x0C);
        if (cdb == NULL || param == NULL)
            return 0x80010016;
        cdb[0] = 0xBB;
        cdb[1] = param[0] & 1;
        cdb[2] = param[3];
        cdb[3] = param[2];
        cdb[4] = param[5];
        cdb[5] = param[4];
        cdb[11] = (u8)(param[1] << 6);
        return 0;
    default:
        return 0x8021101d;
    }
}

/*
 * 0x4e88 - class-2 packet formatter: the data-in commands (sense/inquiry/mode
 * sense/event status/read structures) routed to their dedicated builders, with
 * the vendor opcodes handed to the vendor-packet builder.
 */
static s32 umdManFormatPacketClass2(s32 opcode, void *req, const u8 *param)
{
    void *sub = *(void **)((u8 *)req + 0x1C);
    s32 r;

    switch (opcode) {
    case 0x03:
        r = umdManFormatRequestSense(sub, *(const s32 *)param);
        break;
    case 0x12:
        r = umdManFormatInquiry(sub, param);
        break;
    case 0x23:
        r = umdManFormatReadFormatCapacities(sub, *(const s32 *)param);
        break;
    case 0x25:
        return umdManFormatOpcodeByte(0x25, sub);
    case 0x28:
    case 0xAD:
        r = umdManFormatReadPacket(opcode, req, param);
        break;
    case 0x4A:
        r = umdManFormatGetEventStatus(sub, param);
        break;
    case 0x51:
        r = umdManFormatReadDiscInfo(sub, *(const s32 *)param);
        break;
    case 0x5A:
        r = umdManFormatModeSense10(sub, param);
        break;
    case 0xBD:
        r = umdManFormatMechanismStatus(sub, *(const s32 *)param);
        break;
    case 0xF0:
    case 0xF2:
    case 0xF4:
    case 0xF5:
    case 0xF9:
    case 0xFA:
    case 0xFC:
        r = umdManFormatVendorPacket(opcode, req, param);
        break;
    default:
        return 0x8021101d;
    }
    return (r != 0) ? r : 0;
}

/*
 * 0x4dbc - class-4 packet formatter: MODE SELECT(10) and the class-4 vendor
 * opcodes.
 */
static s32 umdManFormatPacketClass4(s32 opcode, void *req, const u8 *param)
{
    s32 r;

    switch (opcode) {
    case 0x55:
        r = umdManFormatModeSelect10(*(void **)((u8 *)req + 0x1C), param);
        break;
    case 0xF5:
    case 0xFB:
    case 0xFD:
        r = umdManFormatVendorPacket(opcode, req, param);
        break;
    default:
        return 0x8021101d;
    }
    return (r != 0) ? r : 0;
}

/*
 * 0x4e30 - class-8 packet formatter: READ(10) and the one class-8 vendor
 * opcode.
 */
static s32 umdManFormatPacketClass8(s32 opcode, void *req, const u8 *param)
{
    s32 r;

    switch (opcode) {
    case 0x28:
        r = umdManFormatReadPacket(0x28, req, param);
        break;
    case 0xF1:
        r = umdManFormatVendorPacket(0xF1, req, param);
        break;
    default:
        return 0x8021101d;
    }
    return (r != 0) ? r : 0;
}

/*
 * 0x4c54 - format an ATAPI packet command: classify 'opcode', then hand the
 * request off to the matching class formatter. Unknown opcodes yield
 * 0x8021101d; the (unused) class-16 slot formats nothing and returns 0.
 */
static s32 umdManFormatPacket(void *req, s32 opcode, const u8 *param)
{
    s32 cls = umdManClassifyOpcode(opcode);

    switch (cls) {
    case 1:
        return umdManFormatPacketClass1(opcode, req, param);
    case 2:
        return umdManFormatPacketClass2(opcode, req, param);
    case 4:
        return umdManFormatPacketClass4(opcode, req, param);
    case 8:
        return umdManFormatPacketClass8(opcode, req, param);
    case 16:
        return 0;
    default:
        return 0x8021101d;
    }
}

/*
 * 0xde8c - once the drive is activated, spin resetting the DMA engine every
 * millisecond. Runs as a dedicated thread; returns immediately if the drive is
 * not active.
 */
static s32 umdManDmaResetThread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    if (umdManGetActivated() != 1)
        return 0;
    for (;;) {
        umdManDmaReset();
        sceKernelDelayThread(1000);
    }
}

/*
 * 0xdf8c - the "SceUmdManMount" callback thread. It blocks on g_cbEventFlag,
 * then, if the drive is settled (not busy, media cached, no pending ATA
 * interrupt), takes the drive semaphore and dispatches a pending insert/eject
 * transition, reporting the resulting drive and error status.
 */
static s32 umdManCallbackThread(SceSize args, void *argp)
{
    u32 outBits;
    s32 ret;

    (void)args;
    (void)argp;
    for (;;) {
        if (sceKernelWaitEventFlag(g_cbEventFlag, 1, 0x21, &outBits, NULL) < 0) {
            umdManClearAtaIntrState(32);
            continue;
        }
        if ((sceUmdGetDriveStatus() & 0x21) ||
            umdManGetCachedDriveStatus() == 0 ||
            (sceUmdManGetIntrStateFlag() & 0xd) ||
            sceUmdManWaitSema() < 0) {
            umdManClearAtaIntrState(32);
            continue;
        }
        if ((sceUmdGetDriveStatus() & 0x21) ||
            umdManGetCachedDriveStatus() == 0 ||
            (sceUmdManGetIntrStateFlag() & 0xf)) {
            sceUmdManSignalSema();
            umdManClearAtaIntrState(32);
            continue;
        }
        ret = umdManDispatchInsEject(32, g_discChanged);
        if (ret >= 0) {
            sceUmdClearDriveStatus(9);
            g_discChanged = 0;
            umdManNotifyDriveStatus(sceKernelGetCompiledSdkVersion() == 0 ? 34 : 50);
            sceUmdSetErrorStatus(ret);
            umdManSetErrorStatus(ret);
        } else {
            sceUmdClearDriveStatus(48);
            if (!(sceUmdManGetIntrStateFlag() & 0xf) &&
                umdManQueryMediaPresent() != 0) {
                umdManNotifyDriveStatus(8);
                sceUmdSetErrorStatus(0x80210001);
                umdManSetErrorStatus(ret);
            } else {
                sceUmdSetDriveStatus(8);
                umdManSetErrorStatus(ret);
            }
        }
        sceUmdManSignalSema();
        umdManClearAtaIntrState(32);
    }
    return 0; /* not reached */
}

/*
 * 0xdecc - create the "SceUmdManMount" event flag and callback thread and start
 * it. On any failure the partially created objects are torn down.
 */
static s32 umdManStartCallbackThread(void)
{
    SceUID evid;
    SceUID thid;

    g_cbThreadPrio = 15;
    evid = sceKernelCreateEventFlag("SceUmdManMount", 0x201, 0, NULL);
    if (evid < 0)
        return evid;
    g_cbEventFlag = evid;
    thid = sceKernelCreateThread("SceUmdManMount", umdManCallbackThread,
                                 g_cbThreadPrio, 3072, 0x100001, NULL);
    g_cbThreadId = thid;
    if (thid < 0) {
        sceKernelDeleteEventFlag(g_cbEventFlag);
        return thid;
    }
    sceKernelStartThread(thid, 0, NULL);
    return 0;
}

/*
 * 0xe100 - tear down the callback thread and its event flag.
 */
static void umdManDeleteCallbackThread(void)
{
    sceKernelDeleteThread(g_cbThreadId);
    sceKernelDeleteEventFlag(g_cbEventFlag);
}

/*
 * 0xe130 - arm the ATA interrupt state and kick the callback thread.
 */
static void umdManKickCallbackThread(void)
{
    umdManSetAtaIntrState(32);
    sceKernelSetEventFlag(g_cbEventFlag, 1);
}

/*
 * 0xa748 - power down / deactivate the drive. When lepton power is already
 * pending it just stops the SPK engine and powers the drive controller off;
 * otherwise it performs the full tear-down (reset ATA, disable the clock I/O,
 * power the lepton rail and clock off for a UMD drive), clears the activated
 * and cached-presence flags, and marks lepton power pending.
 */
static s32 umdManDeactivateDrive(void)
{
    if (umdManGetLeptonPowerPending() != 0) {
        umdManSpkStart(0);
        if (sceAtaIsUmdDrive() != 0)
            sceKernelSetQTGP2(NULL);
        umdManDrivePowerCtrl(0, 0);
        return 0;
    }

    if (sceAtaIsUmdDrive() != 0) {
        umdManSetPort25GpioMode();
        umdManSetDoorGpioMode();
    }
    sceAtaAhbIDEResetAssert();
    sceAtaDisableClkIo(128);
    if (sceAtaIsUmdDrive() != 0) {
        sceSysconResetDevice(2, 1);
        sceClockgenLeptonClkDisable();
        sceSysconCtrlLeptonPower(0);
    }
    umdManSetActivated(0);
    umdManSetCachedPresence(0);
    umdManSetLeptonPowerPending(1);
    return 0;
}

/*
 * 0xa830 - react to a drive status change. Re-selects the ATA bus clock from
 * the AHB ATA register block. If 'activated' is non-zero it queues a power-off
 * command (0x100, -1); otherwise, for a DVD drive it clears the pending ATA
 * interrupt (unless a type-4 task is already queued) and the dispatch flag, and
 * finally notifies drive-present status 2 when the medium is present.
 */
static s32 umdManDispatchDriveStatus(s32 activated)
{
    u32 *block = sceAtaAhbGetAtaBlock(activated);

    sceSysregAtaClkSelect((s32)block[0]);
    if (activated != 0) {
        umdManDispatchPower(256, -1);
        return 0;
    }
    if (sceAtaIsDvdDrive() != 0) {
        if (sceUmdManTaskIsInQueue(4) == 0)
            umdManClearAtaIntrState(4);
        g_dispatchFlag = 0;
    }
    if (umdManQueryMediaPresent() == 1)
        umdManNotifyDriveStatus(2);
    return 0;
}

/*
 * 0xa8d4 - one iteration of the drive-status-change worker: reset DMA, and if
 * the drive is currently activated deactivate it; then block on the drive-
 * status event flag (bit 2, 0x21 wait mode), clear the dispatch flag, and
 * dispatch the new status. Finally, on a game (sceKernelApplicationType()==256)
 * with a late SDK, a present medium and sceUmdMan_driver_0F648A61()==2, it
 * reports a "medium changed" error (clear status 54, notify 1, error 0x80210003).
 */
static s32 umdManDriveStatusWorker(void)
{
    SceUID evf = umdManGetDriveStatEvf();
    s32    activated;
    u32    outBits;

    umdManDmaReset();
    activated = umdManGetActivated();
    if (activated == 1)
        umdManDeactivateDrive();

    sceKernelWaitEventFlag(evf, 2, 0x21, &outBits, NULL);
    g_dispatchFlag = 0;
    if (activated == 1)
        umdManDmaReset();

    umdManDispatchDriveStatus(activated);

    if (sceUmdManTaskIsInQueue(4) == 0)
        umdManClearAtaIntrState(4);

    if (sceKernelGetCompiledSdkVersion() > 0x2060010
        && umdManQueryMediaPresent() != 0
        && sceKernelApplicationType() == 256
        && sceUmdMan_driver_0F648A61() == 2) {
        sceUmdClearDriveStatus(54);
        umdManNotifyDriveStatus(1);
        umdManSetErrorStatus(0x80210003);
    }
    g_dispatchFlag = 0;
    return 0;
}

/* 0x4bbc - set the LPN wakeup-hold flag (v0xA260). */
static void umdManSetLpnWakeupHold(s32 hold)
{
    g_lpnWakeupHold = hold;
}

/*
 * 0x9fd0 - handle a media-present status change. Marks the cached drive status
 * as present (1) and, with interrupts masked, notifies the appropriate drive
 * status depending on activation state, the processing task, media presence,
 * the ready flag and the interrupt-state flag. 'insert' non-1 while the drive
 * is inactive just reports present/absent; insert==1 queues a power-on.
 */
static s32 umdManHandleMediaPresent(s32 insert)
{
    s32 oldCached = umdManGetCachedDriveStatus();
    s32 intrState, activated;
    int notifyPath = 1;

    umdManSetCachedDriveStatus(1);
    intrState = sceKernelCpuSuspendIntr();
    activated = umdManGetActivated();

    if (activated == 1) {
        if (sceUmdManGetProcessingTaskId() != 512) {
            notifyPath = 0;
            if (oldCached == 0) {
                g_discChanged = 1;
                if (sceUmdManGetReadyFlag() == 1) {
                    umdManKickCallbackThread();
                } else if (umdManQueryMediaPresent() == 0) {
                    sceUmdClearDriveStatus(54);
                    umdManNotifyDriveStatus(1);
                } else if ((sceUmdManGetIntrStateFlag() & 0xd2) == 0) {
                    sceUmdClearDriveStatus(48);
                    umdManNotifyDriveStatus(8);
                }
            } else {
                if (umdManQueryMediaPresent() == 0) {
                    sceUmdClearDriveStatus(54);
                    umdManNotifyDriveStatus(1);
                } else if (sceUmdManGetReadyFlag() != 1) {
                    if ((sceUmdManGetIntrStateFlag() & 0xd2) == 0) {
                        sceUmdClearDriveStatus(48);
                        umdManNotifyDriveStatus(8);
                    }
                } else {
                    sceUmdClearDriveStatus(9);
                    if ((sceUmdGetDriveStatus() & 0x20) != 0) {
                        umdManNotifyDriveStatus(
                            sceKernelGetCompiledSdkVersion() == 0 ? 34 : 50);
                    } else if ((sceUmdManGetIntrStateFlag() & 0x20) == 0) {
                        umdManKickCallbackThread();
                    }
                }
            }
        }
        /* else: processing task 512 -> fall through to the notify path */
    }

    if (notifyPath) {
        if (insert == 1) {
            g_discChanged = 1;
            umdManDispatchPower(256, -1);
        } else {
            umdManNotifyDriveStatus(umdManQueryMediaPresent() == 1 ? 2 : 1);
        }
    }

    sceKernelCpuResumeIntr(intrState);
    return 0;
}

/*
 * 0xa170 - handle a media-absent status change. Clears the cached drive status
 * (0) and notifies/clears the drive status according to the activation state
 * and the reason code 'reason'. When active, reason 0 or 0x12 powers the drive
 * off (0x200); otherwise it reports the ready/not-ready status. When inactive,
 * reports status 8 and, for reason 1, queues a power-on (0x100).
 */
static s32 umdManHandleMediaAbsent(s32 reason)
{
    umdManSetCachedDriveStatus(0);
    if (umdManGetActivated() == 1) {
        if (reason == 0 || reason == 0x12) {
            sceUmdClearDriveStatus(48);
            umdManNotifyDriveStatus(8);
            umdManDispatchPower(512, -1);
        } else {
            sceUmdClearDriveStatus(32);
            if (sceUmdManGetReadyFlag() == 1)
                umdManNotifyDriveStatus(18);
            else
                umdManNotifyDriveStatus(8);
        }
    } else {
        sceUmdClearDriveStatus(48);
        umdManNotifyDriveStatus(8);
        if (reason == 1)
            umdManDispatchPower(256, -1);
    }
    return 0;
}

/*
 * 0xa390 - spin-wait for the UMD/DVD drive to become ready after a media
 * change. Arms a ~60ms command alarm, then polls sceUmdManCheckDeviceReady,
 * issuing REQUEST SENSE between tries and mapping the sense key/ASC to a UMD
 * error status (0x802110a0 not-ready, 0x802110b1 medium error, 0x80211014 bad
 * interrupt state). Returns 0 once ready, or the error status otherwise.
 */
static s32 umdManWaitDeviceReady(s32 arg)
{
    UmdManDrive *drive;
    u32 senseWords[5];
    u8 *sense = (u8 *)senseWords;
    s32 alarmId;
    s32 status = 0x80010016;

    if (arg != 0)
        return 0x80010016;

    drive = sceUmdManGetUmdDrive(0);
    senseWords[0] = 0;
    senseWords[1] = 0;
    senseWords[2] = 0;
    senseWords[3] = 0;
    *(u16 *)(sense + 16) = 0;

    if (sceAtaIsUmdDrive() != 0 && sceUmdManMediaPresent() == 0) {
        sceUmdManLPNNegateWakeup();
        *(s32 *)((u8 *)drive + 12) = 16;
        *(s32 *)((u8 *)drive + 16) = 32;
        return 0x802110a0;
    }

    alarmId = sceUmdManSetAlarm(0x3938700);

    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            umdManSetErrorStatus(0x802110b1);
            status = 0x802110b1;
            break;
        }
        if (sceAtaIsUmdDrive() != 0) {
            if (sceUmdManMediaPresent() == 0) {
                sceUmdManLPNNegateWakeup();
                *(s32 *)((u8 *)drive + 12) = 16;
                *(s32 *)((u8 *)drive + 16) = 32;
                sceAtaDoSoftResetBit();
                status = 0x802110a0;
                break;
            }
            *(s32 *)((u8 *)drive + 16) = 16;
            *(s32 *)((u8 *)drive + 12) = 32;
        } else {
            if ((sceUmdManGetIntrStateFlag() & 0xc) != 0) {
                status = 0x80211014;
                break;
            }
        }

        status = sceUmdManCheckDeviceReady(drive);
        if (status == 0)
            break;

        sceKernelDelayThread(0xc350);
        if (sceUmdExecReqSenseCmd(drive, sense, 18) == 0) {
            s32 senseKey = sense[2] & 0xf;
            s32 asc = sense[12];

            if (senseKey == 2) {
                if (asc == 58) {
                    *(s32 *)((u8 *)drive + 12) = 16;
                    *(s32 *)((u8 *)drive + 16) = 32;
                    status = 0x802110a0;
                    break;
                }
            } else if (senseKey == 9) {
                if (asc == 5) {
                    status = 0x802110b1;
                    break;
                }
            }
        }
        sceKernelDelayThread(0xc350);
    }

    sceUmdManCancelAlarm(alarmId);
    return status;
}

/*
 * 0xabd0 - invoke the registered "detect" callback (registered by 0x3A6DE7D6)
 * with the registrant module's gp active, then reconcile drive status. On a
 * callback failure it reports status 8 / sets error 0x80210001 and the
 * callback's own error. When the callback argument's first word is set or the
 * registrant flag is negative it latches a pending disc change. Returns the
 * callback's result, or 0x80010016 when no callback is registered.
 */
static s32 umdManInvokeDetectCb(void)
{
    s32 ret;

    if (g_detectCb == NULL) {
        sceUmdClearDriveStatus(48);
        umdManNotifyDriveStatus(8);
        umdManClearAtaIntrState(64);
        return 0x80010016;
    }

    sceUmdClearDriveStatus(8);
    {
        s32 savedGp;

        /* Same volatile-save idiom as umdManDispatchInsEject. */
        __asm__ __volatile__ ("move %0, $gp" : "=r" (savedGp));
        pspSetGp(g_detectCbGp);
        ret = ((s32 (*)(void *))g_detectCb)(g_detectCbArg);
        pspSetGp(savedGp);
    }

    if (ret != 0) {
        sceUmdClearDriveStatus(48);
        if (sceUmdManMediaPresent() != 0)
            umdManNotifyDriveStatus(8);
        else
            sceUmdSetDriveStatus(8);
        sceUmdSetErrorStatus(0x80210001);
        umdManSetErrorStatus(ret);
    } else {
        umdManSetAtaIntrState(128);
    }

    if (*(s32 *)g_detectCbArg != 0 || g_detectCbFlag < 0) {
        g_pendingEject = 1;
        g_discChanged = 1;
    } else {
        g_discChanged = 0;
        g_pendingEject = 0;
    }
    umdManClearAtaIntrState(64);
    return ret;
}

/*
 * 0xae90 - issue the SET CD SPEED command (fastest speed) to the drive and
 * retry until it succeeds or the ~60ms command alarm expires. Returns 0 on
 * success, 0x80010016 if there is no drive, or 0x80010074 on timeout.
 */
static s32 umdManSetDriveSpeed(s32 device)
{
    void *drive = sceUmdManGetUmdDrive(device);
    u32 cmdWords[2];
    u8 *cmd = (u8 *)cmdWords;
    SceUID alarmId;
    s32 result;

    if (drive == NULL)
        return 0x80010016;

    sceKernelDipsw(18);

    cmd[0] = 0;
    cmd[1] = 1;
    *(u16 *)(cmd + 2) = 0xffff;
    *(u16 *)(cmd + 4) = 0xffff;

    alarmId = sceUmdManSetAlarm(0x3938700);
    for (;;) {
        result = sceUmdExecSetCDSpeedCmd(drive, cmd);
        if (result == 0)
            break;
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
    }
    sceUmdManCancelAlarm(alarmId);
    return result;
}

/*
 * 0xce44 - wait for the medium to become lockable: arm a ~40s alarm and loop
 * issuing SET LOCK LENGTH (0x40) until it succeeds or times out. If the medium
 * disappears it soft-resets the ATA bus and returns 0x802110a0. Returns 0 on
 * success, 0x80010074 on timeout.
 */
static s32 umdManWaitMediaLock(void)
{
    void *drive = sceUmdManGetUmdDrive(0);
    SceUID alarmId = sceUmdManSetAlarm(0x2625a00);
    s32 status = 0x80010074;

    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            *(s32 *)((u8 *)drive + 16) = 32;
            *(s32 *)((u8 *)drive + 12) = 16;
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            status = 0x802110a0;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            status = 0x80010074;
            break;
        }
        status = sceUmdExecSetLockLengthCmd(drive, 64);
        if (status == 0)
            break;
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    return status;
}

/*
 * 0xadfc - activate the drive for a command: if the Lepton power is not already
 * held, start the sceAta device, scan/select it and mark the power held; then
 * prime the ATA command buffer, wait for the drive to be ready and set its
 * speed. Returns the set-speed result, or 0x80010016 if the drive won't start.
 */
static s32 umdManActivateDrive(s32 device)
{
    void *drive;
    s32 result;

    if (umdManGetLeptonPowerPending() == 0) {
        drive = sceUmdManStart(device);
        if (drive == NULL)
            return 0x80010016;
        sceAtaScanDevice();
        sceAtaSelectDevice(*(s8 *)(*(void **)drive));
        umdManSetLeptonPowerPending(1);
    }
    sceAtaSetCreatAtapiCmd((void *)umdManFormatPacket);   /* retail v0x4C54 */
    umdManWaitDeviceReady(device);
    result = umdManSetDriveSpeed(device);
    umdManSetLeptonPowerPending(1);
    return result;
}

/*
 * 0xb550 - poll GET EVENT STATUS to detect a DVD media-presence change. Loops
 * the command (re-issuing REQUEST SENSE on 0x8021100d/0x8021100f) under a ~25s
 * alarm, then extracts the presence bit. On a change it updates the cached
 * flags and, when 'notify' is set and no blocking interrupt state is pending,
 * queues the matching power command and (on removal) reports a media error.
 */
static s32 umdManDetectDvdMedia(void *drive, s32 notify)
{
    u8 cdb[16];
    u8 buf[32] = { 0 };
    SceUID alarmId;
    s32 result;
    s32 present;
    s32 intrState;

    cdb[0] = 8;
    cdb[1] = 0;
    cdb[2] = 16;
    cdb[3] = 1;
    *(u8 *)(*(void **)drive) = 0;

    alarmId = sceUmdManSetAlarm(0x17d7840);
    for (;;) {
        result = sceUmdExecGetEventStatusCmd(drive, cdb, buf);
        if (result == 0)
            break;
        if ((u32)result == 0x8021100d || (u32)result == 0x8021100f)
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    if (result != 0)
        return result;

    present = (buf[5] >> 1) & 1;
    intrState = sceKernelCpuSuspendIntr();

    if (g_dvdPrevPresent >= 0 && present == g_dvdPrevPresent) {
        sceKernelCpuResumeIntr(intrState);
        return 0;
    }
    g_dvdPrevPresent = present;

    if (present != 0) {
        g_dvdDiscPresent = 1;
        if (notify != 0 && (sceUmdManGetIntrStateFlag() & 0xd) == 0) {
            umdManSetAtaIntrState(2);
            umdManDispatchPower(2, -1);
        }
    } else {
        g_dvdDiscPresent = 0;
        if (notify != 0 && (sceUmdManGetIntrStateFlag() & 0xc) == 0) {
            sceUmdClearDriveStatus(54);
            umdManNotifyDriveStatus(1);
            sceUmdSetErrorStatus(0x80210003);
            umdManSetAtaIntrState(1);
            umdManDispatchPower(1, -1);
        }
    }

    sceKernelCpuResumeIntr(intrState);
    return 0;
}

/*
 * 0xc5f0 - firmware work-around: for drives whose version string is neither
 * "1.020" nor "1.090", read the vendor mode page (MODE SENSE) and, if the
 * target bit does not already match 'enable', rewrite it with MODE SELECT.
 * Each command is retried under an alarm while media is present. Returns 0 on
 * success/no-op, or a UMD error status.
 */
static s32 umdManApplyVendorModePage(void *drive, s32 enable)
{
    u8 *fwVer = umdManGetDriveFwVerBuf();
    u8 cdb[16];
    u8 buf[32];
    SceUID alarmId;
    s32 result;
    s32 page;

    if (drive == NULL || enable >= 2 || fwVer == NULL)
        return 0x80010016;

    if (strncmp((char *)fwVer, "1.020", 5) == 0)
        return 0;
    if (strncmp((char *)fwVer, "1.090", 5) == 0)
        return 0;

    cdb[0] = 8;
    cdb[1] = 8;
    cdb[4] = 22;
    cdb[5] = 0;
    alarmId = sceUmdManSetAlarm(0x2625a00);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110a0;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
        result = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (result == 0)
            break;
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    if (result != 0)
        return result;

    page = buf[20] >> 3;
    if ((page == 1 && enable == 1) || (page == 0 && enable == 0))
        return 0;

    buf[20] = (u8)(enable << 3);
    cdb[0] = 16;
    cdb[1] = 0;
    cdb[4] = 22;
    cdb[5] = 0;
    alarmId = sceUmdManSetAlarm(0x1c9c380);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110a0;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
        result = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (result == 0)
            break;
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    return result;
}

/*
 * 0x4758 - read-modify-write the drive's vendor mode page in three alarm-gated
 * stages: MODE SENSE the 8-byte header to learn the page length, MODE SENSE the
 * full page, then set bytes 15/23/27 and MODE SELECT it back. Each command is
 * retried while media is present. Returns 0 on success or a UMD error status.
 */
static s32 umdManRewriteModePage(void *drive)
{
    u8 cdb[16];
    u8 buf[80];
    SceUID alarmId;
    s32 result;
    s32 pageLen;

    if (drive == NULL)
        return 0x80010016;

    /* Stage 1: read the 8-byte mode header. */
    cdb[0] = 8;
    cdb[1] = 26;
    cdb[4] = 8;
    cdb[5] = 0;
    alarmId = sceUmdManSetAlarm(0x2625a00);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110a0;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
        result = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (result == 0)
            break;
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(3000);
    }
    sceUmdManCancelAlarm(alarmId);
    if (result != 0)
        return result;

    /* Stage 2: read the full page using the returned length + 2. */
    pageLen = ((buf[0] << 8) | buf[1]) + 2;
    cdb[0] = 8;
    cdb[1] = 26;
    cdb[4] = (u8)pageLen;
    cdb[5] = (u8)(pageLen >> 8);
    alarmId = sceUmdManSetAlarm(0x2625a00);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110a0;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
        result = sceUmdExecModSenseCmd(drive, cdb, buf);
        if (result == 0)
            break;
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        sceKernelDelayThread(3000);
    }
    sceUmdManCancelAlarm(alarmId);
    if (result != 0)
        return result;

    /* Stage 3: patch the page bytes and write it back. */
    buf[15] = 6;
    buf[23] = 4;
    buf[27] = 4;
    cdb[0] = 16;
    cdb[1] = 0;
    cdb[4] = (u8)pageLen;
    cdb[5] = (u8)(pageLen >> 8);
    alarmId = sceUmdManSetAlarm(0x1c9c380);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110a0;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
        result = sceUmdExecModSelectCmd(drive, cdb, buf);
        if (result == 0)
            break;
        sceKernelDelayThread(3000);
        sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
    }
    sceUmdManCancelAlarm(alarmId);
    return result;
}

/*
 * 0xaa28 - power up and detect media on device 0. If the Lepton power is not
 * already pending, start the drive, scan/select it, reset its state byte and
 * re-run the servo calibration, then mark power pending. Then poll
 * umdManDetectDvdMedia() under a 60s alarm until it reports media (0) or the
 * command timer fires. Returns 0 or a UMD error status.
 */
static s32 umdManRunDvdDetect(s32 device, s32 notify)
{
    void *drive;
    SceUID alarmId;
    s32 result;

    if (device != 0)
        return 0x80010013;

    if (umdManGetLeptonPowerPending() == 0) {
        drive = sceUmdManStart(0);
        if (drive == NULL)
            return 0x80010016;
        sceAtaScanDevice();
        sceAtaSelectDevice(0);
        *(u8 *)(*(void **)drive) = 0;
        sceAtaSetCreatAtapiCmd((void *)umdManFormatPacket);
        umdManSetLeptonPowerPending(1);
    }

    drive = sceUmdManGetUmdDrive(device);
    if (drive == NULL)
        return 0x80010016;

    alarmId = sceUmdManSetAlarm(0x3938700);
    for (;;) {
        if (sceUmdManGetCommandTimerFlag() == 1) {
            result = 0x80010074;
            break;
        }
        result = umdManDetectDvdMedia(drive, notify);
        if (result == 0)
            break;
    }
    sceUmdManCancelAlarm(alarmId);
    g_dvdDetectDone = 1;
    return result;
}

/*
 * 0x2188 - issue an "allocate from read" command (opcode 5 or 6) for the disc
 * structure. The transfer length is derived from the disc-info block; opcode 5
 * forces the default length. The command is retried under a 28s alarm. If media
 * disappears mid-sequence the Lepton wake-up is toggled (for 1.090/1.020
 * firmware) or simply negated and the drive is soft-reset.
 */
static s32 umdManReadDiscStructure(s32 cmd)
{
    void *drive;
    u8 *info;
    u32 cdbBuf[2];
    u8 *cdb = (u8 *)cdbBuf;
    SceUID alarmId;
    s32 result;
    s32 capacity;

    drive = sceUmdManGetUmdDrive(0);
    if (drive == NULL)
        return 0x80010016;

    info = (u8 *)sceUmdManGetUmdDiscInfo();
    if (info[104] == 0)
        capacity = 0x30000;
    else if (info[102] == 0)
        capacity = ~(*(s32 *)(info + 120)) & 0x00fffff0;
    else
        capacity = *(s32 *)(info + 124) & 0x000ffff0;

    if (cmd == 5) {
        capacity = 0x30000;
        *(u16 *)(cdb + 4) = 1;
    } else if (cmd == 6) {
        *(u16 *)(cdb + 4) = 2;
    } else {
        return 0;
    }
    *(s32 *)cdb = capacity;
    cdb[6] = 0;

    alarmId = sceUmdManSetAlarm(0x1ab3f00);
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            if ((sceUmdManGetIntrStateFlag() & 4) == 0) {
                u8 *fwVer = umdManGetDriveFwVerBuf();
                if (strncmp((char *)fwVer, "1.090", 5) == 0 ||
                    strncmp((char *)fwVer, "1.020", 5) == 0) {
                    sceKernelDelayThread(0x1e8480);
                    umdManSetLpnWakeupHold(1);
                    sceKernelDelayThread(10000);
                    sceUmdManLPNAssertWakeup();
                    sceKernelDelayThread(10000);
                    umdManSetLpnWakeupHold(0);
                }
            }
            sceUmdManLPNNegateWakeup();
            *(s32 *)((u8 *)drive + 12) = 16;
            *(s32 *)((u8 *)drive + 16) = 32;
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110a0;
            break;
        }
        *(s32 *)((u8 *)drive + 16) = 16;
        *(s32 *)((u8 *)drive + 12) = 32;
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110b1;
            break;
        }
        result = sceUmdExecAllocateFromReadCmd(drive, cdb, cmd);
        if (result == 0)
            break;
        if (result == (s32)0x8021100f) {
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
            if ((*((u8 *)drive + 42) & 0xf) == 9 && *((u8 *)drive + 52) == 5) {
                result = 0x802110b1;
                break;
            }
        } else {
            sceUmdExecReqSenseCmd(drive, (u8 *)drive + 40, 18);
        }
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    return result;
}

/*
 * 0xad0c - drive-status monitor thread. Waits on the drive-status event flag
 * (bit 16) with a timeout. On each wake-up (or timeout) it re-checks the ATA
 * interrupt state and, while the drive is activated and a detect callback is
 * registered, runs a media-detect pass. The poll interval is stretched to 3.3s
 * once settled and tightened to 1s while no callback is registered.
 */
static s32 umdManDetectThread(SceSize args, void *argp)
{
    SceUID evf;
    u32 outBits;
    SceUInt timeout = 0;
    s32 ret;

    (void)args;
    (void)argp;
    evf = umdManGetDriveStatEvf();
    for (;;) {
        ret = sceKernelWaitEventFlag(evf, 16,
                                     SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
                                     &outBits, &timeout);
        if (ret < 0 && ret != (s32)0x800201a8)   /* != WAIT_TIMEOUT */
            continue;
        if ((sceUmdManGetIntrStateFlag() & 4) != 0) {
            timeout = 3300000;
            continue;
        }
        if (sceUmdManWaitSema() < 0) {
            timeout = 3300000;
            continue;
        }
        if (g_detectCb == NULL) {
            sceUmdManSignalSema();
            timeout = 1000000;
            continue;
        }
        if (umdManGetActivated() == 1)
            umdManRunDvdDetect(0, 1);
        sceUmdManSignalSema();
        timeout = 3300000;
    }
    return 0; /* not reached */
}

/*
 * 0xb360 - create and start the DVD drive-status monitor thread (priority 13,
 * 2KB stack). Only done on a DVD drive; returns 0 otherwise or on success, or
 * the negative thread-create error.
 */
static s32 umdManStartDvdThread(void)
{
    SceUID thid;

    g_dvdThreadPrio = 13;
    if (sceAtaIsDvdDrive() == 0)
        return 0;
    thid = sceKernelCreateThread("SceUmdManDvd", umdManDetectThread,
                                 g_dvdThreadPrio, 2048, 0x100001, NULL);
    if (thid < 0)
        return thid;
    g_dvdThreadId = thid;
    sceKernelStartThread(thid, 0, NULL);
    return 0;
}

/*
 * 0xbc24 - power on the drive and run the Lepton wake-up / spin-up sequence.
 * Starts (or re-fetches) the drive, asserts the wake-up line, then polls an ATA
 * "class 1" packet command under a 5s alarm, inspecting REQUEST SENSE after each
 * attempt. Media that is still spinning up (key 2, ASC 0x3a/0x04) keeps the loop
 * going; other sense keys end it. On success the ID storage is reloaded and the
 * firmware version cached. Returns 0 or a UMD error status.
 */
static s32 umdManPowerOnDrive(s32 device)
{
    void *drive;
    u8 senseBuf[18];
    SceUID alarmId;
    s32 status;

    if (umdManGetLeptonPowerPending() == 0) {
        drive = sceUmdManStart(device);
        if (drive == NULL || *(void **)drive == NULL)
            return 0x8021100B;
        sceAtaScanDevice();
        sceAtaSelectDevice((s8)device);
        sceAtaSetCreatAtapiCmd((void *)umdManFormatPacket);   /* retail v0x4C54 */
        *(u8 *)(*(void **)drive) = (u8)device;
    } else {
        drive = sceUmdManGetUmdDrive(device);
        if (drive == NULL || *(void **)drive == NULL)
            return 0x80010016;
    }

    /* v0xbccc: refuse while the ATA interrupt state is unsettled. */
    if (sceUmdManGetIntrStateFlag() & 1) {
        *(u32 *)((u8 *)drive + 0x0C) = 16;
        *(u32 *)((u8 *)drive + 0x10) = 32;
        return 0x802110A0;
    }
    if (sceUmdManGetIntrStateFlag() & 0xc)
        return 0x80010001;

    /* v0xbcf8: pulse the Lepton wake-up line and reset the bus. */
    umdManSetLpnWakeupHold(1);
    sceAtaWaitBusBusyIE();
    (void)*(volatile u8 *)0xBD70000E;
    sceAtaDoSoftResetBit();
    sceKernelDelayThread(10000);
    sceUmdManLPNAssertWakeup();
    sceKernelDelayThread(10000);
    umdManSetLpnWakeupHold(0);
    alarmId = sceUmdManSetAlarm(0x4c4b40);

    for (;;) {
        memset(senseBuf, 0, 18);
        status = 0x80211009;

        if (sceUmdManGetIntrStateFlag() & 0xd) {
            /* v0xbecc: interrupt state went bad - bail out. */
            sceUmdManLPNNegateWakeup();
            status = 0x802110A0;
            *(u32 *)((u8 *)drive + 0x10) = 32;
            *(u32 *)((u8 *)drive + 0x0C) = 16;
            break;
        }
        if (sceUmdManGetCommandTimerFlag() == 1) {
            /* v0xbea8: timed out - reset and extend the alarm, then retry. */
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            alarmId = sceUmdManSetAlarm(0x4c4b40);
        }

        umdManAtaExecPacketClass1IE(drive);
        sceKernelDelayThread(0xc350);
        umdManExecReqSenseIE(drive, senseBuf, 18);
        {
            s32 key = senseBuf[2] & 0xf;
            s32 asc = senseBuf[12];

            if (key == 9 && asc == 5)
                break;                      /* status stays 0x80211009 */
            if (key == 4 && asc == 8) {
                status = 0x802110B1;
                break;
            }
            if (key != 2) {
                status = 0;
                break;
            }
            if (asc != 0x3a && asc != 4) {
                status = 0;
                break;
            }
            /* key 2, ASC 0x3a/0x04: medium still becoming ready. */
            if (sceUmdManMediaPresent() != 0) {
                *(u32 *)((u8 *)drive + 0x10) = 16;
                *(u32 *)((u8 *)drive + 0x0C) = 32;
                sceKernelDelayThread(0xc350);
                continue;
            }
            sceUmdManLPNNegateWakeup();
            *(u32 *)((u8 *)drive + 0x10) = 32;
            status = 0x802110A0;
            *(u32 *)((u8 *)drive + 0x0C) = 16;
            break;
        }
    }

    sceUmdManCancelAlarm(alarmId);
    sceAtaWaitBusBusyIE();
    (void)*(volatile u8 *)0xBD70000E;
    sceAtaDoSoftResetBit();
    if (umdManGetLeptonPowerPending() != 0)
        return status;
    if (umdManSpkLoadIdStorage() != 0)
        return 0xC0212007;
    umdManCacheFwVer(drive);
    umdManSetLeptonPowerPending(1);
    return 0;
}

/*
 * 0xa5a0 - spin up device 0 for a read. Only device 0 is valid. A DVD drive is
 * handled by the monitor thread, so nothing is done and 0 is returned;
 * otherwise the drive is powered on. Returns 0, a power-on status, or
 * 0x80010016 for a bad device.
 */
static s32 umdManSpinUpDrive(s32 device)
{
    if (device != 0)
        return 0x80010016;
    if (sceAtaIsDvdDrive() != 0)
        return 0;
    return umdManPowerOnDrive(0);
}

/*
 * 0x3280 - bring the drive up from cold: set up the ATA bus, wait for the drive
 * to leave BUSY, then start it and scan/select the device, retrying through bus
 * resets within a 5-second budget. On a UMD drive the ID storage is loaded, the
 * firmware version cached and the DVD monitor thread started. Returns 0, or a
 * UMD/ATA error status.
 */
static s32 umdManBringUpDrive(void)
{
    void *drive;
    u32 startTime;
    s32 scanRet;
    s32 selRet;

    if (sceAtaIsUmdDrive() != 0)
        umdManEnableDriveSubIntr26();

    sceAtaAhbIDEResetNegate();
    sceAtaAhbSetupBus();
    if (sceAtaIsUmdDrive() == 0) {
        do {
            sceKernelDelayThread(2000);
        } while ((s8)(*(volatile u8 *)0xBD70000E) < 0);
    } else {
        sceKernelDelayThread(0x493e0);
    }

    sceAtaWaitBusBusy1();
    drive = sceUmdManStart(0);
    if (drive == NULL)
        return 0x8021100B;
    startTime = sceKernelGetSystemTimeLow();

    for (;;) {
        scanRet = sceAtaScanDevice();
        if (scanRet >= 0) {
            selRet = sceAtaSelectDevice(*(s8 *)(*(void **)drive));
            if (selRet >= 0)
                break;
            /* v0x3414: soft-reset and retry scan+select once. */
            sceAtaDoSoftResetBit();
            sceAtaScanDevice();
            selRet = sceAtaSelectDevice(*(s8 *)(*(void **)drive));
            if (selRet < 0)
                return selRet;
            break;
        }
        /* v0x3440: scan failed - reset, wait for !BUSY, honour the 5s budget. */
        sceAtaDoSoftResetBit();
        while ((s8)(*(volatile u8 *)0xBD70000E) < 0)
            sceKernelDelayThread(10);
        sceAtaWaitBusBusy1();
        {
            u32 now = sceKernelGetSystemTimeLow();
            sceAtaAhbIDEResetAssert();
            if ((u32)(now - startTime) > 0x4c4b3f)
                return 0x80211022;
        }
        sceAtaAhbIDEResetNegate();
        sceAtaAhbSetupBus();
    }

    sceAtaSetCreatAtapiCmd((void *)umdManFormatPacket);   /* retail v0x4C54 */

    if (sceAtaIsUmdDrive() != 0 && (sceUmdManGetIntrStateFlag() & 4) == 0) {
        s32 idRet = umdManSpkLoadIdStorage();
        if (idRet != 0)
            return idRet;
        if (umdManQueryMediaPresent() != 0) {
            g_lpnWakeupHold = 1;
            sceKernelDelayThread(10000);
            sceUmdManLPNAssertWakeup();
            sceKernelDelayThread(10000);
            if (umdManWaitDeviceReady(0) != 0)
                sceUmdManMediaPresent();
            g_lpnWakeupHold = 0;
        }
        umdManCacheFwVer(drive);
    }

    g_leptonPowerPending = 1;
    umdManStartDvdThread();
    if (umdManQueryMediaPresent() == 0)
        sceSysregAtaBusClockDisable();
    return 0;
}

/*
 * 0xc900 - read the UMD disc structure (lead-in), parse its geometry into the
 * disc-info context, then run a read command over the first session to confirm
 * the medium. Returns 0, or a UMD/ATA error status.
 */
static s32 umdManLoadDiscLeadIn(void)
{
    void *drive;
    u8 *info;
    u8 cdb[16];
    u8 cdb2[8];
    u8 buf[40];
    SceUID alarmId;
    s32 result;
    s32 lba1315;

    info = (u8 *)sceUmdManGetUmdDiscInfo();
    drive = sceUmdManGetUmdDrive(0);

    memset(cdb, 0, sizeof(cdb));
    cdb[8] = 40;
    memset(buf, 0, sizeof(buf));

    alarmId = sceUmdManSetAlarm(0x1312d00);   /* 20s */

    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            *(u32 *)(drive + 12) = 16;
            *(u32 *)(drive + 16) = 32;
            sceUmdManCancelAlarm(alarmId);
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            return 0x802110a0;
        }
        *(u32 *)(drive + 16) = 16;
        *(u32 *)(drive + 12) = 32;
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            return 0x802110b1;
        }
        result = sceUmdExecReadUMDStructureCmd(drive, cdb, buf);
        if (result != 0) {
            if (result == (s32)0xc0212004)
                continue;
            if (result != (s32)0x8021100f) {
                sceKernelDelayThread(1000);
                continue;
            }
            sceKernelDelayThread(100);
            umdManExecReqSenseIE(drive, drive + 40, 18);
            {
                s32 key = *(u8 *)(drive + 42) & 0xf;
                if (key == 9 && *(u8 *)(drive + 52) == 5) {
                    sceUmdManCancelAlarm(alarmId);
                    sceAtaWaitBusBusyIE();
                    sceAtaDoSoftResetBit();
                    return 0x80210001;
                }
                if (key == 2 && *(u8 *)(drive + 52) == 58) {
                    *(u32 *)(drive + 12) = 16;
                    *(u32 *)(drive + 16) = 32;
                    sceUmdManCancelAlarm(alarmId);
                    sceAtaWaitBusBusyIE();
                    sceAtaDoSoftResetBit();
                    return 0x802110a0;
                }
                if (sceUmdManMediaPresent() != 0) {
                    sceKernelDelayThread(1000);
                    continue;
                }
                *(u32 *)(drive + 12) = 16;
                *(u32 *)(drive + 16) = 32;
                sceUmdManCancelAlarm(alarmId);
                sceAtaWaitBusBusyIE();
                sceAtaDoSoftResetBit();
                return 0x802110a0;
            }
        }
        if ((s8)buf[4] >= 0) {
            sceKernelDelayThread(1000);
            continue;
        }
        break;   /* lead-in valid - parse it */
    }
    sceUmdManCancelAlarm(alarmId);

    info[100] = buf[4] & 0xf;
    info[101] = buf[4] >> 4;
    info[102] = (buf[6] >> 4) & 1;
    info[103] = buf[7];
    info[104] = (buf[6] >> 5) & 3;
    *(u32 *)(info + 108) = (buf[22] << 8) | buf[17];

    memset(cdb2, 0, sizeof(cdb2));
    lba1315 = (buf[13] << 16) | (buf[14] << 8) | buf[15];
    if (info[104] == 0) {
        *(u32 *)(info + 112) = lba1315 - 0x30000;
        *(u32 *)(info + 116) = lba1315 - 0x30000;
        *(u32 *)(info + 120) = lba1315;
        *(u32 *)(info + 124) = lba1315;
        cdb2[6] = 1;
    } else {
        s32 base;
        if (info[102] == 0) {
            base = lba1315;
            cdb2[6] = 2;
        } else {
            base = (buf[17] << 16) | (buf[18] << 8) | buf[19];
            cdb2[6] = 4;
        }
        *(u32 *)(info + 120) = base;
        *(u32 *)(info + 112) = base - 0x30000;
        *(u32 *)(info + 116) = (base - 0x30000) + (lba1315 - ((~base) & 0x00ffffff)) + 1;
        *(u32 *)(info + 124) = lba1315;
    }

    alarmId = sceUmdManSetAlarm(0x1ab3f00);   /* 28s */
    for (;;) {
        if (sceUmdManMediaPresent() == 0) {
            if ((sceUmdManGetIntrStateFlag() & 4) == 0) {
                char *fwVer = (char *)umdManGetDriveFwVerBuf();
                if (strncmp(fwVer, "1.090", 5) == 0 || strncmp(fwVer, "1.020", 5) == 0) {
                    sceKernelDelayThread(0x1e8480);
                    umdManSetLpnWakeupHold(1);
                    sceKernelDelayThread(10000);
                    sceUmdManLPNAssertWakeup();
                    sceKernelDelayThread(10000);
                    umdManSetLpnWakeupHold(0);
                }
            }
            sceUmdManLPNNegateWakeup();
            *(u32 *)(drive + 12) = 16;
            result = 0x802110a0;
            *(u32 *)(drive + 16) = 32;
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            break;
        }
        *(u32 *)(drive + 16) = 16;
        *(u32 *)(drive + 12) = 32;
        if (sceUmdManGetCommandTimerFlag() == 1) {
            sceAtaWaitBusBusyIE();
            sceAtaDoSoftResetBit();
            result = 0x802110b1;
            break;
        }
        result = sceUmdExecAllocateFromReadCmd(drive, cdb2, 2);
        if (result == 0)
            break;
        if (result == (s32)0x8021100f) {
            sceUmdExecReqSenseCmd(drive, drive + 40, 18);
            if ((*(u8 *)(drive + 42) & 0xf) == 9 && *(u8 *)(drive + 52) == 5) {
                result = 0x802110b1;
                break;
            }
        }
        sceKernelDelayThread(1000);
    }
    sceUmdManCancelAlarm(alarmId);
    return result;
}

/*
 * 0xd560 - power-state dispatch worker thread. Pulls queued transitions off
 * g_taskQueue one at a time, bumps its own priority to the task's requested
 * level, invokes the per-task callback (passed as the first word of argp) with
 * the task type, then returns the node to the free pool. An eject/insert task
 * (type 2) additionally reconciles the ATA interrupt-state flags and notifies
 * the host of the resulting drive status. Sleeps on g_taskEvf when idle.
 */
static s32 umdManDispatchThread(SceSize args, void *argp)
{
    s32 (*cbFn)(s32, s32) = *(s32 (**)(s32, s32))argp;
    UmdTaskNode *node;
    s32 intr;
    s32 savedPrio = 0;
    s32 err;

    (void)args;

    for (;;) {
        if (g_taskQueue.busy == 0) {
            s32 ret = sceKernelWaitEventFlag(g_taskEvf, 1, SCE_KERNEL_EW_OR, NULL, NULL);
            if (ret < 0)
                continue;
            if (umdManGetLeptonPowerPending() != 0)
                sceKernelStartThread(g_dispatchThreadId, 0, NULL);
            {
                s32 lockRet = sceKernelLockMutex(g_umdManMutex, 1, NULL);
                s32 doProcess;
                if (lockRet >= 0) {
                    doProcess = 1;
                } else if (lockRet == (s32)0x800201a9 &&
                           (sceUmdManGetIntrStateFlag() & 8) != 0) {
                    doProcess = 1;
                } else {
                    if (umdManGetLeptonPowerPending() != 0)
                        sceKernelTerminateThread(g_dispatchThreadId);
                    continue;
                }
                if (doProcess && umdManGetLeptonPowerPending() != 0)
                    sceKernelTerminateThread(g_dispatchThreadId);
            }
        }

        /* dequeue (0xd5b8) */
        intr = sceKernelCpuSuspendIntr();
        node = g_taskQueue.head;
        if (node == NULL) {
            sceKernelClearEventFlag(g_taskEvf, 0xFFFFFFFE);
            sceKernelUnlockMutex(g_umdManMutex, 1);
            g_taskQueue.busy = 0;
            sceKernelCpuResumeIntr(intr);
            continue;
        }
        if (node->next == NULL)
            g_taskQueue.tail = NULL;
        g_taskQueue.busy = 1;
        g_taskQueue.count--;
        g_taskQueue.head = node->next;
        g_queuedTasks &= ~node->type;
        sceKernelCpuResumeIntr(intr);
        g_taskQueue.current = node;

        /* bump the worker's priority to the task's requested level */
        if ((u32)(node->param - 5) < 118) {
            savedPrio = sceKernelGetThreadCurrentPriority();
            sceKernelChangeThreadPriority(g_taskThreadId, node->param);
        }

        /* run the task callback (0xd634) */
        sceAtaSetIntrFlag(node->type);
        sceAtaClearDriveStat(0, 16);
        cbFn(node->type, g_taskCbArg);
        sceAtaSetDriveStat(0, 16);
        sceAtaSetIntrFlag(0);
        sceKernelTerminateThread(g_dispatchThreadId);

        if ((u32)(node->param - 5) < 118)
            sceKernelChangeThreadPriority(g_taskThreadId, savedPrio);

        /* eject/insert task - reconcile interrupt-state flags (0xd7e0) */
        if (node->type == 2) {
            if ((sceUmdManGetIntrStateFlag() & 0x40) != 0) {
                if (sceAtaIsDvdDrive())
                    umdManInvokeDetectCb();
            }
            if ((sceUmdManGetIntrStateFlag() & 0x80) != 0) {
                sceUmdClearDriveStatus(8);
                err = umdManDispatchInsEject(16, g_pendingEject);
                if (err >= 0) {
                    s32 cached = umdManGetCachedDriveStatus();
                    g_pendingEject = 0;
                    if (cached == 1)
                        umdManSetAtaIntrState(32);
                    sceUmdClearDriveStatus(41);
                    umdManNotifyDriveStatus(18);
                    umdManClearAtaIntrState(128);
                } else {
                    sceUmdClearDriveStatus(48);
                    if (sceUmdManMediaPresent() != 0) {
                        umdManNotifyDriveStatus(8);
                        if (err != (s32)0x80210007)
                            sceUmdSetErrorStatus(0x80210001);
                    } else {
                        sceUmdSetDriveStatus(8);
                    }
                    umdManSetErrorStatus(err);
                    umdManClearAtaIntrState(128);
                }
            }
            if ((sceUmdManGetIntrStateFlag() & 0x20) != 0) {
                err = umdManDispatchInsEject(32, g_discChanged);
                if (err >= 0) {
                    sceUmdClearDriveStatus(9);
                    g_discChanged = 0;
                    umdManNotifyDriveStatus(sceKernelGetCompiledSdkVersion() == 0 ? 34 : 50);
                    sceUmdSetErrorStatus(err);
                    umdManSetErrorStatus(err);
                    umdManClearAtaIntrState(32);
                } else {
                    sceUmdClearDriveStatus(48);
                    if (sceUmdManMediaPresent() != 0) {
                        umdManNotifyDriveStatus(8);
                        sceUmdSetErrorStatus(0x80210001);
                    } else {
                        sceUmdSetDriveStatus(8);
                    }
                    umdManSetErrorStatus(err);
                    umdManClearAtaIntrState(32);
                }
            }
        }

        /* return the node to the pool, re-arm or sleep (0xd69c) */
        if (sceUmdGetSuspendResumeMode() == 1) {
            s32 kick = 0;
            intr = sceKernelCpuSuspendIntr();
            umdManTaskListAppend(&g_taskPool, node);
            g_taskQueue.current = NULL;
            if (g_taskQueue.head == NULL) {
                sceKernelClearEventFlag(g_taskEvf, 0xFFFFFFFE);
                sceKernelUnlockMutex(g_umdManMutex, 1);
                g_taskQueue.busy = 0;
            } else if (node->type == 256 && g_taskQueue.head->type == 2) {
                sceKernelUnlockMutex(g_umdManMutex, 1);
                kick = 1;
            }
            sceKernelCpuResumeIntr(intr);
            if (kick != 0) {
                sceKernelStartThread(g_dispatchThreadId, 0, NULL);
                sceKernelLockMutex(g_umdManMutex, 1, NULL);
                sceKernelTerminateThread(g_dispatchThreadId);
            }
        } else {
            intr = sceKernelCpuSuspendIntr();
            umdManTaskListAppend(&g_taskPool, node);
            g_taskQueue.current = NULL;
            if (g_taskQueue.head == NULL) {
                sceKernelClearEventFlag(g_taskEvf, 0xFFFFFFFE);
                sceKernelUnlockMutex(g_umdManMutex, 1);
                g_taskQueue.busy = 0;
            }
            sceKernelCpuResumeIntr(intr);
        }
    }
    return 0;   /* not reached */
}

/*
 * 0xb830 - full DVD-drive bring-up and disc identification. Powers and selects
 * the drive, loads the ID storage and firmware, reads the lead-in and media-key
 * information, installs/validates the QTGP media keys against the disc, and
 * finally applies the vendor mode page. Returns 0 or a UMD/ATA error status.
 */
static s32 umdManBringUpDvdDrive(s32 device)
{
    void *drive = NULL;
    s32 ret = 0;

    do {
        if (umdManGetLeptonPowerPending() != 0) {
            drive = sceUmdManGetUmdDrive(device);
            if (drive == NULL) { ret = 0x80010016; break; }
            ret = umdManWaitDeviceReady(device);
            if (ret != 0) break;
        } else {
            drive = sceUmdManStart(device);
            if (drive == NULL) { ret = 0x8021100b; break; }
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            sceAtaScanDevice();
            sceAtaSelectDevice((s8)device);
            sceAtaSetCreatAtapiCmd((void *)umdManFormatPacket);   /* retail v0x4C54 */
            *(u8 *)(*(void **)drive) = (u8)device;
            if (umdManSpkLoadIdStorage() != 0) { ret = 0xc0212007; break; }
            umdManSetLeptonPowerPending(1);
            ret = umdManWaitDeviceReady(device);
            if (ret != 0) break;
            umdManCacheFwVer(drive);
        }

        /* 0xb8dc - require a disc */
        if (sceUmdManMediaPresent() == 0) {
            sceUmdManLPNNegateWakeup();
            *(u32 *)(drive + 16) = 32;
            *(u32 *)(drive + 12) = 16;
            ret = 0x802110a0;
            sceAtaWaitBusBusyIE();
            (void)*(volatile u8 *)0xBD70000E;
            sceAtaDoSoftResetBit();
            break;
        }
        *(u32 *)(drive + 16) = 16;
        *(u32 *)(drive + 12) = 32;
        sceAtaWaitBusBusyIE();
        (void)*(volatile u8 *)0xBD70000E;
        sceAtaDoSoftResetBit();
        sceKernelDelayThread(100);
        ret = umdManLoadDiscLeadIn();
        if (ret != 0) break;
        sceKernelDelayThread(100);
        ret = umdManIssueDmaSel3();
        if (ret != 0) break;
        sceKernelDelayThread(100);
        ret = umdManIssueDmaSel4();
        if (ret != 0) break;
        sceKernelDelayThread(100);
        ret = umdManReadMKIRetry(sceUmdManGetUmdDrive(0), 0, 8, 0, 16, 0);
        if (ret != 0) break;
        sceKernelDelayThread(100);
        ret = umdManReadDiscStructure(5);
        if (ret != 0) break;
        sceKernelDelayThread(100);
        ret = umdManIssueDmaSel5();
        if (ret != 0) break;

        /* 0xb9b4 - install or validate the QTGP media keys */
        {
            u32 *bufA = umdManGetCmdDataBufA();
            u32 *bufB = umdManGetCmdDataBufB();
            s32 intr;
            if (g_qtgpInstalled == 0) {
                intr = sceKernelCpuSuspendIntr();
                sceKernelSetQTGP2((char *)bufA);
                sceKernelSetQTGP3((char *)bufB);
                g_qtgpInstalled = 1;
                g_pendingEject = 1;
                g_discChanged = 1;
                sceKernelCpuResumeIntr(intr);
            } else {
                char qtgp3[16];
                sceKernelGetQTGP3(qtgp3);
                if (memcmp(bufB, qtgp3, 16) == 0) {
                    sceKernelSetQTGP2((char *)bufA);
                } else {
                    intr = sceKernelCpuSuspendIntr();
                    if (g_powerState == 1) {
                        sceUmdSetErrorStatus(0x80210007);
                        sceKernelCpuResumeIntr(intr);
                        ret = 0x80210007;
                        break;
                    }
                    sceKernelSetQTGP2((char *)bufA);
                    sceKernelSetQTGP3((char *)bufB);
                    g_discChanged = 1;
                    g_pendingEject = 1;
                    sceKernelCpuResumeIntr(intr);
                }
            }
        }

        /* 0xba34 - re-read the key with the new context, then validate */
        sceKernelDelayThread(100);
        ret = umdManReadMKIRetry(sceUmdManGetUmdDrive(0), 0, 8, 0, 16, 0);
        if (ret != 0) break;
        sceKernelDelayThread(100);
        ret = umdManIssueDmaSel9();
        if (ret != 0) break;
        {
            s32 appType = sceKernelApplicationType();
            s32 discWord = umdManGetDiscInfoWord();
            if (appType == 512 && (discWord & 0x1010) == 0) {
                ret = 0x80211002;
                break;
            }
        }
        sceKernelDelayThread(100);
        ret = umdManWaitMediaLock();
        if (ret != 0) break;
        ret = umdManApplyVendorModePage(drive, (sceKernelApplicationType() == 256) ? 1 : 0);
    } while (0);

    /* 0xbae0 - rewrite the mode page if still dirty, then re-arm the power gate */
    if (g_modePagePending != 0) {
        s32 r = umdManRewriteModePage(drive);
        if (r < 0)
            ret = r;
        else
            g_modePagePending = 0;
    }
    umdManSetLeptonPowerPending(1);
    return ret;
}

/*
 * 0xa640 - activate the drive selected by 'cmd': 176 brings up the DVD drive,
 * 192 activates the UMD drive. 'flag' must be 0. Returns 0x80010016 for a bad
 * flag or command, otherwise the activation status.
 */
static s32 umdManActivateByCmd(s32 cmd, s32 flag)
{
    if (flag != 0)
        return 0x80010016;
    if (cmd == 176)
        return umdManBringUpDvdDrive(0);
    if (cmd == 192)
        return umdManActivateDrive(0);
    return 0x80010016;
}

/*
 * 0xcf2c - initialise the power-state task system: record the per-task callback,
 * create the worker event flag, driver mutex, dispatch worker thread (0xd560)
 * and the SPK DMA-reset thread (0xde8c), build the free node pool, and start the
 * worker. Returns 0, 0x80000103 for a NULL callback, or the first failing
 * create call's error (unwinding anything already created).
 */
static s32 umdManTaskInit(s32 (*cb)(s32, s32), s32 cbArg)
{
    void *threadArg;
    s32 mutexOpt[2];
    SceUID evid;
    SceUID mutexId;
    SceUID thid1;
    SceUID thid2;
    s32 i;

    mutexOpt[0] = 8;
    mutexOpt[1] = 15;
    g_taskThreadPrio = 14;

    if (cb == NULL)
        return 0x80000103;
    threadArg = (void *)cb;
    g_taskCbArg = cbArg;

    evid = sceKernelCreateEventFlag("SceUmdManTask", 513, 0, NULL);
    if (evid < 0)
        return evid;
    g_taskEvf = evid;

    mutexId = sceKernelCreateMutex("SceUmdManTask", 1537, 0, (void *)mutexOpt);
    if (mutexId < 0) {
        sceKernelDeleteEventFlag(g_taskEvf);
        return mutexId;
    }
    g_umdManMutex = mutexId;

    thid1 = sceKernelCreateThread("SceUmdManTask", umdManDispatchThread,
                                  g_taskThreadPrio, 3072, 0x100001, NULL);
    if (thid1 < 0) {
        sceKernelDeleteMutex(g_umdManMutex);
        sceKernelDeleteEventFlag(g_taskEvf);
        return thid1;
    }
    g_taskThreadId = thid1;

    thid2 = sceKernelCreateThread("SceUmdManTaskSPK", umdManDmaResetThread,
                                  g_taskThreadPrio, 3072, 0x100001, NULL);
    if (thid2 < 0) {
        sceKernelDeleteThread(g_taskThreadId);
        sceKernelDeleteMutex(g_umdManMutex);
        sceKernelDeleteEventFlag(g_taskEvf);
        return thid2;
    }
    g_dispatchThreadId = thid2;

    /* build the free node pool */
    for (i = 0; i < 15; i++)
        g_taskNodes[i].next = &g_taskNodes[i + 1];
    g_taskNodes[15].next = NULL;
    g_taskPool.head = &g_taskNodes[0];
    g_taskPool.tail = &g_taskNodes[15];
    g_taskPool.count = 16;

    g_taskQueue.tail = NULL;
    g_taskQueue.busy = 0;
    g_taskQueue.current = NULL;
    g_taskQueue.head = NULL;
    g_queuedTasks = 0;
    g_taskQueue.count = 0;

    sceKernelStartThread(g_taskThreadId, 4, &threadArg);
    return 0;
}

/*
 * 0xaf58 - power/media task handler, invoked by the dispatch worker for each
 * queued task. 'type' selects the operation (power up/down, media detect, drive
 * activation, re-init); 'arg' is the worker's cached callback argument. Records
 * any resulting UMD error status and publishes it before returning.
 */
static s32 umdManProcessTask(s32 type, s32 arg)
{
    SceUID evf = umdManGetDriveStatEvf();
    s32 ret = 0;

    (void)arg;

    if (type == 8) {
        /* worker shutdown: ack via the status event flag and exit */
        sceKernelClearEventFlag(evf, ~4);
        sceKernelSetEventFlag(evf, 4);
        sceKernelExitDeleteThread(0);
        return 0; /* not reached */
    }

    switch (type) {
    case 1: {
        sceUmdSetErrorStatus(0x80210003);
        if (sceUmdManTaskIsInQueue(1) == 0)
            umdManClearAtaIntrState(1);
        if (g_imposeCb != NULL) {
            s32 savedGp;

            __asm__ __volatile__ ("move %0, $gp" : "=r" (savedGp));
            pspSetGp(g_imposeCbGp);
            ((void (*)(s32))g_imposeCb)(1);
            pspSetGp(savedGp);
        }
        break;
    }
    case 2: {
        s32 key;
        s32 notifyArg;

        sceUmdClearDriveStatus(13);
        if (umdManGetActivated() != 0)
            notifyArg = 2;
        else
            notifyArg = (sceKernelApplicationType() == 256) ? 1 : 2;
        umdManNotifyDriveStatus(notifyArg);

        key = sceKernelCpuSuspendIntr();
        if (g_powerState == 0) {
            sceUmdClearDriveStatus(48);
            if (sceUmdManMediaPresent() != 0) {
                umdManNotifyDriveStatus(8);
                sceUmdSetErrorStatus(0x80210001);
            } else {
                sceUmdSetDriveStatus(8);
            }
            sceKernelCpuResumeIntr(key);
        } else {
            sceKernelCpuResumeIntr(key);
            ret = umdManActivateByCmd(192, 0);
            if (ret == 0) {
                umdManSetAtaIntrState(64);
            } else {
                sceUmdClearDriveStatus(48);
                if (sceUmdManMediaPresent() != 0) {
                    umdManNotifyDriveStatus(8);
                    sceUmdSetErrorStatus(0x80210001);
                } else {
                    sceUmdSetDriveStatus(8);
                }
            }
        }
        if (sceUmdManTaskIsInQueue(2) == 0)
            umdManClearAtaIntrState(2);
        break;
    }
    case 4: {
        g_dvdPresentLatch = g_dvdDiscPresent;
        umdManDriveStatusWorker();
        g_dvdDetectDone = 0;
        break;
    }
    case 16: {
        umdManBringUpDrive();
        ret = umdManWaitDeviceReady(0);
        if (sceKernelApplicationType() != 256 && g_dvdDetectDone == 0) {
            umdManRunDvdDetect(0, 0);
            if (g_dvdDiscPresent != 0)
                g_dvdPrevPresent = -1;
        }
        if (sceUmdManTaskIsInQueue(16) == 0)
            umdManClearAtaIntrState(16);
        break;
    }
    case 256: {
        if (umdManGetActivated() == 0) {
            ret = umdManDrivePowerCtrl(1, 0);
            if (ret != 0) {
                sceUmdClearDriveStatus(48);
                umdManNotifyDriveStatus(8);
                break;
            }
        }
        if (g_dvdDetectDone == 0) {
            umdManActivateByCmd(192, 0);
            umdManRunDvdDetect(0, 0);
        }
        if (umdManQueryMediaPresent() != 0) {
            umdManSetAtaIntrState(2);
            umdManDispatchPower(2, -1);
        } else {
            umdManNotifyDriveStatus(1);
            if (g_dvdPresentLatch == 1 && g_imposeCb != NULL) {
                s32 savedGp;

                __asm__ __volatile__ ("move %0, $gp" : "=r" (savedGp));
                pspSetGp(g_imposeCbGp);
                ((void (*)(s32))g_imposeCb)(1);
                pspSetGp(savedGp);
            }
        }
        break;
    }
    case 512: {
        if (umdManGetActivated() == 1)
            ret = umdManDrivePowerCtrl(0, 0);
        sceUmdClearDriveStatus(48);
        g_dvdDetectDone = 0;
        if (sceKernelApplicationType() == 256 && umdManQueryMediaPresent() == 1) {
            sceUmdClearDriveStatus(2);
            umdManNotifyDriveStatus(9);
        } else {
            umdManNotifyDriveStatus(8);
        }
        break;
    }
    case 1024:
        ret = sceUmdManInit(192);
        break;
    default:
        break;
    }

    umdManSetErrorStatus(ret);
    return ret;
}

/*
 * 0xc1b8 - UMD-drive power/media task handler, the counterpart to
 * umdManProcessTask for the UMD (as opposed to DVD) drive. Same task-type
 * dispatch; performs the full UMD spin-up / firmware-fixup chain and records
 * the resulting error status before returning.
 */
static s32 umdManProcessTaskUmd(s32 type, s32 arg)
{
    SceUID evf = umdManGetDriveStatEvf();
    s32 ret = 0;

    (void)arg;

    if (type == 8) {
        sceKernelClearEventFlag(evf, ~4);
        sceKernelSetEventFlag(evf, 4);
        sceKernelExitDeleteThread(0);
        return 0; /* not reached */
    }

    switch (type) {
    case 1: {
        sceUmdSetErrorStatus(0x80210003);
        if (umdManGetActivated() != 0) {
            umdManSpkStart(0);
            sceKernelSetQTGP2((char *)0);
        }
        if (sceUmdManTaskIsInQueue(1) == 0)
            umdManClearAtaIntrState(1);
        break;
    }
    case 2: {
        s32 key;
        s32 notifyArg;

        sceUmdClearDriveStatus(13);
        if (umdManGetActivated() != 0)
            notifyArg = 2;
        else
            notifyArg = (sceKernelApplicationType() == 256) ? 1 : 2;
        umdManNotifyDriveStatus(notifyArg);

        if (umdManGetActivated() == 0) {
            if (sceUmdManTaskIsInQueue(2) == 0)
                umdManClearAtaIntrState(2);
            ret = 0xC0210006;
            break;
        }

        key = sceKernelCpuSuspendIntr();
        if (g_powerState == 0) {
            sceUmdClearDriveStatus(48);
            if (sceUmdManMediaPresent() != 0) {
                umdManNotifyDriveStatus(8);
                sceUmdSetErrorStatus(0x80210001);
            } else {
                sceUmdSetDriveStatus(8);
            }
            sceKernelCpuResumeIntr(key);
        } else {
            sceKernelCpuResumeIntr(key);
            ret = umdManSpinUpDrive(0);
            if (ret != 0) {
                sceUmdClearDriveStatus(48);
                if (sceUmdManMediaPresent() != 0) {
                    umdManNotifyDriveStatus(8);
                    sceUmdSetErrorStatus(0x80210001);
                } else {
                    sceUmdSetDriveStatus(8);
                }
            } else {
                ret = umdManActivateByCmd(176, 0);
                if (ret != 0) {
                    sceUmdClearDriveStatus(48);
                    if (sceUmdManMediaPresent() != 0) {
                        umdManNotifyDriveStatus(8);
                        if (ret != (s32)0x80210007)
                            sceUmdSetErrorStatus(0x80210001);
                    } else {
                        sceUmdSetDriveStatus(8);
                    }
                } else {
                    void *drive = sceUmdManGetUmdDrive(0);

                    ret = umdManDriveFwFixup(252, drive);
                    if (ret != 0) {
                        sceUmdClearDriveStatus(48);
                        if (sceUmdManMediaPresent() != 0) {
                            umdManNotifyDriveStatus(8);
                            sceUmdSetErrorStatus(0x80210001);
                        } else {
                            sceUmdSetDriveStatus(8);
                        }
                        g_driveFixupNeeded = 0;
                    } else {
                        umdManSetAtaIntrState(128);
                        g_driveFixupNeeded = 1;
                    }
                }
            }
        }
        if (sceUmdManTaskIsInQueue(2) == 0)
            umdManClearAtaIntrState(2);
        break;
    }
    case 4:
        ret = umdManDriveStatusWorker();
        break;
    case 16: {
        umdManBringUpDrive();
        ret = sceUmdManTaskIsInQueue(16);
        if (ret != 0)
            break;
        umdManClearAtaIntrState(16);
        break;
    }
    case 256: {
        if (umdManGetActivated() == 0) {
            ret = umdManDrivePowerCtrl(1, 0);
            if (ret != 0) {
                sceUmdClearDriveStatus(48);
                umdManNotifyDriveStatus(8);
                break;
            }
        }
        if (umdManQueryMediaPresent() == 0) {
            umdManNotifyDriveStatus(1);
        } else {
            umdManSetAtaIntrState(2);
            umdManDispatchPower(2, -1);
        }
        break;
    }
    case 512: {
        if (umdManGetActivated() == 1) {
            ret = umdManDrivePowerCtrl(0, 0);
            g_driveFixupNeeded = 0;
        }
        sceUmdClearDriveStatus(48);
        if (sceKernelApplicationType() == 256 && umdManQueryMediaPresent() == 1) {
            sceUmdClearDriveStatus(2);
            umdManNotifyDriveStatus(9);
        } else {
            umdManNotifyDriveStatus(8);
        }
        break;
    }
    case 1024:
        ret = sceUmdManInit(176);
        break;
    default:
        break;
    }

    umdManSetErrorStatus(ret);
    return ret;
}

/* <<< MSFN INSERT POINT >>> */

