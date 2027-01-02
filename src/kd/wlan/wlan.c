/* Copyright (C) The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * uofw/src/kd/wlan/wlan.c
 *
 * sceWlan_Driver - PSP Wi-Fi (802.11b) hardware driver.
 *
 * Owns the Wi-Fi chip: GPIO power sequencing, firmware upload (the firmware
 * image itself lives in the separate wlanfirm module), the GameMode (ad-hoc
 * "GP") send/receive engine, the network-interface glue and the attach/detach
 * lifecycle. Exports sceWlanDrv, sceWlanDrv_lib and sceWlanDrv_driver.
 *
 * NOTE: this file is being reverse-engineered from the 6.60 retail wlan.prx.
 * The bodies below are from-scratch, disassembly-verified reconstructions;
 * the module carries no scaffolding stubs.
 */

#include <common_imp.h>
#include <threadman_kernel.h>
#include <modulemgr_kernel.h>
#include <idstorage.h>
#include <interruptman.h>
#include <lowio_sysreg.h>
#include <syscon.h>
#include <sysmem_kdebug.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <sysmem_utils_kernel.h>
#include <dmacman.h>
#include <net/psp_net_error.h>

SCE_MODULE_INFO("sceWlan_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                                          | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
                                          | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 9);
SCE_SDK_VERSION(SDK_VERSION);

/* Kernel imports not declared in the public uOFW headers. */
extern SceUID sceKernelCreateMbx(const char *name, u32 attr, void *option);
extern int sceKernelSendMbx(SceUID mbxId, void *msg);
extern s32 ThreadManForKernel_B736E9FF(SceUID uid);
extern int sceKernelPollMbx(SceUID mbxId, void **pmsg);
extern int sceKernelCancelReceiveMbx(SceUID mbxId, int *pnum);
extern int sceKernelReceiveMbx(SceUID mbxId, void **pmsg, SceUInt *timeout);
extern int sceKernelTerminateThread(SceUID thid);
extern int sceKernelDeleteMbx(SceUID mbxid);
extern int sceKernelCancelSema(SceUID semaId, int newCount, int *numWaitThreads);
extern int sceKernelNotifyCallback(SceUID cb, int arg2);
extern s64 sceKernelGetSystemTimeWide(void);
extern s32 ThreadManForKernel_7E65B999(SceUID thid);

/*
 * Further imports referenced only by the "SceWlanMac" worker thread (sub_157c).
 * 2D510164 reads the current Wi-Fi hardware-switch position; 2638EF48 requests
 * the WLAN power rail; A48D2592 is the SysclibForKernel memmove used when the
 * RX fast-path relocates a descriptor header. Named by NID (no uOFW module yet).
 */
extern s32 sceSyscon_driver_2D510164(void);
extern s32 sceSyscon_driver_1605847F(void);   /* sceSysconIsLowBattery: nonzero if low */
extern s32 scePower_driver_2638EF48(void);
extern void *SysclibForKernel_A48D2592(void *dst, const void *src, SceSize n);

/*
 * sceNetIfhandle_driver imports (external library, no uOFW module yet; linked
 * against a local stub). Named by NID. 54D1AEA1/C9344A59 unregister the WLAN
 * network interface (sceWlanDevDetach); 16042084/C6D14282/AE81C0CB register,
 * bind and publish it (sceWlanDevAttach). D5AD6DEA returns the device context
 * bound to an interface; F94BAF52/FD8585E1 are invoked from the interface
 * operation handlers.
 */
extern s32 sceNetIfhandle_driver_54D1AEA1(void *iface);
extern s32 sceNetIfhandle_driver_C9344A59(void *iface);
extern s32 sceNetIfhandle_driver_16042084(void *iface);
extern s32 sceNetIfhandle_driver_C6D14282(void *iface, void *ctx);
extern s32 sceNetIfhandle_driver_AE81C0CB(void *iface, void *macAddr,
                                          const char *name, u32 arg);
extern void *sceNetIfhandle_driver_D5AD6DEA(void *iface);
extern s32 sceNetIfhandle_driver_F94BAF52(void *arg, s32 a, u32 b);
extern s32 sceNetIfhandle_driver_FD8585E1(s32 a, s32 b);
extern s32 sceNetIfhandle_driver_263767F6(void *iface, s32 cmd, s32 arg);
extern s32 scePower_driver_8C6BEFD9(void);
extern s32 sceLed_driver_EA24BE03(s32 led, s32 arg1, const void *arg2);
extern void *sceNetIfhandle_driver_15CFE3C0(u32 size);
extern s32 sceNetIfhandle_driver_C28F6FF2(void *iface, void *pkt);
extern s32 sceNetIfhandle_driver_F8825DC4(void *pkt);
/* RX-drain path (sub_41c8): peek the next received frame, copy its payload,
 * release it, or push it back on overflow/allocation failure. */
extern void *sceNetIfhandle_driver_E2F4F1C9(void *iface);
extern void sceNetIfhandle_driver_9A6261EC(void *frame, u32 off, u32 len, void *dst);
extern void sceNetIfhandle_driver_16246B99(void *iface, void *frame);
extern void sceNetIfhandle_driver_F56FAC82(void *frame);

/*
 * uOFW note: value taken from the 6.60 disassembly; no published SCE name.
 * Returned by sceWlanGPRegisterCallback when a GP callback is already set.
 */
#define SCE_WLAN_ERROR_GP_CALLBACK_ALREADY_SET  0x80410D81

/*
 * uOFW note: values taken from the 6.60 disassembly; no published SCE names.
 * Descriptive names chosen from the observed semantics of each return path.
 */
#define SCE_WLAN_ERROR_DEVICE_NOT_READY         0x80410D0C  /* chip powered off / no HW handle */
#define SCE_WLAN_ERROR_NOT_ATTACHED             0x80410D0D  /* no device context */
#define SCE_WLAN_ERROR_NO_ETHER_ADDR            0x80410D0E  /* cached MAC not valid yet */
#define SCE_WLAN_ERROR_ALREADY_ATTACHED         0x80410D0F  /* network interface already registered */
#define SCE_WLAN_ERROR_NOT_IN_GAMEMODE          0x80410D14  /* not in the GameMode-active state */
#define SCE_WLAN_ERROR_IN_GAMEMODE              0x80410D82  /* op needs the non-GameMode state */
#define SCE_WLAN_ERROR_INVALID_ID               0x80410D83  /* id value does not fit the field width */
#define SCE_WLAN_ERROR_ALREADY_CONFIGURED       0x80410D88  /* one-shot parameter already set */
#define SCE_WLAN_ERROR_INVALID_PARAM            0x80410003  /* null out-ptr / out-of-range value */
#define SCE_WLAN_ERROR_WRONG_STATE              0x80410D16  /* device busy in a conflicting mode (flags & 0x3000) */
#define SCE_WLAN_ERROR_NO_MEMORY                0x80410D12  /* packet-buffer pool exhausted */

/*
 * Wi-Fi device context. Field offsets are verified against the 6.60 retail
 * wlan.prx; the gaps (unkNNN) hold fields not yet reversed and will be split
 * out as they are identified.
 */
typedef struct {
    u32 flags;              /* 0x000: bit0x200 = MAC cached, bit0x800 = GameMode */
    u8  unk004[0xB4];       /* 0x004 */
    u8  etherAddr[6];       /* 0x0B8: cached Ethernet/MAC address */
    u8  unk0BE[0xB2];       /* 0x0BE */
    SceUID lock;            /* 0x170: device mutex (binary semaphore) */
    SceUID mbx;             /* 0x174: command mailbox for the worker thread */
    u8  unk178[4];          /* 0x178 */
    SceUID vpl;             /* 0x17C: packet-buffer memory pool (VPL) */
    u8  unk180[4];          /* 0x180 */
    void *hwDev;            /* 0x184: low-level device handle (status word at +0, bit0 = power on;
                               method pointers in a table, e.g. +0xE0) */
    u8  unk188[0x44];       /* 0x188 */
    s32 gpCallback;         /* 0x1CC: GameMode (GP) receive callback UID, 0 if none */
    s32 switchState;        /* 0x1D0: cached WLAN switch position */
} WlanContext;

/*
 * Transfer/command register block embedded in the low-level device object at
 * hwDev+0x0C. Holds the controller semaphore and IRQ event flag followed by the
 * five memory-mapped controller registers (volatile, polled in busy-wait loops).
 */
typedef struct {
    SceUID sema;            /* +0x00: controller access semaphore */
    SceUID evFlag;          /* +0x04: controller IRQ event flag */
    u32    unk08;           /* +0x08: cached register-window base */
    vu32  *cmdReg;          /* +0x0C: command register */
    vu32  *dataReg;         /* +0x10: data FIFO register */
    vu32  *statReg;         /* +0x14: status register */
    vu32  *ctrlReg;         /* +0x18: control register */
    vu32  *intReg;          /* +0x1C: interrupt-enable register */
} WlanHwXfer;

/* Global device-context pointer (retail: single relocated global). */
static WlanContext *g_wlanCtx;

/* 0x313c: system-event handler body (registered as g_wlanSysEvent). */
static s32 wlanSysEvent(s32 eventId, char *eventName, void *param, s32 *result);

/*
 * 0x192a4: latched low-battery state (.bss word). Set by the low-battery query
 * (system event 0x100 -> sceSysconIsLowBattery) and forwarded, by value, as the
 * argument to sub_4d80 on the suspend path.
 */
static s32 g_wlanLowBattery;

/*
 * System-event handler for suspend/resume power management (retail .data
 * 0x19260: the module's sole initialised global). Registered by module_start
 * and torn down by module_stop. name "WlanSysEventHandler", typeMask 0x514502.
 */
static SceSysEventHandler g_wlanSysEvent = {
    .size     = sizeof(SceSysEventHandler),
    .name     = "WlanSysEventHandler",
    .typeMask = 0x514502,
    .handler  = wlanSysEvent,
};

/*
 * 0x192a8: wake-up / retained GameMode host descriptor (40-byte module global,
 * the module's single object at this address). sceWlanSetWakeUp clears it and,
 * when enabling, copies the caller's 40-byte block in and sets ctx flag 0x4000;
 * sub_45c0 re-applies it (byte fields: +4/+5 flags, 32-byte SSID at +6) when the
 * WLAN switch is toggled back on. Retail accesses it word-wise here and byte-wise
 * in sub_45c0, hence the u32 storage with a const u8 * view there.
 */
static u32 g_wakeUpParams[10];

/*
 * Pre-built worker-thread mailbox message for the chip-fault / reset path. Word
 * +0x08 carries the command code, word +0x18 the handler state. It is posted to
 * the device mailbox from the command dispatcher when the chip reports a fault
 * and is shared with the worker thread and module_start (same layout as the
 * stack messages they build).
 */
static u32 g_wlanFaultMsg[8];

/* Rolling 16-bit sequence number stamped into broadcast management frames
 * (retail .data 0x128); wraps 0xFFFF -> 0, with 0xFFFF itself never sent. */
static u16 g_wlanTxSeqNo;

/* Destination template copied into those frames (retail .data 0x18C00): the
 * all-stations broadcast address. */
static const u8 g_wlanBcastAddr[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

/* Rolling notification counter (retail .data 0x130); wraps 0xFF -> 0. */
static u8 g_wlanNotifyCounter;

/* Retail .data 0x4C: option byte latched into the controller-enable command
 * (516) when the switch is turned on. Never written inside this module (set by
 * another component), so it reads as 0 on a stock firmware. */
static u8 g_wlanHwInitFlag;

/* 802.11b supported-rate template (retail .data 0x18C50), in 500 kbit/s units
 * (1, 2, 5.5, 11, 22 Mbit/s); indexed when patching a scan entry's rate byte. */
static const u32 g_wlanRateTemplate[6] = { 0, 2, 4, 0x0B, 0x16, 0x2C };

/* Mailbox message posted to the worker when the WLAN hardware switch toggles
 * (retail .data 0x98): word[2] carries the 0x80000006 command, word[6] the
 * state (3 = switch event pending, low bit marks it already queued). */
static u32 g_wlanSwitchMsg[8];

/* Mailbox message packet driven by the 200 ms maintenance alarm (retail .data
 * 0x104, 9 words up to the next global at 0x128): word[2] carries the
 * 0x80000012 command, word[6] the state (3 = pending, low bit marks it already
 * queued). Parked at ctx+0x1E0 by sub_3448 and posted by sub_402c. */
static u32 g_wlanAlarmMsg[9];

/* Mailbox message packet for the device stop / reset request (retail .data
 * 0xE0): word[2] carries the 0x8000000E command, word[5] the caller argument,
 * word[6] the state (3 = pending, low bit marks it already queued). */
static u32 g_wlanResetMsg[8];

/*
 * 0x192d0: the live GameMode host descriptor the worker thread publishes to the
 * hardware. Flag bytes at +4/+5, 32-byte SSID at +6. Populated by
 * sceWlanSetHostDiscover (which fills it from the caller's block and queues
 * command 1536), read by the worker's host-create path (command 1536), and
 * cleared by the teardown path (command 1537).
 */
static u8 g_wlanActiveHostEntry[40];

/*
 * 0x18d5c: five-word LED pattern block handed to sceLed_driver_EA24BE03 (mode 2)
 * when the worker brings up a GameMode host. Bytes taken from the 6.60 image.
 */
static const u32 g_18d5c[5] = { 0x14, 0x02, 0x96, 0xFFFFFFFF, 0x00 };

/*
 * Forward declaration for the device re-initialisation / power sequence
 * (reverse-engineering in progress). It becomes an internal static once its body
 * is reversed; the command dispatcher below reaches it only on the cmd-514 path.
 */
static s32 wlanHwReinit(void *hwDev);

/*
 * Forward declaration for the chip-variant detection / method-table installer
 * (retail 0xba6c). Address-taken indirectly through the device object by
 * wlanHwRxThread; it installs the chip method table (retail 0x137f0..0x16198).
 */
static s32 wlanHwChipDetect(void *hwDev);

/*
 * Forward declarations for the "SceWlanMac" worker-thread (sub_157c) subtree,
 * reversed bottom-up. Kept non-static (external linkage) while work is in
 * progress so an as-yet-uncalled body does not trip -Werror=unused-function;
 * a final DCE pass restores static once the whole subtree is reachable. Bodies
 * are defined together just before sub_157c.
 */
static void sub_33dc(WlanContext *ctx, s32 arg);
static s32  sub_3514(s16 x);
static s32  sub_8b18(void *p);
static s32  sub_8a18(void *list, void *node);
static s32  sub_8a6c(void *list, void *node);
static void *sub_8ac0(void *list);
static void sub_ae0c(void *dev);
static void sub_adb8(void);
static s32  sub_aec8(void);
static void sub_2afc(void *ctx);
static s32  sub_4548(void);
static void sub_34d4(void *obj);
static void sub_36a8(void *obj);
static void sub_3560(void *obj, void *arg);
static s32  sub_4f50(void *ctx, u32 arg);
static s32  sub_7164(void *ctx, s32 mode);
static s32  sub_3c70(void *ctx);
static void sub_4398(void *iface, void *src, u32 len, s16 v32, s16 v34);
static s32  sub_3e8(void *ctx);
static s32  sub_3d34(const void *regInfo, s32 chan);
static s32  sub_724c(void *ctx, s32 mode);
static s32  sub_1284(void *ctx);
static s32  sub_50f0(void *ctx, s32 cmd, void *a2, void *a3);
static s32  sub_4ebc(SceSize args, void *argp);
static s32  sub_40b0(void *ctx);
static SceUInt sub_402c(void *common);
static void sub_3448(void *common);
static s32  sub_4d80(void *arg);
static s32  sub_4e9c(void **pp);
static s32  sub_4f7c(void *ctx, void *req);
static s32  sub_49d8(void *ctx, s32 mode);
static s32  sub_2b9c(void *ctx, u32 cmd);
static s32  sub_73a0(void *dst, const void *src, u32 size);
static void sub_77b8(void *dst, const void *src, u32 size);
static s32  sub_87e8(void *ctx, void *out, const void *src);
static s32  sub_7c14(void *ctx, void *hdr, const void *req, void *outBase);
static s32  sub_8058(void *ctx, void *out, const void *src);
static s32  sub_8484(void *ctx, void *out, void *src);
static s32  sub_45c0(void *ctx, s32 arg);
/* Forward declaration for the worker thread's interface receive-queue drain. */
static void  sub_41c8(void *ctx);

/* ------------------------------------------------------------------------- */
/* Device-context primitives (small internal helpers, reused widely).        */
/* ------------------------------------------------------------------------- */

/* Acquire the device mutex. */
static s32 wlanLock(WlanContext *ctx)
{
    return sceKernelWaitSema(ctx->lock, 1, NULL);
}

/* Release the device mutex. */
static s32 wlanUnlock(WlanContext *ctx)
{
    return sceKernelSignalSema(ctx->lock, 1);
}

/*
 * Try to allocate a buffer from the packet-buffer pool without blocking.
 * Returns the buffer, or NULL if the pool is exhausted.
 */
static void *wlanTryAllocateBuf(WlanContext *ctx, SceSize size)
{
    void *buf = NULL;

    if (sceKernelTryAllocateVpl(ctx->vpl, size, &buf) < 0)
        return NULL;

    return buf;
}

/*
 * Allocate a buffer from the packet-buffer pool, blocking until one is free.
 * Returns the buffer, or NULL on error.
 */
static void *wlanAllocateBuf(WlanContext *ctx, SceSize size)
{
    void *buf = NULL;

    if (sceKernelAllocateVpl(ctx->vpl, size, &buf, NULL) < 0)
        return NULL;

    return buf;
}

/* Return a pool buffer (defined with the teardown cluster, below). */
static int wlanFreeBuffer(WlanContext *ctx, void *buf);

/* ------------------------------------------------------------------------- */
/* Forward declarations: module entry points and internal helpers.           */
/* ------------------------------------------------------------------------- */

s32 module_start(SceSize args, void *argp);
s32 module_stop(SceSize args, void *argp);
s32 module_reboot_before(SceSize args, void *argp);
void sceWlanDevDetach(void);

/*
 * Low-level device-object constructor (retail 0x8bf0): allocates and wires up
 * the device handle stored at ctx->hwDev.
 */
static void *sub_8bf0(WlanContext *ctx);

/*
 * MAC worker-thread entry (retail 0x157c) and the Wi-Fi hardware-switch syscon
 * callback (retail 0x29dc). Both are address-taken by the start-up path.
 */
static s32  sub_157c(SceSize args, void *argp);
static void sub_29dc(s32 enable, void *argp);
static SceUInt sub_4cf0(void *common);

/*
 * Create the driver's private memory pool (retail 0x8b24): a single kernel VPL
 * named "SceWlanDrvHeap" in partition 1. Every runtime allocation - the device
 * context and the packet-buffer pools - is carved from it. Returns the VPL id.
 */
static SceUID wlanCreateHeap(SceSize size)
{
    return sceKernelCreateVpl("SceWlanDrvHeap", 1, 1, size, NULL);
}

/*
 * Reset a two-word intrusive list head {head, tail} to empty (retail 0x8a00).
 */
static s32 wlanListInit(void *list)
{
    ((u32 *)list)[1] = 0;
    ((u32 *)list)[0] = 0;
    return 0;
}

/*
 * Device bring-up (retail 0x610): load the default 802.11 MAC parameters into
 * the context, construct the low-level device object (sub_8bf0) and arm the
 * Wi-Fi hardware-switch callback. Returns 0, or -1 if the device object could
 * not be created.
 */
static s32 wlanInitDevice(WlanContext *ctx)
{
    void *hwDev;

    *(u8  *)((u8 *)ctx + 0xCC) = 4;
    *(u32 *)((u8 *)ctx + 0xA0) = 6;
    *(u32 *)((u8 *)ctx + 0xA8) = 2;
    *(u16 *)((u8 *)ctx + 0xB0) = 16;
    *(u32 *)((u8 *)ctx + 0xC0) = 99;
    *(u16 *)((u8 *)ctx + 0xCA) = 2346;
    *(u32 *)((u8 *)ctx + 0xC4) = 1;
    *(u16 *)((u8 *)ctx + 0xCE) = 3;
    *(u16 *)((u8 *)ctx + 0xD0) = 100;
    *(u32 *)((u8 *)ctx + 0xA4) = 1;
    *(u32 *)((u8 *)ctx + 0xAC) = 0;
    *(u16 *)((u8 *)ctx + 0xC8) = 2346;
    *(u16 *)((u8 *)ctx + 0xD2) = 0;
    *(u32 *)((u8 *)ctx + 0xDC) = 0;

    hwDev = sub_8bf0(ctx);
    if (hwDev == NULL)
        return -1;

    sceSysconSetWlanSwitchCallback(sub_29dc, ctx);
    ctx->hwDev = hwDev;
    return 0;
}

/*
 * Create and start the "SceWlanMac" command/worker thread (retail 0x1204). The
 * thread id is cached at ctx+0x168 and the context pointer is handed to the new
 * thread as its 4-byte argument. Returns 0 on success, -1 otherwise.
 */
static s32 wlanStartMacThread(WlanContext *ctx)
{
    WlanContext *argp = ctx;

    *(SceUID *)((u8 *)ctx + 0x168) =
        sceKernelCreateThread("SceWlanMac", sub_157c, 39, 3072, 0x100001, NULL);
    if (*(SceUID *)((u8 *)ctx + 0x168) < 0)
        return -1;

    return sceKernelStartThread(*(SceUID *)((u8 *)ctx + 0x168), 4, &argp) == 0
               ? 0 : -1;
}

/*
 * module_start (retail 0x00b8): bring the Wi-Fi driver up.
 *
 * On a development unit (DIP switch 15 set) with the Deci2p WLAN debug driver
 * resident, the hardware is owned elsewhere and we stay non-resident. Otherwise
 * the private heap is created, the ~500-byte device context is allocated from
 * it and zeroed, the device mutex / command mailbox / packet pools are set up,
 * the stored region code is read from ID Storage leaf 0x45, and finally the
 * device is brought up, the MAC worker started and the suspend/resume handler
 * registered. Returns 0 (resident) on success, 1 (non-resident) otherwise.
 */
s32 module_start(SceSize args, void *argp)
{
    s32 oldK1 = pspShiftK1();
    s32 ret = 0;
    SceUID vplId;
    WlanContext *ctx;
    u8 *desc;
    u8 *block;
    u8 *slot;
    s32 region = 0;
    s32 i;
    u8 idBuf[4];

    (void)args; (void)argp;

    if (sceKernelDipsw(15) != 0
            && sceKernelSearchModuleByName("sceWlanDeci2p_Driver") >= 0) {
        ret = 1;
        goto out;
    }

    if (g_wlanCtx != NULL) {
        ret = 1;
        goto out;
    }

    vplId = wlanCreateHeap(0xE800);
    if (vplId < 0) {
        ret = 1;
        goto out;
    }

    ctx = NULL;
    if (sceKernelAllocateVpl(vplId, 504, (void **)&ctx, NULL) < 0)
        ctx = NULL;
    if (ctx == NULL) {
        ret = 1;
        goto out;
    }
    memset(ctx, 0, 504);

    *(u32 *)((u8 *)ctx + 0x1D4) = 0x10000;
    ctx->vpl  = vplId;
    ctx->lock = sceKernelCreateSema("SceWlanMacIfLock", 0x101, 1, 1, NULL);
    ctx->mbx  = sceKernelCreateMbx("SceWlanMac", 1, NULL);

    wlanListInit((u8 *)ctx + 0x1B4);
    wlanListInit((u8 *)ctx + 0x1BC);

    /*
     * Frame-buffer pool: 20 fixed-size (1540-byte) data blocks, each fronted by
     * a 20-byte descriptor. The descriptors form a circular free list and point
     * at their data block through descriptor+0x10.
     */
    desc = wlanAllocateBuf(ctx, 20 * 1540 + 400);
    *(void **)((u8 *)ctx + 0x13C) = desc;
    memset(desc, 0, 20 * 1540 + 400);

    block = desc + 400;
    for (i = 0; i < 20; i++) {
        *(void **)(desc + 0x10) = block;
        *(u32 *)(desc + 0x00)   = 0;
        *(void **)(desc + 0x04) = desc + 20;
        block += 1540;
        desc += 20;
    }
    *(void **)((desc - 20) + 0x04) = *(void **)((u8 *)ctx + 0x13C);

    *(u32 *)((u8 *)ctx + 0x134)   = 1540;
    *(u32 *)((u8 *)ctx + 0x138)   = 20;
    *(void **)((u8 *)ctx + 0x140) = *(void **)((u8 *)ctx + 0x13C);

    *(void **)((u8 *)ctx + 0x1C4) = wlanAllocateBuf(ctx, 2362);

    /* Command-slot pool: 24 eight-byte slots in a circular free list. */
    slot = wlanAllocateBuf(ctx, 24 * 8 + 8);
    *(void **)((u8 *)ctx + 0x154) = slot;
    for (i = 0; i < 24; i++) {
        *(void **)(slot + 4) = slot + 8;
        *(u16 *)(slot + 0)   = 0;
        *(u16 *)(slot + 2)   = 0;
        slot += 8;
    }
    *(u16 *)(slot + 0)   = 0;
    *(void **)(slot + 4) = *(void **)((u8 *)ctx + 0x154);
    *(u16 *)(slot + 2)   = 0;

    *(u32 *)((u8 *)ctx + 0x1F0) = 50;
    *(u32 *)((u8 *)ctx + 0x1E8) = 8;
    *(u32 *)((u8 *)ctx + 0x1EC) = 15;
    *(u16 *)*(void **)((u8 *)ctx + 0x154) |= 2;
    *(void **)((u8 *)ctx + 0x158) = *(void **)((u8 *)ctx + 0x154);

    /*
     * Region/calibration code from ID Storage leaf 0x45: word 0 (top nibble ->
     * ctx+0x1D8), region byte at offset 3, and, when that is 1, the sub-region
     * byte at offset 4. A top nibble of 0x1000 with no stored region defaults to
     * region 1 / sub-region 2.
     */
    if (sceIdStorageLookup(0x45, 0, &idBuf[0], 2) < 0)
        *(u16 *)((u8 *)ctx + 0x1D8) = 0;
    else
        *(u16 *)((u8 *)ctx + 0x1D8) = *(u16 *)&idBuf[0] & 0xF000;

    if (sceIdStorageLookup(0x45, 3, &idBuf[2], 1) >= 0 && (region = idBuf[2]) == 1
            && sceIdStorageLookup(0x45, 4, &idBuf[2], 1) >= 0) {
        *((u8 *)ctx + 0x1DA) = region;
        *((u8 *)ctx + 0x1DB) = idBuf[2];
    } else {
        *((u8 *)ctx + 0x1DA) = 0;
    }

    if (*(u16 *)((u8 *)ctx + 0x1D8) == 0x1000 && *((u8 *)ctx + 0x1DA) != 1) {
        *((u8 *)ctx + 0x1DA) = 1;
        *((u8 *)ctx + 0x1DB) = 2;
    }

    wlanInitDevice(ctx);
    wlanStartMacThread(ctx);
    sceKernelRegisterSysEventHandler(&g_wlanSysEvent);
    g_wlanCtx = ctx;

out:
    pspSetK1(oldK1);
    return ret;
}

/* Network-interface operation handlers installed by sceWlanDevAttach.       */
static void sub_9fc(void *iface);
static void sub_b08(void *iface);
static void sub_3fb4(void *iface);
static s32 sub_8bd4(void *ctx);
static s32 sub_be4(void *iface, s32 cmd, void *arg, void *arg4);

/*
 * HW command-buffer builder subtree: the callees of sub_13c1c (retail
 * 0xd214..0x11830) plus the ring helpers 0x35e8/0x3644/0x8b70.  Reversed
 * bottom-up; see wlan-re-refs/DECODE-13c1c.md.  Kept non-static while WIP so
 * unused leaves do not trip -Werror=unused-function before their callers land;
 * a final commit restores static once sub_13c1c references them all.
 */
static void *sub_8b70(void *ctx, SceSize size);
static s32 sub_35e8(void *arg);
static void sub_3644(void *arg);
static s32 sub_10034(void *hwDev);
static s32 sub_109ec(void *hwDev);
static s32 sub_10810(void *hwDev);
static s32 sub_10ba0(void *hwDev);
static s32 sub_10ab8(void *hwDev, s32 chan);
static s32 sub_f550(void *hwDev, s32 mode);
static s32 sub_fa1c(void *hwDev, const u8 *src, s32 val);
static s32 sub_fc5c(void *hwDev, const u8 *src, s32 val);
static s32 sub_10c5c(void *hwDev, s32 p1, s32 p2, s32 p3);
static s32 sub_10d68(void *hwDev, s32 p1, s32 p2, s32 p3);
static s32 sub_10e64(void *hwDev, s32 p1, s32 p2);
static s32 sub_10f54(void *hwDev, s32 p1, s32 p2);
static s32 sub_1139c(void *hwDev, s32 p1, const u8 *src);
static s32 sub_114d8(void *hwDev, s32 p1, const u8 *src);
static s32 sub_1160c(void *hwDev, s32 p1, s32 p2);
static s32 sub_11720(void *hwDev, s32 p1, s32 p2);
static s32 sub_11830(void *hwDev, s32 p1, s32 p2);
static s32 sub_108e8(void *hwDev, s32 p1, s32 p2);
static s32 sub_f8b4(void *hwDev, u32 w, const u8 *src, s32 v3, s32 v4, s32 v5);
static s32 sub_fb30(void *hwDev, const u8 *src, s32 p2, s32 p3);
static s32 sub_10100(void *hwDev, s32 p1, s32 p2, u32 p3);
static s32 sub_10254(void *hwDev, s32 p1, s32 p2, u32 p3);
static s32 sub_103a8(void *hwDev, s32 p1, s32 p2, u32 p3);
static s32 sub_104fc(void *hwDev, s32 p1, s32 p2, s32 len, const u8 *src);
static s32 sub_111f4(void *hwDev, s32 p1, const u8 *src);
static s32 sub_11064(void *hwDev, s32 p1, const u8 *src);
static s32 sub_e0a0(void *hwDev, s32 p1, s32 p2, s32 p3);
static s32 sub_e298(void *hwDev, s32 p1, s32 p2);
static s32 sub_d578(void *hwDev, const u8 *arg);
static s32 sub_d844(void *hwDev, const u8 *arg);
static s32 sub_fd74(void *hwDev, const u8 *arg, u32 p2, u32 p3, const u8 *p4);
static s32 sub_ecec(void *hwDev, u32 p1, const u8 *arg);
static s32 sub_f0a0(void *hwDev, u32 p1, s32 p2, s32 p3);
static s32 sub_e9f8(void *hwDev, s32 p1, const u8 *arg);
static s32 sub_d214(void *hwDev, s32 p1, const u8 *arg);
static s32 sub_dac4(void *hwDev, s32 p1, const u8 *arg);
static s32 sub_f640(void *hwDev, const u8 *p1);
static s32 sub_f760(void *hwDev, s32 mode, s32 p2);
static s32 sub_10648(void *hwDev, s32 p1);
static s32 sub_e510(void *hwDev, s32 cmd, const u8 *payload);

/*
 * Attach the WLAN device to the sceNetIfhandle network-interface layer.
 *
 * Requires a device context whose chip is powered on (hwDev[0] bit0), whose
 * cached MAC is valid (flags bit 0x200) and that has no interface registered
 * yet (ctx+0x188 == 0). The interface object embedded at ctx+0x188 is created
 * (16042084), bound to the context (C6D14282) and published under the name
 * "wlan" with the cached MAC and the 0x20000 attribute word (AE81C0CB), after
 * installing the four operation handlers at ctx+0x190..0x19C. On any error
 * path the partially built interface is torn down with sceWlanDevDetach and the
 * SCE status is returned. The receive thread, when present (ctx+0x16C > 0), is
 * raised to priority 39 first.
 */
s32 sceWlanDevAttach(void)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret = SCE_WLAN_ERROR_NOT_ATTACHED;

    if (ctx != NULL) {
        void *hwDev;

        if (*(s32 *)((u8 *)ctx + 0x16C) > 0)
            sceKernelChangeThreadPriority(*(SceUID *)((u8 *)ctx + 0x16C), 39);

        hwDev = ctx->hwDev;
        if (hwDev != NULL && (*(u32 *)hwDev & 1) != 0) {
            if ((ctx->flags & 0x200) == 0) {
                ret = SCE_WLAN_ERROR_NO_ETHER_ADDR;
            } else if (*(u32 *)((u8 *)ctx + 0x188) != 0) {
                ret = SCE_WLAN_ERROR_ALREADY_ATTACHED;
            } else {
                void *iface = (u8 *)ctx + 0x188;

                if (sceNetIfhandle_driver_16042084(iface) < 0) {
                    ret = SCE_WLAN_ERROR_NOT_ATTACHED;
                } else {
                    u32 macAddr[2];

                    sceNetIfhandle_driver_C6D14282(iface, ctx);
                    macAddr[0] = *(u32 *)((u8 *)ctx + 0xB8);
                    *(u16 *)((u8 *)macAddr + 4) = *(u16 *)((u8 *)ctx + 0xBC);

                    *(void **)((u8 *)ctx + 0x190) = (void *)sub_9fc;
                    *(void **)((u8 *)ctx + 0x194) = (void *)sub_b08;
                    *(void **)((u8 *)ctx + 0x198) = (void *)sub_3fb4;
                    *(void **)((u8 *)ctx + 0x19C) = (void *)sub_be4;

                    ret = sceNetIfhandle_driver_AE81C0CB(iface, macAddr,
                                                         "wlan", 0x20000);
                }
            }
        } else {
            ret = (*(s32 *)((u8 *)ctx + 0x1D0) != 1)
                    ? SCE_WLAN_ERROR_DEVICE_NOT_READY
                    : SCE_WLAN_ERROR_NO_ETHER_ADDR;
        }
    }

    if (ret < 0 && ret != (s32)SCE_WLAN_ERROR_ALREADY_ATTACHED)
        sceWlanDevDetach();

    pspSetK1(oldK1);
    return ret;
}

/*
 * Tear down the WLAN network interface. When a device context exists, the
 * network-interface object embedded at ctx+0x188 is unregistered and its first
 * word cleared. No status is reported.
 */
void sceWlanDevDetach(void)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();

    if (ctx != NULL) {
        void *iface = (u8 *)ctx + 0x188;

        sceNetIfhandle_driver_54D1AEA1(iface);
        sceNetIfhandle_driver_C9344A59(iface);
        *(u32 *)iface = 0;
    }

    pspSetK1(oldK1);
}

/*
 * Return the chip's MAC address from the cached copy in the device context.
 * Requires the device to be powered on and the address to have been fetched
 * (flags bit 0x200). Does not touch the hardware.
 */
s32 sceWlanDevGetMacAddr(u8 *addr)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret = 0;

    if (addr == NULL || !pspK1PtrOk(addr)) {
        pspSetK1(oldK1);
        return SCE_NET_WLAN_ERROR_INVALID_ARG;
    }

    if (ctx == NULL)
        ret = SCE_WLAN_ERROR_NOT_ATTACHED;
    else if (ctx->hwDev == NULL || (*(u32 *)ctx->hwDev & 1) == 0)
        ret = SCE_WLAN_ERROR_DEVICE_NOT_READY;
    else if ((ctx->flags & 0x200) == 0)
        ret = SCE_WLAN_ERROR_NO_ETHER_ADDR;
    else {
        addr[0] = ctx->etherAddr[0];
        addr[1] = ctx->etherAddr[1];
        addr[2] = ctx->etherAddr[2];
        addr[3] = ctx->etherAddr[3];
        addr[4] = ctx->etherAddr[4];
        addr[5] = ctx->etherAddr[5];
    }

    pspSetK1(oldK1);
    return ret;
}

/*
 * Return the chip's MAC address read fresh from ID Storage (leaf 0x44).
 * On failure the caller's buffer is cleared.
 */
s32 sceWlanGetEtherAddr(u8 *addr)
{
    u8 buf[6];
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1StaBufOk(addr, 8)) {
        pspSetK1(oldK1);
        return SCE_NET_WLAN_ERROR_INVALID_ARG;
    }

    ret = sceIdStorageLookup(0x44, 0, buf, sizeof buf);
    if (ret != 0) {
        addr[0] = addr[1] = addr[2] = addr[3] = addr[4] = addr[5] = 0;
        pspSetK1(oldK1);
        return ret;
    }

    addr[0] = buf[0];
    addr[1] = buf[1];
    addr[2] = buf[2];
    addr[3] = buf[3];
    addr[4] = buf[4];
    addr[5] = buf[5];

    pspSetK1(oldK1);
    return 0;
}

/*
 * Configure the Wi-Fi wake-up parameters used when resuming from standby.
 * The 40-byte parameter block is always cleared first; when enabling, the
 * caller's block is copied in and the "wake-up armed" flag (ctx bit 0x4000)
 * is set. Rejects reconfiguration while the device is in a conflicting mode
 * (flags & 0x3000). Returns the updated context flags on success.
 */
s32 sceWlanSetWakeUp(s32 enable, const void *params)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    const u32 *src;
    s32 i;

    if (!pspK1StaBufOk(params, sizeof g_wakeUpParams)) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    for (i = 0; i < 10; i++)
        g_wakeUpParams[i] = 0;

    if (enable == 0) {
        ctx->flags &= ~0x4000;
        pspSetK1(oldK1);
        return ctx->flags;
    }

    if ((ctx->flags & 0x3000) != 0) {
        ctx->flags &= ~0x4000;
        pspSetK1(oldK1);
        return SCE_WLAN_ERROR_WRONG_STATE;
    }

    src = (const u32 *)params;
    for (i = 0; i < 10; i++)
        g_wakeUpParams[i] = src[i];
    ctx->flags |= 0x4000;

    pspSetK1(oldK1);
    return ctx->flags;
}

/*
 * Configure the Wi-Fi host-discover parameters. Like sceWlanSetWakeUp, the
 * 40-byte parameter block is cleared first and, when enabling, the caller's
 * block is copied in and ctx flags bit 0x10000 is set (rejected while the
 * device is in a conflicting mode, flags & 0x3000). In both the enable and
 * disable cases a 36-byte command packet is then queued to the worker
 * thread's mailbox. Returns 0 on success.
 */
s32 sceWlanSetHostDiscover(s32 enable, const void *params)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    u8 *msg;
    s32 i;

    if (!pspK1StaBufOk(params, sizeof g_wlanActiveHostEntry)) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    for (i = 0; i < 10; i++)
        ((u32 *)g_wlanActiveHostEntry)[i] = 0;

    if (enable != 0) {
        if ((ctx->flags & 0x3000) != 0) {
            ctx->flags &= ~0x10000;
            pspSetK1(oldK1);
            return SCE_WLAN_ERROR_WRONG_STATE;
        }

        for (i = 0; i < 10; i++)
            ((u32 *)g_wlanActiveHostEntry)[i] = ((const u32 *)params)[i];
        ctx->flags |= 0x10000;
    } else {
        ctx->flags &= ~0x10000;
    }

    msg = wlanTryAllocateBuf(ctx, 36);
    if (msg == NULL) {
        pspSetK1(oldK1);
        return SCE_WLAN_ERROR_NO_MEMORY;
    }

    *(u32 *)(msg + 8) = 1536;
    *(u32 *)(msg + 24) = 0;
    sceKernelSendMbx(ctx->mbx, msg);

    pspSetK1(oldK1);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Hardware command dispatch + GPIO power engine (internal; inferred names).   */
/* ------------------------------------------------------------------------- */

/*
 * Issue an 8-byte command (two 32-bit words) to the chip over the MMIO command
 * FIFO, with the controller handshake and IRQ event-flag synchronisation
 * (inferred name; retail 0xa238). Returns 0 on success, -1 on a controller
 * timeout or error.
 */
static s32 wlanHwSendCmd(WlanHwXfer *x, const u32 *data)
{
    u32 status;
    u32 out;
    SceUInt t;
    s32 i;

    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    *x->ctrlReg |= 0x100;
    pspSync();
    for (i = 0; (*x->statReg & 0x1000) == 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    *x->cmdReg = 0x9007;
    pspSync();

    if ((*x->statReg & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &out, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    *x->dataReg = data[0];
    pspSync();

    if ((*x->statReg & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &out, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    *x->dataReg = data[1];
    pspSync();

    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &out, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }

    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;
    return 0;
}

/*
 * Wait on the controller IRQ event flag for a receive-path status transition
 * (retail 0xafc4). Returns 0 at once when the status register already shows the
 * ready pattern (bits 1 and 3 set); otherwise waits up to `ms` milliseconds for
 * event-flag bits 0x18, then clears bit 3. Reports -3 when the IRQ error bit
 * (0x10) latched during the wait, -1 on a wait release, and 0 otherwise.
 */
s32 sub_afc4(void *hwDev, u32 ms)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 outbits;
    SceUInt timeout = ms * 1000;
    SceUInt *toPtr = (timeout != 0) ? &timeout : NULL;
    u32 status = *x->statReg;
    s32 r;

    if ((status & 0xA) == 0xA)
        return 0;
    r = sceKernelWaitEventFlag(x->evFlag, 24, SCE_KERNEL_EW_OR, &outbits, toPtr);
    sceKernelClearEventFlag(x->evFlag, ~8u);
    if ((outbits & 0x10) != 0)
        return -3;
    if (r == (s32)SCE_ERROR_KERNEL_WAIT_STATUS_RELEASED)
        return -1;
    return 0;
}

/*
 * Wait on the controller IRQ event flag for a transmit-path status transition
 * (retail 0xb06c). Skips the wait when the status register's busy bit (0x2000)
 * is set; otherwise waits up to `ms` milliseconds for event-flag bits 0x11 and
 * clears bit 0. Returns -3 if the IRQ error bit (0x10) latched, -1 on a wait
 * timeout, and finally -1 or 0 depending on the status error bit (0x100).
 */
s32 sub_b06c(void *hwDev, u32 ms)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 outbits;
    SceUInt timeout = ms * 1000;
    SceUInt *toPtr = (timeout != 0) ? &timeout : NULL;
    u32 status = *x->statReg;
    s32 r;

    if ((status & 0x2000) == 0) {
        r = sceKernelWaitEventFlag(x->evFlag, 17, SCE_KERNEL_EW_OR, &outbits, toPtr);
        sceKernelClearEventFlag(x->evFlag, ~1u);
        if ((outbits & 0x10) != 0)
            return -3;
        if (r == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
    }
    return (status & 0x100) ? -1 : 0;
}

/*
 * Drive the chip GPIO-power control line down (inferred name; retail 0xb290).
 * When armed
 * (keep != 0) and the context id field selects the slow rail, wait a second for
 * it to settle; then send GPIO command 17 and set hwDev flags2 bit 0x20.
 * Returns 0, or -1 if the chip is not powered.
 */
static s32 wlanGpioPowerDown(void *hwDev, s32 keep)
{
    u8 *d = (u8 *)hwDev;
    u32 cmd[2];

    if ((*(u32 *)d & 1) == 0)
        return -1;

    if (keep != 0) {
        WlanContext *ctx = *(WlanContext **)(d + 0xFC);
        if (*(s32 *)((u8 *)ctx + 0x1D4) == 0x10000)
            sceKernelDelayThread(1000000);
    }

    cmd[0] = 0;
    cmd[1] = 0;
    ((u8 *)cmd)[0] = 17;
    wlanHwSendCmd((WlanHwXfer *)(d + 0x0C), cmd);

    *(u32 *)(d + 8) |= 0x20;
    return 0;
}

/*
 * Drive the chip GPIO-power control line up (inferred name; retail 0xb324).
 * Only while powered:
 * send GPIO command 18, wait half a second, then clear hwDev flags2 bit 0x20.
 * Returns 0 while powered, -1 otherwise.
 */
static s32 wlanGpioPowerUp(void *hwDev)
{
    u8 *d = (u8 *)hwDev;
    u32 cmd[2];
    s32 ret = -1;

    cmd[0] = 0;
    cmd[1] = 0;
    ((u8 *)cmd)[0] = 18;

    if ((*(u32 *)d & 1) != 0) {
        wlanHwSendCmd((WlanHwXfer *)(d + 0x0C), cmd);
        sceKernelDelayThread(500000);
        *(u32 *)(d + 8) &= ~0x20u;
        ret = 0;
    }
    return ret;
}

/*
 * Central hardware-command dispatcher (inferred name). Gates on the chip power
 * bit, services a few commands locally and otherwise forwards to the device
 * command method at hwDev+0xD0, mapping its small negative status codes (-1..-7)
 * to the driver error space via the retail jump table at 0x19060.
 */
static s32 wlanHwDispatch(void *hwDev, u32 cmd, void *out)
{
    u8 *d = (u8 *)hwDev;
    s32 (*method)(void *, u32, void *);
    s32 r;

    if ((*(u32 *)d & 1) == 0)
        return SCE_WLAN_ERROR_DEVICE_NOT_READY;

    if (cmd == 514) {
        if (*(s32 *)out == 1) {
            r = wlanHwReinit(hwDev);
            if (r == -1)
                return SCE_WLAN_ERROR_NOT_ATTACHED;
            if (r == 0)
                return 0;
            return SCE_WLAN_ERROR_NOT_ATTACHED;
        }
        /* *out != 1: fall through to the device method */
    } else if (cmd == 0x80000002) {
        sceKernelSignalSema(*(SceUID *)(d + 0x0C), 1);
    } else if (cmd == 513) {
        *(u16 *)out             = *(u16 *)(d + 0x78);
        *(u16 *)((u8 *)out + 2) = *(u16 *)(d + 0x7A);
        *(u16 *)((u8 *)out + 4) = *(u16 *)(d + 0x7C);
    }

    method = *(s32 (**)(void *, u32, void *))(d + 0xD0);
    if (method == NULL)
        return SCE_WLAN_ERROR_NO_ETHER_ADDR;

    r = method(hwDev, cmd, out);
    if ((u32)(r + 7) >= 8)
        return SCE_WLAN_ERROR_NOT_ATTACHED;

    switch (r) {
    case 0:
        return 0;
    case -1:
    case -4:
        return SCE_WLAN_ERROR_NOT_ATTACHED;
    case -2:
        return (s32)0x80410D04;   /* HW method status -2; no published SCE name */
    case -3:
        return (s32)0x80410D11;   /* HW method status -3; no published SCE name */
    case -5: {
        /* Chip fault: flag the fault state and, the first time, post the reset
         * message to the worker mailbox. */
        WlanContext *ctx = *(WlanContext **)(d + 0xFC);
        u32 state = g_wlanFaultMsg[6];

        g_wlanFaultMsg[2] = 0xC0000000;
        if ((state & 1) == 0) {
            g_wlanFaultMsg[6] = 3;
            sceKernelSendMbx(ctx->mbx, g_wlanFaultMsg);
        }
        return SCE_WLAN_ERROR_DEVICE_NOT_READY;
    }
    case -6:
        return (s32)0x80410D84;   /* HW method status -6; no published SCE name */
    case -7:
        return (s32)0x80410D85;   /* HW method status -7; no published SCE name */
    }
    return SCE_WLAN_ERROR_NOT_ATTACHED;
}

/*
 * Set a Wi-Fi chip GPIO pin (0..7) to a value. Powers the GPIO rail up around
 * the access when it is not already held up (flags bit 0x80), issues the "GPIO
 * configure" command (518) and the "GPIO write" command (520), and returns the
 * write command's status.
 */
s32 sceWlanDevSetGPIO(s32 pin, s32 value)
{
    s32 ret = (s32)0x800001FE;
    s32 oldK1 = pspShiftK1();

    if ((u32)pin < 8) {
        WlanContext *ctx = g_wlanCtx;
        u32 cfg[2];
        u32 wr[2];

        if ((ctx->flags & 0x80) == 0)
            wlanGpioPowerUp(ctx->hwDev);

        cfg[0] = (u32)pin;
        cfg[1] = 1;
        wlanHwDispatch(ctx->hwDev, 518, cfg);

        wr[0] = (u32)pin;
        wr[1] = (value == 1);
        ret = wlanHwDispatch(ctx->hwDev, 520, wr);

        if ((ctx->flags & 0x80) == 0)
            wlanGpioPowerDown(ctx->hwDev, 1);
    }

    pspSetK1(oldK1);
    return ret;
}

/*
 * Read the state of a Wi-Fi chip GPIO pin (0..7). Powers the GPIO rail up around
 * the access when needed, issues the "GPIO read" command (521) and, on success,
 * returns 1 when the pin reads high, 0 otherwise. Returns -1 on an invalid pin
 * or a dispatch error.
 */
s32 sceWlanDevGetStateGPIO(s32 pin)
{
    s32 ret = -1;
    s32 oldK1 = pspShiftK1();

    if ((u32)pin < 8) {
        WlanContext *ctx = g_wlanCtx;
        u32 b[2];

        b[0] = (u32)pin;

        if ((ctx->flags & 0x80) == 0)
            wlanGpioPowerUp(ctx->hwDev);
        ret = wlanHwDispatch(ctx->hwDev, 521, b);
        if ((ctx->flags & 0x80) == 0)
            wlanGpioPowerDown(ctx->hwDev, 1);

        if (ret == 0)
            ret = (b[1] == 1);
    }

    pspSetK1(oldK1);
    return ret;
}

/*
 * Post a Wi-Fi driver event (inferred name). The internal event code selects
 * how the upper layer is notified. Codes 257/258/769 allocate a 36-byte worker
 * message, tag word 2 with a notification type (0x80000008, 0x80000009, 1537)
 * and send it to ctx->mbx. Codes 1/2/3/513/514/1025 raise a net-ifhandle
 * indication (5/6/10/11/13) through the callback object at ctx+0x188 when one
 * is registered; for codes 2/3 the indication is 6 once the chip activity count
 * at ctx+0x1D4 passes 0x1FFFF, otherwise 5. Event 0x80000001 flags the chip
 * fault state and, the first time, posts the reset message. Always returns 0.
 * WIP: external linkage until the callers that raise these events are reversed.
 */
static s32 wlanPostEvent(WlanContext *ctx, s32 event)
{
    void *msg;

    if (event == 258) {
        msg = wlanAllocateBuf(ctx, 36);
        *(u32 *)((u8 *)msg + 8)  = 0x80000009;
        *(u32 *)((u8 *)msg + 24) = 0;
        sceKernelSendMbx(ctx->mbx, msg);
        return 0;
    }
    if ((u32)event >= 259) {
        if (event == 769) {
            msg = wlanAllocateBuf(ctx, 36);
            *(u32 *)((u8 *)msg + 8)  = 1537;
            *(u32 *)((u8 *)msg + 24) = 0;
            sceKernelSendMbx(ctx->mbx, msg);
            return 0;
        }
        if ((u32)event < 770) {
            if (event == 513) {
                if (*(u32 *)((u8 *)ctx + 0x188) != 0)
                    sceNetIfhandle_driver_263767F6((u8 *)ctx + 0x188, 10, 0);
                return 0;
            }
            if (event == 514) {
                if (*(u32 *)((u8 *)ctx + 0x188) != 0)
                    sceNetIfhandle_driver_263767F6((u8 *)ctx + 0x188, 11, 0);
            }
            return 0;
        }
        if (event == 1025) {
            if (*(u32 *)((u8 *)ctx + 0x188) != 0)
                sceNetIfhandle_driver_263767F6((u8 *)ctx + 0x188, 13, 0);
            return 0;
        }
        if (event == (s32)0x80000001) {
            u32 state = g_wlanFaultMsg[6];

            g_wlanFaultMsg[2] = 0xC0000000;
            if ((state & 1) == 0) {
                g_wlanFaultMsg[6] = 3;
                sceKernelSendMbx(ctx->mbx, g_wlanFaultMsg);
            }
        }
        return 0;
    }
    if ((u32)event >= 4) {
        if (event == 257) {
            msg = wlanAllocateBuf(ctx, 36);
            *(u32 *)((u8 *)msg + 8)  = 0x80000008;
            *(u32 *)((u8 *)msg + 24) = 0;
            sceKernelSendMbx(ctx->mbx, msg);
        }
        return 0;
    }
    if ((u32)event >= 2) {
        if (*(u32 *)((u8 *)ctx + 0x188) != 0) {
            s32 code = (*(u32 *)((u8 *)ctx + 0x1D4) > 0x1FFFF) ? 6 : 5;
            sceNetIfhandle_driver_263767F6((u8 *)ctx + 0x188, code, 0);
        }
        return 0;
    }
    if (event == 1) {
        if (*(u32 *)((u8 *)ctx + 0x188) != 0)
            sceNetIfhandle_driver_263767F6((u8 *)ctx + 0x188, 5, 0);
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* MS-bus controller register access (internal; names inferred).             */
/* The chip's SDIO-style registers are read/written one at a time under the   */
/* controller semaphore: a short command issue (wlanMmioIssue) followed by a  */
/* response or data phase, retried a few times on bus contention.            */
/* ------------------------------------------------------------------------- */

/*
 * Issue a command to the MS-bus controller (inferred name). Requests the bus
 * (control bit 0xA00, wait for 0x200 to clear), asserts the start bit 0x100,
 * waits for the controller-ready status (bit 0x1000) via the IRQ event flag,
 * then latches a 32-bit command word built from up to four source bytes (any
 * NULL pointer contributes a zero byte) and pushes it through the data FIFO,
 * each phase gated on the FIFO-ready status (bit 0x4000). Status bits 0x200 /
 * 0x100 and an event-flag timeout map to the 0 / -1 return. `p0`/`p1` carry a
 * register+count read request; `p2`/`p3` carry a register+end write request.
 * Returns 0 on success, -1 on a bus timeout or controller error.
 */
static s32 wlanMmioIssue(WlanHwXfer *x, u8 *p0, u8 *p1, u8 *p2, u8 *p3)
{
    union { u8 b[4]; u32 w; } cmd;
    vu32 *dataReg;
    u32 status;
    u32 out;
    SceUInt t;
    s32 ret = 0;
    s32 i;

    /* Phase A: request the bus */
    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    /* Phase B: assert the start bit, wait for the controller-ready status */
    *x->ctrlReg |= 0x100;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &out, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
            ret = -1;
            goto cmd_phase;
        }
        status = *x->statReg;
    }
    if (status & 0x200)
        return ret;
    if (status & 0x100)
        ret = -1;

cmd_phase:
    /* build the command word from the four source bytes (NULL -> 0) */
    cmd.b[0] = p0 ? *p0 : 0;
    cmd.b[1] = p1 ? *p1 : 0;
    cmd.b[2] = p2 ? *p2 : 0;
    cmd.b[3] = p3 ? *p3 : 0;
    *x->cmdReg = 0x8004;
    pspSync();

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &out, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    dataReg = x->dataReg;
    *dataReg = cmd.w;
    pspSync();

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &out, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    *dataReg = 0;
    pspSync();

    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &out, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return ret;
    if (status & 0x100)
        ret = -1;
    return ret;
}

/*
 * Read the controller's response into `buf` (inferred name). Mirror of
 * wlanMmioIssue: request the bus, clear the start bit, wait for the ready
 * status (event flag, bit 0x1000), issue the response command (cmdReg =
 * count | 0x4000), then read two FIFO words into buf[0]/buf[1], each gated on
 * the FIFO-ready status (bit 0x4000). Acknowledges with control bit 0x800.
 * Returns 0, or -1 on a timeout or a controller error (status 0x100/0x200).
 */
static s32 wlanMmioReadResp(WlanHwXfer *x, void *buf, u32 count)
{
    u32 *out = (u32 *)buf;
    u32 status;
    u32 ev;
    SceUInt t;
    s32 ret = 0;
    s32 i;

    /* Phase A: request the bus */
    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    /* Phase B: clear the start bit, wait for the controller-ready status */
    *x->ctrlReg &= ~0x100u;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return ret;
    if (status & 0x100)
        return -1;

    /* issue the response read */
    *x->cmdReg = count | 0x4000;
    pspSync();

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    out[0] = *x->dataReg;

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    out[1] = *x->dataReg;

    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
            ret = -1;
            goto ack;
        }
        status = *x->statReg;
    }
    if (status & 0x200)
        return ret;
    if (status & 0x100)
        ret = -1;
ack:
    *x->ctrlReg |= 0x800;
    pspSync();
    return ret;
}

/*
 * Push a two-word payload to the controller (inferred name). Mirror of
 * wlanMmioReadResp for writes: request the bus, set the start bit, wait for the
 * ready status via a bounded delay poll (bit 0x1000), issue the write command
 * (cmdReg = end | 0xB000), then write in[0]/in[1] through the data FIFO, each
 * gated on the FIFO-ready status (bit 0x4000). Acknowledges with control bit
 * 0x800. Returns 0, or -1 on a timeout or a controller error.
 */
static s32 wlanMmioWriteData(WlanHwXfer *x, const void *inbuf, u32 end)
{
    const u32 *in = (const u32 *)inbuf;
    vu32 *dataReg;
    u32 status;
    u32 ev;
    SceUInt t;
    s32 ret = 0;
    s32 i;

    /* Phase A: request the bus */
    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    /* Phase B: set the start bit, wait (delay poll) for the ready status */
    *x->ctrlReg |= 0x100;
    pspSync();
    for (i = 0; (*x->statReg & 0x1000) == 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    /* issue the write */
    *x->cmdReg = end | 0xB000;
    pspSync();

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    dataReg = x->dataReg;
    *dataReg = in[0];
    pspSync();

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    *dataReg = in[1];
    pspSync();

    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
            ret = -1;
            goto ack;
        }
        status = *x->statReg;
    }
    if (status & 0x200)
        return ret;
    if (status & 0x100)
        ret = -1;
ack:
    *x->ctrlReg |= 0x800;
    pspSync();
    return ret;
}

/*
 * Read the controller's one-byte status/response through the data FIFO
 * (command 0x7001), with retries (inferred name). Drains two FIFO words -- the
 * first byte is returned in *out, the second word is read only to advance the
 * FIFO and is discarded. A 0x200 (bus-busy) status retries unconditionally; a
 * 0x100 status or a ready-wait timeout retries up to six times, then fails.
 * Returns 0 on success, -1 on failure. Caller already holds the bus semaphore.
 */
s32 wlanMmioReadStatus(WlanHwXfer *x, u8 *out)
{
    u32 w0;
    u32 status;
    u32 ev;
    SceUInt t;
    s32 ret = 0;
    s32 retries = 0;
    s32 i;
    s32 cls;

    *out = 0;
    w0 = 0;
retry:
    /* Phase A: request the bus */
    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100) {
        ret = -1;
        goto out;
    }
    /* clear the start bit, issue the status command */
    *x->ctrlReg &= ~0x100u;
    pspSync();
    *x->cmdReg = 0x7001;
    pspSync();

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    w0 = *x->dataReg;

    status = *x->statReg;
    if ((status & 0x4000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
        sceKernelClearEventFlag(x->evFlag, ~4u);
    }
    (void)*x->dataReg;          /* drain the second FIFO word; value unused */

    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
            cls = -1;
            goto decide;
        }
        status = *x->statReg;
    }
    if (status & 0x200) {
        cls = -2;
        goto decide;
    }
    if ((status & 0x100) == 0)
        goto out;               /* success, ret stays 0 */
    cls = -1;
decide:
    if (cls != -1)
        goto retry;             /* bus-busy (0x200): retry without limit */
    if (retries < 6) {
        retries++;
        goto retry;
    }
    ret = -1;
out:
    *out = (u8)w0;
    return ret;
}

/*
 * Read `count` bytes of controller register `reg` into `out` (inferred name).
 * Issues the read command, then drains the response FIFO, each retried up to
 * five times. Returns 0, -1 for a bad register index, or -3 on a bus timeout.
 */
static s32 wlanMmioRead(WlanHwXfer *x, u32 reg, u32 count, u8 *out)
{
    u8 regb, cntb;
    u8 buf[16];
    s32 i;

    if (reg >= 256)
        return -1;

    regb = (u8)reg;
    cntb = (u8)count;
    for (i = 0; i < 5; i++) {
        if (wlanMmioIssue(x, &regb, &cntb, NULL, NULL) == 0)
            break;
    }
    if (i == 5)
        return -3;

    for (i = 0; i < 5; i++) {
        if (wlanMmioReadResp(x, buf, count) == 0)
            break;
    }
    if (i == 5)
        return -3;

    memcpy(out, buf, count);
    return 0;
}

/*
 * Write the 32-bit `value` to controller register `reg` (inferred name). Issues
 * the write command, then pushes the value word, each retried up to five times
 * (with a 1 ms back-off on the data phase). `end` marks the final register of a
 * burst. Returns 0, -1 for a bad register index, or -3 on a bus timeout.
 */
static s32 wlanMmioWrite(WlanHwXfer *x, u32 reg, u32 value, u32 end)
{
    u8 regb, endb;
    u32 valw;
    s32 i;

    if (reg >= 256)
        return -1;

    regb = (u8)reg;
    valw = value;
    endb = (u8)end;
    for (i = 0; i < 5; i++) {
        if (wlanMmioIssue(x, NULL, NULL, &regb, &endb) == 0)
            break;
    }
    if (i == 5)
        return -3;

    for (i = 0; i < 5; i++) {
        if (wlanMmioWriteData(x, &valw, end) == 0)
            break;
        sceKernelDelayThread(1000);
    }
    return (i == 5) ? -3 : 0;
}

/*
 * Locked single-register read (inferred name): take the controller semaphore,
 * read one byte of register `reg` into *out, release. Error codes clamp to -1.
 * WIP: external linkage until the command tree that calls it is reversed.
 */
s32 wlanHwRegRead(void *hwDev, u32 reg, u8 *out)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    s32 r;

    *out = 0;
    sceKernelWaitSema(x->sema, 1, NULL);
    r = wlanMmioRead(x, reg, 1, out);
    if (r < -1)
        r = -1;
    sceKernelSignalSema(x->sema, 1);
    return r;
}

/*
 * Locked single-register write (inferred name): take the controller semaphore,
 * write the byte *pVal to register `reg`, release. Error codes clamp to -1.
 * WIP: external linkage until the command tree that calls it is reversed.
 */
s32 wlanHwRegWrite(void *hwDev, u32 reg, const u8 *pVal)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u8 val = *pVal;
    s32 r;

    sceKernelWaitSema(x->sema, 1, NULL);
    r = wlanMmioWrite(x, reg, val, 1);
    if (r < -1)
        r = -1;
    sceKernelSignalSema(x->sema, 1);
    return r;
}

/*
 * Locked 16-bit register read (inferred name): take the controller semaphore,
 * read two bytes of register `reg`, byte-swap them in place into *out, release.
 * Unlike the 8-bit read the result is returned raw (no clamp to -1).
 * WIP: external linkage until the command tree that calls it is reversed.
 */
s32 wlanHwReg16Read(void *hwDev, u32 reg, u16 *out)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    s32 r;

    *out = 0;
    sceKernelWaitSema(x->sema, 1, NULL);
    r = wlanMmioRead(x, reg, 2, (u8 *)out);
    *out = __builtin_bswap16(*out);
    sceKernelSignalSema(x->sema, 1);
    return r;
}

/*
 * Locked 16-bit register write (inferred name): take the controller semaphore,
 * byte-swap the halfword *pVal and write it to register `reg`, release. Error
 * codes clamp to -1.
 * WIP: external linkage until the command tree that calls it is reversed.
 */
s32 wlanHwReg16Write(void *hwDev, u32 reg, const u16 *pVal)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    s32 r;

    sceKernelWaitSema(x->sema, 1, NULL);
    r = wlanMmioWrite(x, reg, (s16)__builtin_bswap16(*pVal), 2);
    if (r < -1)
        r = -1;
    sceKernelSignalSema(x->sema, 1);
    return r;
}

/*
 * Locked 32-bit register read (inferred name): take the controller semaphore,
 * read the full 32-bit register `reg` into *out and release. Unlike the 8- and
 * 16-bit variants the word is returned in the chip's native byte order with no
 * swap and the result is not clamped. Used to poll the firmware "FUGU" ready
 * signature during download.
 * WIP: external linkage until the callers that use it are reversed.
 */
static s32 wlanHwReg32Read(void *hwDev, u32 reg, u32 *out)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    s32 r;

    *out = 0;
    sceKernelWaitSema(x->sema, 1, NULL);
    r = wlanMmioRead(x, reg, 4, (u8 *)out);
    sceKernelSignalSema(x->sema, 1);
    return r;
}

/* ------------------------------------------------------------------------- */
/* Controller bring-up helpers (command/protocol layer; names inferred).     */
/* ------------------------------------------------------------------------- */

/*
 * Enable (flag != 0) or disable (flag == 0) the Memory-Stick-interface clock
 * gate that feeds the WLAN controller, under an interrupt lock (inferred name).
 * hwDev+0x08 bit0 tracks the gate state; the Msif register base in the transfer
 * block (0xBD300000 selects Msif channel 1, otherwise channel 0) picks the
 * channel; the optional read-timing tweak at ctx+0x1DA/+0x1DB is applied on
 * enable. Runs with interrupts suspended. Always returns 0.
 */
s32 wlanHwMsifClockGate(void *hwDev, s32 flag)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    vu32 *flags = (vu32 *)((u8 *)hwDev + 0x08);
    s32 sel;
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    if (flag == 0) {
        *x->ctrlReg |= 0x4010;
        sel = (x->unk08 == 0xBD300000) ? 1 : 0;
        sceSysregMsifClkSelect(sel, 0);
        *flags &= ~1u;
    } else {
        *x->ctrlReg &= ~0x4010u;
        sel = (x->unk08 == 0xBD300000) ? 1 : 0;
        sceSysregMsifClkSelect(sel, 1);
        if (((u8 *)ctx)[0x1DA] != 0)
            sceSysregMsifDelaySelect(sel, ((u8 *)ctx)[0x1DB]);
        *flags |= 1;
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/*
 * Set bit `bitpos` in controller register 37 and poll (up to 256 * 10ms) until
 * the hardware acknowledges by reading the bit back set (inferred name).
 * Returns 0 once acknowledged, -1 on a register I/O error or on timeout.
 */
s32 wlanHwSetReg37Bit(void *hwDev, s32 bitpos)
{
    u8 mask = (u8)((1u << bitpos) & 0xFF);
    u8 b;
    s32 i;

    if (wlanHwRegRead(hwDev, 37, &b) < 0)
        return -1;
    b = mask | b;
    if (wlanHwRegWrite(hwDev, 37, &b) < 0)
        return -1;
    for (i = 0; ; ) {
        if (wlanHwRegRead(hwDev, 37, &b) < 0)
            return -1;
        i++;
        if (b & mask)
            return 0;
        sceKernelDelayThread(10000);
        if (i >= 256)
            break;
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/* DMA block-transfer machinery (command/protocol layer; names inferred).    */
/* ------------------------------------------------------------------------- */

/* DMA-operation completion callback: nothing to do, always succeeds (0xBE6C). */
static int wlanDmaCallback(int arg0, int arg1)
{
    (void)arg0;
    (void)arg1;
    return 0;
}

/*
 * Wait for the controller's DMA operation (hwDev+0xE8) to finish (inferred
 * name). When `poll` is non-zero, first try a non-blocking sync; if that does
 * not resolve it (returns -1), fall through to a blocking sync. `arg` is passed
 * as the blocking sync's mode argument. Returns the sync result.
 */
s32 wlanDmaWait(void *hwDev, s32 arg, s32 poll)
{
    sceKernelDmaOperation *op = *(sceKernelDmaOperation **)((u8 *)hwDev + 0xE8);
    s32 ret;

    if (poll != 0) {
        ret = sceKernelDmaOpSync(op, 0, 0);
        if (ret != -1)
            return ret;
    }
    return sceKernelDmaOpSync(op, 1, arg);
}

/*
 * Issue a block-transfer start command to the controller (inferred name):
 * request the bus, wait for the ready status, write `cmd | 0x5000` to the
 * command register and wait for the controller to accept it. `dmaOp` is unused
 * (passed by the caller for symmetry). Returns 0 on success, -1 on a timeout or
 * a controller error (status bit 0x100/0x200).
 */
s32 wlanMmioStartBlock(WlanHwXfer *x, void *dmaOp, u32 cmd)
{
    u32 status;
    u32 ev;
    SceUInt t;
    s32 i;

    (void)dmaOp;

    /* Phase A: request the bus */
    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    /* clear the start bit, wait for the controller-ready status */
    *x->ctrlReg &= ~0x100u;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;

    /* issue the block command */
    *x->cmdReg = cmd | 0x5000;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;
    return 0;
}

/*
 * Reserve and program a DMA channel for one block transfer (inferred name).
 * Retries the channel assignment (quit + dequeue) until it succeeds, installs
 * the completion callback, then programs a normal transfer. `ctrl` supplies the
 * high control bits; the low bits carry the word count ceil(byteLen/4). Both
 * addresses are masked to their physical form; the size word carries bit 31.
 * Returns 0 on success, -1 on failure.
 */
s32 wlanDmaSetup(void *hwDev, u32 addr1, u32 addr2, u32 ctrl, s32 chan, u32 byteLen)
{
    sceKernelDmaOperation *op = *(sceKernelDmaOperation **)((u8 *)hwDev + 0xE8);
    u32 words = (byteLen >> 2) + ((byteLen & 3) != 0 ? 1u : 0u);
    u32 sz = ctrl | words;
    s32 r;

    for (;;) {
        r = sceKernelDmaOpAssign(op, 255, 255, chan, 0);
        if (r >= 0)
            break;
        sceKernelDmaOpQuit(op);
        if (sceKernelDmaOpDeQueue(op) != 0)
            return -1;
    }
    if (sceKernelDmaOpSetCallback(op, wlanDmaCallback, (int)hwDev) < 0)
        return -1;
    r = sceKernelDmaOpSetupNormal(op, (u32)chan, addr2 & 0x1FFFFFFF,
                                  addr1 & 0x1FFFFFFF, sz | 0x80000000);
    return (r < 0) ? -1 : 0;
}

/*
 * Program and queue one DMA transfer between host memory `addr` and the
 * controller's data FIFO at hwDev+0x1C (inferred name). `dir` selects the
 * direction: 0 = host -> device (write; the host buffer is written back from
 * the cache first), 1 = device -> host (read). For both directions `len` must
 * be a multiple of 8. The transfer control/channel words are direction-
 * specific. Returns 0 on success, -1 on a bad direction, misaligned length, or
 * a DMA setup/enqueue failure.
 */
s32 wlanDmaTransfer(void *hwDev, u32 dir, u32 addr, u32 len)
{
    sceKernelDmaOperation *op = *(sceKernelDmaOperation **)((u8 *)hwDev + 0xE8);
    u32 io = *(u32 *)((u8 *)hwDev + 0x1C);
    s32 r;

    if (dir < 2 && (len & 7) != 0)
        return -1;
    if (dir == 0) {
        /* host -> device: flush the source buffer, then DMA out */
        sceKernelDcacheWritebackRange((const void *)addr, len);
        r = wlanDmaSetup(hwDev, addr, io, 0x4481000, 0x100C901, len);
    } else if (dir == 1) {
        /* device -> host */
        r = wlanDmaSetup(hwDev, io, addr, 0x8488000, 0x100D009, len);
    } else {
        return -1;
    }
    if (r < 0)
        return -1;
    r = sceKernelDmaOpEnQueue(op);
    return (r < 0) ? -1 : 0;
}

/*
 * Read `len` bytes from the controller's data FIFO into `dst` using programmed
 * I/O (inferred name), the fallback used when the DMA engine is not available.
 * Requests the bus, issues the block command (len | 0x5000), then reads the
 * FIFO two 32-bit words at a time - each word gated on status bit 0x4000, with
 * an event-flag wait on bit 4 when the word is not yet available - and copies
 * them to `dst` verbatim (the caller byte-swaps). Returns `len` on success, -1
 * on a timeout or a controller error (status bit 0x100/0x200).
 */
s32 wlanPioBlockRead(WlanHwXfer *x, void *dst, u32 len)
{
    u8 *out = (u8 *)dst;
    u32 status, ev;
    SceUInt t;
    u32 chunks;
    s32 i;

    /* Phase A: request the bus */
    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    /* clear the start bit, wait for controller-ready */
    *x->ctrlReg &= ~0x100u;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;

    /* issue the block-read command */
    *x->cmdReg = len | 0x5000;
    pspSync();

    /* drain the FIFO, two words per iteration */
    chunks = (len >> 3) + ((len & 7) != 0 ? 1u : 0u);
    for (i = (s32)chunks; i != 0; i--) {
        u32 w1, w2;

        if ((*x->statReg & 0x4000) == 0) {
            t = 1000;
            sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
            sceKernelClearEventFlag(x->evFlag, ~4u);
        }
        w1 = *x->dataReg;
        if ((*x->statReg & 0x4000) == 0) {
            t = 1000;
            sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &ev, &t);
            sceKernelClearEventFlag(x->evFlag, ~4u);
        }
        w2 = *x->dataReg;
        __builtin_memcpy(out, &w1, 4);
        __builtin_memcpy(out + 4, &w2, 4);
        out += 8;
    }

    /* final ready-wait and status classify */
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;
    return (s32)len;
}

/*
 * Read a `len`-byte block from the controller into the caller's buffer `dst`
 * (inferred name). The data is first read into the device's scratch buffer at
 * hwDev+0x544 - by DMA when the engine is available (hwDev[8] bit 2 set),
 * otherwise by programmed I/O - and then copied to `dst` word by word with each
 * 32-bit word byte-reversed (the controller streams big-endian words). The
 * underlying transfer status is discarded: the function returns `len` on
 * success, or -1 when `len` is zero or no scratch buffer is allocated.
 */
s32 wlanHwBlockRead(void *hwDev, void *dst, u32 len)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u8 *scratch;
    u32 rounded;
    u32 wordCount;
    u32 rem;
    u32 i;

    if (len == 0)
        return -1;
    rounded = (len + 7) & ~7u;
    scratch = *(u8 **)((u8 *)hwDev + 0x544);
    if (scratch == NULL)
        return -1;

    if (*(u32 *)((u8 *)hwDev + 8) & 4) {
        /* DMA path: device -> scratch, then invalidate the cache */
        wlanDmaTransfer(hwDev, 1, (u32)scratch, rounded);
        wlanMmioStartBlock(x, *(void **)((u8 *)hwDev + 0xE8), len);
        wlanDmaWait(hwDev, 0, 0);
        sceKernelDcacheInvalidateRange(scratch, (rounded + 63) & ~63u);
    } else {
        /* PIO path */
        wlanPioBlockRead(x, scratch, len);
    }

    /* copy scratch -> dst, byte-reversing each word */
    wordCount = len >> 2;
    rem = len & 3;
    for (i = 0; i < wordCount; i++) {
        u32 w;
        __builtin_memcpy(&w, scratch + i * 4, 4);
        w = __builtin_bswap32(w);
        __builtin_memcpy((u8 *)dst + i * 4, &w, 4);
    }
    if (rem != 0) {
        u32 w;
        __builtin_memcpy(&w, scratch + wordCount * 4, 4);
        w = __builtin_bswap32(w);
        w <<= (4 - rem);    /* retail 0xcc30 `sllv` shifts by (4-rem) BITS, not bytes (faithful) */
        memcpy((u8 *)dst + wordCount * 4, &w, rem);
    }
    return (s32)len;
}

/*
 * Classify the controller's completion/interrupt status into a small result
 * code (inferred name). If the status is not already signalled (bit 0x2000),
 * wait on the controller event flag (bits 0x10|0x01); an event bit 0x10 or a
 * wait timeout both yield code 6. The status is then decoded: an error bit
 * (0x100) yields 6; if the device is idle (hwDev[8] bit 0 clear) the result is
 * 1; otherwise a freshly read status is decoded into 1, 2, 5 or 6 from its low
 * bits. Consumed by the command-transaction FSM.
 */
s32 wlanHwClassifyEvent(void *hwDev)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 status;
    u32 st2;
    u32 out;
    SceUInt t;
    s32 cr;

    status = *x->statReg;
    if ((status & 0x2000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 0x11, SCE_KERNEL_EW_OR, &out, &t);
        cr = sceKernelClearEventFlag(x->evFlag, ~1u);
        if (out & 0x10)
            return 6;
        if (cr == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return 6;
    }
    if (status & 0x100)
        return 6;
    if ((*(u32 *)((u8 *)hwDev + 8) & 1) == 0)
        return 1;
    st2 = *x->statReg;
    if (st2 & 1)
        return 6;
    if (st2 & 2)
        return (st2 & 8) ? 1 : 2;
    return (st2 & 8) ? 5 : 1;
}

/*
 * Run one read command transaction against the controller (inferred name).
 * Builds the 8-byte command packet [0xB2, len_hi, len_lo, cmd31..0, 0], takes
 * the transfer lock, submits it, then drives a small state machine: it polls
 * the controller status, reads the response status byte, and pulls data blocks
 * into `buf` (accumulating the byte count), re-issuing a status-register probe
 * (register 37) between phases, until the controller signals done or an error.
 * Returns the total number of bytes read into `buf`. `cmd` and `len` (only the
 * low 16 bits of `lenArg` are used) describe the controller command.
 */
s32 wlanHwCmdRead(void *hwDev, u32 cmd, u32 lenArg, void *buf)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 hdrw[2];
    u8 *hdr = (u8 *)hdrw;
    u32 len = lenArg & 0xFFFF;
    s32 total = 0;
    s32 state = 0;
    u8 statusByte;

    hdr[0] = 0xB2;
    hdr[1] = (u8)(len >> 8);
    hdr[2] = (u8)len;
    hdr[3] = (u8)(cmd >> 24);
    hdr[4] = (u8)(cmd >> 16);
    hdr[5] = (u8)(cmd >> 8);
    hdr[6] = (u8)cmd;
    hdr[7] = 0;

    sceKernelWaitSema(x->sema, 1, NULL);
    if (wlanHwSendCmd(x, hdrw) < 0) {
        sceKernelSignalSema(x->sema, 1);
        return 0;
    }

    for (;;) {
        if ((u32)state >= 7)
            state = 3;
        switch (state) {
        case 0:
            state = wlanHwClassifyEvent(hwDev);
            break;
        case 1:
        case 5:
            /* read the controller response status byte and classify it */
            if (wlanMmioReadStatus(x, &statusByte) < 0)
                state = 6;
            else if (statusByte & 1)
                state = 6;
            else if (statusByte & 0x10)
                state = 2;
            else
                state = ((statusByte & 0x60) == 0x60) ? 1 : 6;
            break;
        case 2: {
            s32 r = wlanHwBlockRead(hwDev, buf, len);
            if (r < 0) {
                state = 3;
            } else {
                total += r;
                state = 0;
            }
            break;
        }
        case 3: {
            u32 st37w[2];
            st37w[0] = 37;
            st37w[1] = 0;
            wlanHwSendCmd(x, st37w);
            state = 4;
            break;
        }
        case 4: {
            u32 status = *x->statReg;
            if ((status & 0x2000) == 0) {
                u32 out;
                SceUInt t = 1000;
                s32 cr;
                sceKernelWaitEventFlag(x->evFlag, 0x11, SCE_KERNEL_EW_OR, &out, &t);
                cr = sceKernelClearEventFlag(x->evFlag, ~1u);
                if (out & 0x10) {
                    state = 6;
                    break;
                }
                if (cr == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
                    state = 6;
                    break;
                }
            }
            if (status & 0x100)
                state = 6;
            else if ((*(u32 *)((u8 *)hwDev + 8) & 1) == 0)
                state = 5;
            else
                state = (*x->statReg & 1) ? 6 : 5;
            break;
        }
        case 6:
        default:
            sceKernelSignalSema(x->sema, 1);
            return total;
        }
    }
}

/*
 * Run one bulk read command transaction (inferred name): like wlanHwCmdRead but
 * for larger transfers. Builds the 8-byte packet [0xB3, len_hi, len_lo,
 * cmd31..0, 0] and, unless the controller is already busy (hwDev[8] bit 4),
 * submits it and reads the response into `buf` in chunks of at most 512 bytes,
 * advancing an offset until `len` bytes have been read. When the controller
 * reports more data pending (final status bit 3) it raises the transfer event
 * flag. Returns the total number of bytes read; 0 if the controller was busy or
 * the command could not be submitted.
 */
s32 wlanHwCmdReadBulk(void *hwDev, u32 cmd, u32 lenArg, void *buf)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 hdrw[2];
    u8 *hdr = (u8 *)hdrw;
    s32 full = (s32)(lenArg & 0xFFFF);
    s32 done = 0;
    u32 chunk;
    s32 state = 0;
    u8 statusByte;

    hdr[0] = 0xB3;
    hdr[1] = (u8)((u32)full >> 8);
    hdr[2] = (u8)full;
    hdr[3] = (u8)(cmd >> 24);
    hdr[4] = (u8)(cmd >> 16);
    hdr[5] = (u8)(cmd >> 8);
    hdr[6] = (u8)cmd;
    hdr[7] = 0;

    sceKernelWaitSema(x->sema, 1, NULL);
    if ((*(u32 *)((u8 *)hwDev + 8) & 0x10) != 0 || wlanHwSendCmd(x, hdrw) < 0) {
        sceKernelSignalSema(x->sema, 1);
        return 0;
    }
    chunk = (full < 512) ? (u32)full : 512u;

    for (;;) {
        if ((u32)state >= 7)
            state = 3;
        switch (state) {
        case 0:
            state = wlanHwClassifyEvent(hwDev);
            break;
        case 1:
        case 5:
            if (wlanMmioReadStatus(x, &statusByte) < 0)
                state = 6;
            else if (statusByte & 1)
                state = 6;
            else if (statusByte & 0x10)
                state = 2;
            else
                state = ((statusByte & 0x60) == 0x60) ? 1 : 6;
            break;
        case 2: {
            s32 r = wlanHwBlockRead(hwDev, (u8 *)buf + done, chunk);
            state = 3;
            if (r >= 0) {
                done += (s32)chunk;
                if ((full - done) < (s32)chunk)
                    chunk = (u32)(full - done);
                else
                    state = 0;
            }
            break;
        }
        case 3: {
            u32 st37w[2];
            st37w[0] = 37;
            st37w[1] = 0;
            wlanHwSendCmd(x, st37w);
            state = 4;
            break;
        }
        case 4: {
            u32 status = *x->statReg;
            if ((status & 0x2000) == 0) {
                u32 out;
                SceUInt t = 1000;
                s32 cr;
                sceKernelWaitEventFlag(x->evFlag, 0x11, SCE_KERNEL_EW_OR, &out, &t);
                cr = sceKernelClearEventFlag(x->evFlag, ~1u);
                if (out & 0x10) {
                    state = 6;
                    break;
                }
                if (cr == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
                    state = 6;
                    break;
                }
            }
            if (status & 0x100)
                state = 6;
            else if ((*(u32 *)((u8 *)hwDev + 8) & 1) == 0)
                state = 5;
            else
                state = (*x->statReg & 1) ? 6 : 5;
            break;
        }
        case 6:
        default:
            /* final status check: raise the event flag if more data is pending */
            if (wlanMmioReadStatus(x, &statusByte) >= 0 && (statusByte & 8))
                sceKernelSetEventFlag(x->evFlag, 1);
            sceKernelSignalSema(x->sema, 1);
            return done;
        }
    }
}

/*
 * Bulk read transaction variant (inferred name): identical to wlanHwCmdReadBulk
 * (opcode 0xB3, 512-byte chunks, busy-guard, event-flag finalize) except that
 * every chunk is read into the same `buf` rather than advancing through it, so
 * `buf` holds only the final chunk while the returned count reflects the whole
 * transfer. Used where the caller consumes the controller stream without
 * retaining all of it.
 */
s32 wlanHwCmdReadBulkInplace(void *hwDev, u32 cmd, u32 lenArg, void *buf)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 hdrw[2];
    u8 *hdr = (u8 *)hdrw;
    s32 full = (s32)(lenArg & 0xFFFF);
    s32 done = 0;
    u32 chunk;
    s32 state = 0;
    u8 statusByte;

    hdr[0] = 0xB3;
    hdr[1] = (u8)((u32)full >> 8);
    hdr[2] = (u8)full;
    hdr[3] = (u8)(cmd >> 24);
    hdr[4] = (u8)(cmd >> 16);
    hdr[5] = (u8)(cmd >> 8);
    hdr[6] = (u8)cmd;
    hdr[7] = 0;

    sceKernelWaitSema(x->sema, 1, NULL);
    if ((*(u32 *)((u8 *)hwDev + 8) & 0x10) != 0 || wlanHwSendCmd(x, hdrw) < 0) {
        sceKernelSignalSema(x->sema, 1);
        return 0;
    }
    chunk = (full < 512) ? (u32)full : 512u;

    for (;;) {
        if ((u32)state >= 7)
            state = 3;
        switch (state) {
        case 0:
            state = wlanHwClassifyEvent(hwDev);
            break;
        case 1:
        case 5:
            if (wlanMmioReadStatus(x, &statusByte) < 0)
                state = 6;
            else if (statusByte & 1)
                state = 6;
            else if (statusByte & 0x10)
                state = 2;
            else
                state = ((statusByte & 0x60) == 0x60) ? 1 : 6;
            break;
        case 2: {
            s32 r = wlanHwBlockRead(hwDev, buf, chunk);
            state = 3;
            if (r >= 0) {
                done += (s32)chunk;
                if ((full - done) < (s32)chunk)
                    chunk = (u32)(full - done);
                else
                    state = 0;
            }
            break;
        }
        case 3: {
            u32 st37w[2];
            st37w[0] = 37;
            st37w[1] = 0;
            wlanHwSendCmd(x, st37w);
            state = 4;
            break;
        }
        case 4: {
            u32 status = *x->statReg;
            if ((status & 0x2000) == 0) {
                u32 out;
                SceUInt t = 1000;
                s32 cr;
                sceKernelWaitEventFlag(x->evFlag, 0x11, SCE_KERNEL_EW_OR, &out, &t);
                cr = sceKernelClearEventFlag(x->evFlag, ~1u);
                if (out & 0x10) {
                    state = 6;
                    break;
                }
                if (cr == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
                    state = 6;
                    break;
                }
            }
            if (status & 0x100)
                state = 6;
            else if ((*(u32 *)((u8 *)hwDev + 8) & 1) == 0)
                state = 5;
            else
                state = (*x->statReg & 1) ? 6 : 5;
            break;
        }
        case 6:
        default:
            if (wlanMmioReadStatus(x, &statusByte) >= 0 && (statusByte & 8))
                sceKernelSetEventFlag(x->evFlag, 1);
            sceKernelSignalSema(x->sema, 1);
            return done;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Write data path (block/PIO/DMA write primitives + write transaction).     */
/* ------------------------------------------------------------------------- */

/*
 * Write a `len`-byte block to the controller by programmed I/O (inferred name;
 * the write counterpart of wlanPioBlockRead). Requests the MS bus, issues the
 * data-write command, then feeds the source buffer to the data FIFO one 8-byte
 * word pair at a time, waiting on the transfer event flag whenever the FIFO is
 * not ready. Returns 0 on success, -1 on timeout or a controller error.
 */
s32 wlanPioBlockWrite(WlanHwXfer *x, const void *src, u32 len)
{
    const u8 *s = (const u8 *)src;
    u32 chunks, i;
    s32 waitCount;
    u32 status;
    u32 out;
    SceUInt t;

    /* Phase A: request the bus and wait for it to be granted. */
    *x->ctrlReg |= 0xA00;
    pspSync();
    waitCount = 0;
    while (*x->ctrlReg & 0x200) {
        sceKernelDelayThread(10000);
        if (++waitCount >= 100)
            break;
    }
    if (waitCount == 100)
        return -1;

    *x->ctrlReg |= 0x100;
    pspSync();

    /* Ready-wait: status bit 0x1000 set, bits 0x200/0x100 clear. */
    status = *x->statReg;
    for (;;) {
        if (status & 0x1000) {
            if (status & 0x200)
                return -1;
            if (status & 0x100)
                return -1;
            break;
        }
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &out, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }

    *x->cmdReg = len | 0xA000;
    pspSync();

    /*
     * Retail 0xa944 computes the 8-byte-pair count as (len >> 3) + 1 (floor + 1),
     * asymmetric with the read path's ceiling (wlanPioBlockRead); for an 8-aligned
     * len retail pushes one extra pair. Reproduced verbatim (faithful to retail).
     */
    chunks = (len >> 3) + 1;
    for (i = 0; i < chunks; i++) {
        u32 w1, w2;
        __builtin_memcpy(&w1, s, 4);
        __builtin_memcpy(&w2, s + 4, 4);

        if ((*x->statReg & 0x4000) == 0) {
            t = 1000;
            sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &out, &t);
            sceKernelClearEventFlag(x->evFlag, ~4u);
        }
        *x->dataReg = w1;
        pspSync();

        if ((*x->statReg & 0x4000) == 0) {
            t = 1000;
            sceKernelWaitEventFlag(x->evFlag, 4, SCE_KERNEL_EW_OR, &out, &t);
            sceKernelClearEventFlag(x->evFlag, ~4u);
        }
        *x->dataReg = w2;
        pspSync();

        s += 8;
    }

    /* Final ready-wait + classify. */
    status = *x->statReg;
    for (;;) {
        if (status & 0x1000) {
            if (status & 0x200)
                return -1;
            return (status & 0x100) ? -1 : 0;
        }
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &out, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
}

/*
 * Issue a block-write start command to the controller (inferred name): the
 * write counterpart of wlanMmioStartBlock. Identical sequence except that it
 * sets the direction bit 0x100 (rather than clearing it) and writes
 * `cmd | 0xA000` to the command register. `dmaOp` is unused (passed by the
 * caller for symmetry). Returns 0 on success, -1 on a timeout or a controller
 * error (status bit 0x100/0x200).
 */
s32 wlanMmioStartBlockWrite(WlanHwXfer *x, void *dmaOp, u32 cmd)
{
    u32 status;
    u32 ev;
    SceUInt t;
    s32 i;

    (void)dmaOp;

    *x->ctrlReg |= 0xA00;
    pspSync();
    for (i = 0; (*x->ctrlReg & 0x200) != 0; ) {
        sceKernelDelayThread(10000);
        if (++i >= 100)
            break;
    }
    if (i == 100)
        return -1;

    *x->ctrlReg |= 0x100;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;

    *x->cmdReg = cmd | 0xA000;
    pspSync();
    status = *x->statReg;
    if ((status & 0x1000) == 0) {
        t = 1000;
        sceKernelWaitEventFlag(x->evFlag, 2, SCE_KERNEL_EW_OR, &ev, &t);
        if (sceKernelClearEventFlag(x->evFlag, ~2u) == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return -1;
        status = *x->statReg;
    }
    if (status & 0x200)
        return -1;
    if (status & 0x100)
        return -1;
    return 0;
}

/*
 * Write a `len`-byte block to the controller from the caller's buffer `src`
 * (inferred name; the write counterpart of wlanHwBlockRead). The data is first
 * copied into the device's write scratch buffer at hwDev+0x540 (zero-padding the
 * tail up to the next 8-byte boundary) - verbatim, with no byte swap, unlike the
 * read path - then pushed to the controller by DMA when the engine is available
 * (hwDev[8] bit 3 set), otherwise by programmed I/O. Returns 0 on success, -1
 * when `len` is zero.
 */
s32 wlanHwBlockWrite(void *hwDev, const void *src, u32 len)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u8 *scratch;
    u32 rounded;

    if (len == 0)
        return -1;
    rounded = (len & 7) ? ((len & ~7u) + 8) : len;
    scratch = *(u8 **)((u8 *)hwDev + 0x540);

    __builtin_memcpy(scratch, src, len);
    if (rounded > len)
        memset(scratch + len, 0, rounded - len);

    if (*(u32 *)((u8 *)hwDev + 8) & 8) {
        wlanDmaTransfer(hwDev, 0, (u32)scratch, rounded);
        wlanMmioStartBlockWrite(x, *(void **)((u8 *)hwDev + 0xE8), len);
        wlanDmaWait(hwDev, 0, 0);
    } else {
        wlanPioBlockWrite(x, scratch, len);
    }
    return 0;
}

/*
 * Run one write command transaction (inferred name; the write counterpart of
 * wlanHwCmdReadBulk, opcode 0xB4). Builds the 8-byte packet
 * [0xB4, len_hi, len_lo, cmd31..0, 0] and, unless the controller is busy
 * (hwDev[8] bit 4), submits it and writes `buf` to the controller in chunks of
 * at most 512 bytes, advancing an offset until `len` bytes have been written.
 * Raises the transfer event flag when the controller's final status reports more
 * data pending. Returns the last transfer's status value, or 0 if the controller
 * was busy or the command could not be submitted.
 */
s32 wlanHwCmdWrite(void *hwDev, u32 cmd, u32 lenArg, void *buf)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u32 hdrw[2];
    u8 *hdr = (u8 *)hdrw;
    s32 full = (s32)(lenArg & 0xFFFF);
    s32 off = 0;
    s32 ret = 0;
    u32 chunk;
    s32 state = 0;
    u8 statusByte;

    hdr[0] = 0xB4;
    hdr[1] = (u8)((u32)full >> 8);
    hdr[2] = (u8)full;
    hdr[3] = (u8)(cmd >> 24);
    hdr[4] = (u8)(cmd >> 16);
    hdr[5] = (u8)(cmd >> 8);
    hdr[6] = (u8)cmd;
    hdr[7] = 0;

    sceKernelWaitSema(x->sema, 1, NULL);
    if ((*(u32 *)((u8 *)hwDev + 8) & 0x10) != 0) {
        sceKernelSignalSema(x->sema, 1);
        return ret;
    }
    ret = wlanHwSendCmd(x, hdrw);
    if (ret < 0) {
        sceKernelSignalSema(x->sema, 1);
        return ret;
    }
    chunk = (full < 512) ? (u32)full : 512u;

    for (;;) {
        if ((u32)state >= 7)
            state = 3;
        switch (state) {
        case 0:
            state = wlanHwClassifyEvent(hwDev);
            break;
        case 1:
        case 5:
            if (wlanMmioReadStatus(x, &statusByte) < 0)
                state = 6;
            else if (statusByte & 1)
                state = 6;
            else if (statusByte & 0x10)
                state = 2;
            else
                state = ((statusByte & 0x60) == 0x60) ? 1 : 6;
            break;
        case 2:
            ret = wlanHwBlockWrite(hwDev, (u8 *)buf + off, chunk);
            if (ret < 0) {
                state = 3;
            } else {
                off += (s32)chunk;
                state = 0;
                if ((full - off) < (s32)chunk)
                    chunk = (u32)(full - off);
            }
            break;
        case 3: {
            u32 st37w[2];
            st37w[0] = 37;
            st37w[1] = 0;
            wlanHwSendCmd(x, st37w);
            state = 4;
            break;
        }
        case 4: {
            u32 status = *x->statReg;
            if ((status & 0x2000) == 0) {
                u32 out;
                SceUInt t = 1000;
                s32 cr;
                sceKernelWaitEventFlag(x->evFlag, 0x11, SCE_KERNEL_EW_OR, &out, &t);
                cr = sceKernelClearEventFlag(x->evFlag, ~1u);
                if (out & 0x10) {
                    state = 6;
                    break;
                }
                if (cr == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
                    state = 6;
                    break;
                }
            }
            if (status & 0x100)
                state = 6;
            else if ((*(u32 *)((u8 *)hwDev + 8) & 1) == 0)
                state = 5;
            else
                state = (*x->statReg & 1) ? 6 : 5;
            break;
        }
        case 6:
        default: {
            s32 rs = wlanMmioReadStatus(x, &statusByte);
            if (rs < 0)
                ret = rs;
            else if (statusByte & 8)
                sceKernelSetEventFlag(x->evFlag, 1);
            sceKernelSignalSema(x->sema, 1);
            return ret;
        }
        }
    }
}

/*
 * Read the chip's capability/descriptor block (inferred name
 * wlanHwReadChipDescriptor). Command 0 fetches a 64-byte descriptor whose
 * big-endian header (3 halfwords) and 7 entries (3 big-endian halfwords each,
 * 8-byte stride) are byte-swapped into hwDev at +0x78 / +0x7E. Each entry whose
 * type lies in [1,8] names a register block: a scratch buffer is allocated, the
 * block is read with wlanHwCmdRead, its TLV list is walked for validation (no
 * fields are stored), and the buffer is freed. Always returns 0. (buf is used
 * without a NULL check, mirroring retail.)
 */
s32 wlanHwReadChipDescriptor(void *hwDev)
{
    u8 *d = (u8 *)hwDev;
    WlanContext *ctx = *(WlanContext **)(d + 0xFC);
    s8 *buf;
    s32 i;

    buf = (s8 *)wlanAllocateBuf(ctx, 64);
    memset(buf, 0, 64);
    wlanHwCmdRead(hwDev, 0, 64, buf);

    /* header: three big-endian halfwords at hwDev+0x78 */
    d[0x78] = buf[0]; d[0x79] = buf[1];
    *(u16 *)(d + 0x78) = __builtin_bswap16(*(u16 *)(d + 0x78));
    d[0x7A] = buf[2]; d[0x7B] = buf[3];
    *(u16 *)(d + 0x7A) = __builtin_bswap16(*(u16 *)(d + 0x7A));
    d[0x7C] = buf[4]; d[0x7D] = buf[5];
    *(u16 *)(d + 0x7C) = __builtin_bswap16(*(u16 *)(d + 0x7C));

    /* seven entries: three big-endian halfwords each, 8-byte stride, at +0x7E */
    for (i = 0; i < 7; i++) {
        u8 *de = d + i * 8;
        s8 *se = buf + i * 8;

        de[0x7E] = se[8];  de[0x7F] = se[9];
        *(u16 *)(de + 0x7E) = __builtin_bswap16(*(u16 *)(de + 0x7E));
        de[0x80] = se[10]; de[0x81] = se[11];
        *(u16 *)(de + 0x80) = __builtin_bswap16(*(u16 *)(de + 0x80));
        de[0x82] = se[12]; de[0x83] = se[13];
        *(u16 *)(de + 0x82) = __builtin_bswap16(*(u16 *)(de + 0x82));
    }

    /* for entries whose type is in [1,8], read the register block and scan TLVs */
    for (i = 0; i < 7; i++) {
        u8 *ent = d + 0x70 + i * 8;
        u16 type = *(u16 *)(ent + 14);          /* entry[0] @ +0x7E */
        void *tmp;
        u16 cnt, reg;
        s8 *p;
        u32 off;

        if ((u16)(type - 1) >= 8)
            continue;

        cnt = *(u16 *)(ent + 18);               /* entry[2] @ +0x82 = byte count */
        tmp = wlanAllocateBuf(ctx, cnt);
        if (tmp == NULL)
            continue;

        cnt = *(u16 *)(ent + 18);
        reg = *(u16 *)(ent + 16);               /* entry[1] @ +0x80 = register */
        wlanHwCmdRead(hwDev, reg, cnt, tmp);

        p = (s8 *)tmp;
        off = 0;
        if (cnt != 0) {
            for (;;) {
                u8 tag = (u8)p[0];
                u8 len;

                if (tag == 21) {
                    u8 sublen = (u8)p[1];

                    /* validate the tag-21 payload: advance until a zero byte,
                     * loosely bounded by the sub-length (no store). */
                    if (sublen != 0) {
                        s32 k = 0;

                        for (;;) {
                            if ((u8)p[k + 4] != 0) {
                                k++;
                                continue;
                            }
                            k++;
                            if (k < (sublen & 0xff))
                                continue;
                            break;
                        }
                    }
                    /* fall through to the tag==255 test with tag still 21 */
                }

                if (tag == 255)
                    break;

                len = (u8)p[1];
                off = (off + len + 2) & 0xFFFF;
                p = p + len + 2;
                if (!(off < cnt))
                    break;
            }
        }

        wlanFreeBuffer(ctx, tmp);
    }

    return 0;
}

/*
 * Enable the controller's DMA path (inferred name): set the control/interrupt
 * register bits that route block transfers through DMA and mark the DMA engine
 * available in hwDev[8] (bit 2 for reads, bit 3 for writes).
 */
void wlanHwEnableDma(void *hwDev)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);

    *x->ctrlReg |= 0x2020;
    *x->intReg |= 0x10000;
    *(u32 *)((u8 *)hwDev + 8) |= 4;
    *x->intReg |= 0x20;
    *(u32 *)((u8 *)hwDev + 8) |= 8;
    *x->intReg |= 0x400;
}

/*
 * Report whether the controller is in the ready state (inferred name): read the
 * MMIO status byte and return non-zero when it equals 0x88.
 */
int wlanHwIsReady(void *hwDev)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u8 byte = 0;

    wlanMmioReadStatus(x, &byte);
    return byte == 0x88;
}

/*
 * Reset register 16 and re-check the controller (inferred name; retail 0xad1c):
 * write 0x80 to
 * register 16 and gate the MSIF clock off; if the status read then succeeds the
 * controller recovered (return 0). Otherwise write 0x7F, gate the clock back on
 * and report whether the status read still fails.
 */
int wlanHwReg16Reset(void *hwDev)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u8 on = 0x80;
    u8 off = 0x7F;
    u8 statusByte;

    wlanHwRegWrite(hwDev, 16, &on);
    wlanHwMsifClockGate(hwDev, 0);
    if (wlanMmioReadStatus(x, &statusByte) >= 0)
        return 0;

    wlanHwRegWrite(hwDev, 16, &off);
    wlanHwMsifClockGate(hwDev, 1);
    return wlanMmioReadStatus(x, &statusByte) < 0;
}

/*
 * Power the MSIF/WLAN clock domain up (inferred name): assert reset, select the
 * WLAN clock and transfer delay, enable the bus clock, the clock and the I/O
 * pads, then release reset. All operations target MSIF controller 1.
 */
void wlanHwMsifPowerOn(void)
{
    sceSysregMsifResetEnable(1);
    sceSysregMsifClkSelect(1, 0);
    sceSysregMsifDelaySelect(1, 4);
    sceSysregMsifBusClockEnable(1);
    sceSysregMsifClkEnable(1);
    sceSysregMsifIoEnable(1);
    sceSysregMsifResetDisable(1);
}

/*
 * Pulse the WLAN device reset through the system controller (inferred name):
 * assert reset on Syscon device 4, wait, then release it. Returns 0.
 */
s32 wlanHwSysconReset(void)
{
    sceSysconResetDevice(4, 1);
    sceKernelDelayThread(100);
    sceSysconResetDevice(4, 0);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Teardown helpers (internal; names inferred from behaviour).               */
/* ------------------------------------------------------------------------- */

/* Return a buffer to the context's packet-buffer pool. */
static int wlanFreeBuffer(WlanContext *ctx, void *buf)
{
    return sceKernelFreeVpl(ctx->vpl, buf);
}

/* Destroy the context's packet-buffer pool. */
static int wlanDeleteBufferPool(SceUID vpl)
{
    return sceKernelDeleteVpl(vpl);
}

/*
 * Stop and tear down the receive thread and its interrupt plumbing (inferred
 * name; retail 0x8dfc). Signals the thread to exit via the event flag, waits
 * for it, then
 * drains and cancels the receive mailbox and releases interrupt 8's handlers.
 * If the thread fails to exit within the timeout it is force-terminated and its
 * per-connection state block (hwDev+0x78..0xE7) is run through the optional
 * cleanup callback and zeroed. Returns 0.
 */
s32 wlanHwStopRxThread(void *hwDev)
{
    u8 *d = (u8 *)hwDev;
    WlanHwXfer *x = (WlanHwXfer *)(d + 0x0C);
    SceUID *pThread = (SceUID *)(d + 0xF0);
    u32 timeout = 10000;
    void *msg;
    s32 i;

    if (*pThread == 0) {
        *(s32 *)(d + 0xEC) = 0;
        return 0;
    }

    sceKernelSetEventFlag(x->evFlag, 16);
    *(s32 *)(d + 0xEC) = 0;

    if (sceKernelWaitThreadEnd(*pThread, &timeout) == (s32)0x800201A8) {
        void (*cleanup)(void *);

        sceKernelTerminateDeleteThread(*pThread);
        cleanup = *(void (**)(void *))(d + 0xBC);
        if (cleanup != NULL)
            cleanup(d);

        memset(d + 0x78, 0, 62);
        *(s32 *)(d + 0xB8) = 0;
        *(s32 *)(d + 0xBC) = 0;
        *(s32 *)(d + 0xC0) = 0;
        *(s32 *)(d + 0xC4) = 0;
        *(s32 *)(d + 0xC8) = 0;
        *(s32 *)(d + 0xCC) = 0;
        *(s32 *)(d + 0xD0) = 0;
        *(s32 *)(d + 0xD4) = 0;
        *(s32 *)(d + 0xD8) = 0;
        *(s32 *)(d + 0xDC) = 0;
        *(s32 *)(d + 0xE0) = 0;
        *(s32 *)(d + 0xE4) = 0;
    }

    sceKernelClearEventFlag(x->evFlag, ~16);
    sceKernelSignalSema(x->sema, 1);

    /* Bounded drain of any packets still queued on the receive mailbox. */
    i = 99;
    do {
        s32 r = sceKernelPollMbx(*(SceUID *)(d + 0xF8), &msg);
        if (r != 0) {
            if (r == (s32)0x800201B2)   /* mailbox empty */
                break;
        } else if (msg != NULL) {
            wlanFreeBuffer(*(WlanContext **)(d + 0xFC), msg);
        }
        i--;
    } while (i != 0);

    {
        int pending;
        sceKernelCancelReceiveMbx(*(SceUID *)(d + 0xF8), &pending);
    }
    sceKernelDisableSubIntr(8, 0);
    sceKernelDisableIntr(8);
    sceKernelReleaseSubIntrHandler(8, 0);
    sceKernelReleaseIntrHandler(8);
    *pThread = 0;
    return 0;
}

/*
 * Power the MSIF/WLAN clock domain down (inferred name; retail 0xae68): stop
 * the receive
 * thread, then assert reset and disable the I/O pads, clock and bus clock
 * before releasing reset. Mirror of wlanHwMsifPowerOn. Returns 0.
 */
s32 wlanHwMsifPowerOff(void *hwDev)
{
    wlanHwStopRxThread(hwDev);
    sceSysregMsifResetEnable(1);
    sceSysregMsifIoDisable(1);
    sceSysregMsifClkDisable(1);
    sceSysregMsifBusClockDisable(1);
    sceSysregMsifClkSelect(1, 0);
    sceSysregMsifDelaySelect(1, 4);
    sceSysregMsifResetDisable(1);
    return 0;
}

/*
 * Release a buffer chain anchored at the given 8-byte list head. The retail
 * body is empty (the chain is always drained before teardown); it is retained
 * for call-site fidelity and compiles away.
 */
static void wlanFreeBufferList(void *head)
{
    (void)head;
}

/*
 * Destroy the low-level device object (hwDev) and free it back to the context
 * pool. Deletes the device's event flags, semaphore, mailbox and DMA operation
 * before releasing the object's own storage.
 */
static void wlanDestroyHwDev(void *hwDev)
{
    WlanContext *ctx;

    if (hwDev == NULL)
        return;

    ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    sceKernelDeleteEventFlag(*(int *)((u8 *)hwDev + 0x10));
    sceKernelDeleteSema(*(SceUID *)((u8 *)hwDev + 0x0C));
    sceKernelDeleteEventFlag(*(int *)((u8 *)hwDev + 0xF4));
    sceKernelDeleteMbx(*(SceUID *)((u8 *)hwDev + 0xF8));
    sceKernelDmaOpFree(*(sceKernelDmaOperation **)((u8 *)hwDev + 0xE8));
    wlanFreeBuffer(ctx, hwDev);
}

/*
 * Tear the driver down: unregister the power event handler, stop the worker
 * thread, destroy the hardware object and release every buffer, the device
 * lock, the mailbox and the memory pool, then clear the global context.
 * The module is CANT_STOP, so the return value is not meaningful.
 */
s32 module_stop(SceSize args, void *argp)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1;

    (void)args; (void)argp;

    oldK1 = pspShiftK1();

    if (ctx != NULL) {
        SceUID vpl = ctx->vpl;   /* saved before ctx itself is freed */

        sceKernelUnregisterSysEventHandler(&g_wlanSysEvent);

        if (*(SceUID *)((u8 *)ctx + 0x168) > 0) {
            u32 msg[9];

            msg[2] = 0x80000005;   /* +0x08: worker "quit" command */
            msg[6] = 2;            /* +0x18 */

            if (*(SceUID *)((u8 *)ctx + 0x16C) > 0)
                sceKernelTerminateThread(*(SceUID *)((u8 *)ctx + 0x16C));

            sceKernelSendMbx(ctx->mbx, msg);
            sceKernelWaitThreadEnd(*(SceUID *)((u8 *)ctx + 0x168), NULL);
        }

        if (ctx->hwDev != NULL)
            wlanDestroyHwDev(ctx->hwDev);

        wlanFreeBuffer(ctx, *(void **)((u8 *)ctx + 0x154));
        wlanFreeBuffer(ctx, *(void **)((u8 *)ctx + 0x1C4));
        wlanFreeBufferList((u8 *)ctx + 0x1B4);
        wlanFreeBufferList((u8 *)ctx + 0x1BC);
        wlanFreeBuffer(ctx, *(void **)((u8 *)ctx + 0x13C));
        sceKernelDeleteSema(ctx->lock);
        sceKernelDeleteMbx(ctx->mbx);
        sceKernelFreeVpl(vpl, ctx);
        wlanDeleteBufferPool(vpl);
    }

    g_wlanCtx = NULL;
    pspSetK1(oldK1);
    return 0;
}

/* Reboot preparation: perform the normal teardown and report success. */
s32 module_reboot_before(SceSize args, void *argp)
{
    module_stop(args, argp);
    return 0;
}

s32 sceWlanDevIsPowerOn(void)
{
    WlanContext *ctx = g_wlanCtx;
    void *hw = ctx->hwDev;

    if (hw != NULL && (*(u32 *)hw & 1) != 0)
        return 1;

    return 0;
}

s32 sceWlanDevIsGameMode(void)
{
    return (s32)((g_wlanCtx->flags >> 11) & 1);
}

/*
 * Worker behind sceWlanGPPrevEstablishActive: under the device lock, and only
 * while the chip is in the GameMode-active state (flags masked by 0x3800 equal
 * 0x800), invoke the low-level device method at hwDev+0xE0 with the caller's
 * argument. A NULL method or a negative HW result is reported as INVALID_ARG.
 */
static s32 wlanGPPrevEstablishActiveLocked(WlanContext *ctx, void *arg)
{
    void *hw;
    s32 ret;

    wlanLock(ctx);
    hw = ctx->hwDev;

    if ((ctx->flags & 0x3800) != 0x800) {
        ret = SCE_WLAN_ERROR_NOT_IN_GAMEMODE;
    } else {
        s32 (*method)(void *, void *) =
            *(s32 (**)(void *, void *))((u8 *)hw + 0xE0);

        if (method == NULL)
            ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
        else {
            ret = method(hw, arg);
            if (ret < 0)
                ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
        }
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanGPPrevEstablishActive(void *arg)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1PtrOk(arg))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlanGPPrevEstablishActiveLocked(ctx, arg);

    pspSetK1(oldK1);
    return ret;
}

/*
 * Worker behind sceWlanGPGetOptData (NID 0x6D5C839E, a two-argument GameMode GP operation):
 * same shape as wlanGPPrevEstablishActiveLocked but dispatches the device method
 * at hwDev+0xE4 with two caller arguments.
 */
static s32 wlan6D5C839ELocked(WlanContext *ctx, void *arg1, void *arg2)
{
    void *hw;
    s32 ret;

    wlanLock(ctx);
    hw = ctx->hwDev;

    if ((ctx->flags & 0x3800) != 0x800) {
        ret = SCE_WLAN_ERROR_NOT_IN_GAMEMODE;
    } else {
        s32 (*method)(void *, void *, void *) =
            *(s32 (**)(void *, void *, void *))((u8 *)hw + 0xE4);

        if (method == NULL)
            ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
        else {
            ret = method(hw, arg1, arg2);
            if (ret < 0)
                ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
        }
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanGPGetOptData(void *arg1, void *arg2)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1PtrOk(arg1) || !pspK1PtrOk(arg2))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlan6D5C839ELocked(ctx, arg1, arg2);

    pspSetK1(oldK1);
    return ret;
}

/*
 * Worker behind sceWlanGPSend: under the lock, in the GameMode-active state and
 * only when the payload fits the chip's max frame length (hwDev+0x54C), hand the
 * frame to the device send method at hwDev+0xD4 as method(hwDev, chan, data,
 * size). The method's result is intentionally discarded - a successful enqueue
 * returns 0.
 */
static s32 wlanGPSendLocked(WlanContext *ctx, s32 chan, void *data, u32 size)
{
    void *hw;
    s32 ret;

    wlanLock(ctx);
    hw = ctx->hwDev;

    if ((ctx->flags & 0x3800) != 0x800) {
        ret = SCE_WLAN_ERROR_NOT_IN_GAMEMODE;
    } else if ((u32)(s32)*(const s16 *)((const u8 *)hw + 0x54C) < size) {
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    } else {
        s32 (*method)(void *, s32, void *, u32) =
            *(s32 (**)(void *, s32, void *, u32))((u8 *)hw + 0xD4);

        ret = 0;
        if (method != NULL)
            method(hw, chan, data, size);
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanGPSend(s32 chan, void *data, u32 size)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1DynBufOk(data, size))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlanGPSendLocked(ctx, chan, data, size);

    pspSetK1(oldK1);
    return ret;
}

s32 sceWlanDrv_driver_2519EAA7(void);

/*
 * Worker behind sceWlanGPRecv. In the GameMode-active state, and only when the
 * channel is below hwDev->maxChan (0x54A) and the buffer fits hwDev->maxLen
 * (0x54C), consult the send-throttle generator: while a token is open the call
 * is skipped (returns 0, nothing received), otherwise the device receive method
 * at hwDev+0xD8 is invoked as method(hwDev, chan, buf, size, outLen). The method
 * takes its fifth argument in $t0 and its result is discarded.
 */
static s32 wlanGPRecvLocked(WlanContext *ctx, s32 chan, void *buf, u32 size, void *outLen)
{
    u8 *hw;
    s32 ret;

    wlanLock(ctx);
    hw = (u8 *)ctx->hwDev;

    if ((ctx->flags & 0x3800) != 0x800) {
        ret = SCE_WLAN_ERROR_NOT_IN_GAMEMODE;
    } else if ((u32)chan >= (u32)(s32)*(const s16 *)(hw + 0x54A)
               || (u32)(s32)*(const s16 *)(hw + 0x54C) < size) {
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    } else if (sceWlanDrv_driver_2519EAA7() > 0) {
        ret = 0;
    } else {
        s32 (*method)(void *, s32, void *, u32, void *) =
            *(s32 (**)(void *, s32, void *, u32, void *))(hw + 0xD8);

        ret = 0;
        if (method != NULL)
            method(hw, chan, buf, size, outLen);
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanGPRecv(s32 chan, void *buf, u32 size, void *outLen)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1DynBufOk(buf, size) || !pspK1PtrOk(outLen))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlanGPRecvLocked(ctx, chan, buf, size, outLen);

    pspSetK1(oldK1);
    return ret;
}

s32 sceWlanGPRegisterCallback(SceUID cbId)
{
    WlanContext *ctx = g_wlanCtx;
    s32 ret = 0;

    if (cbId <= 0)
        return SCE_NET_WLAN_ERROR_INVALID_ARG;

    if (ctx->gpCallback <= 0)
        ctx->gpCallback = cbId;
    else
        ret = SCE_WLAN_ERROR_GP_CALLBACK_ALREADY_SET;

    return ret;
}

s32 sceWlanGPUnRegisterCallback(void)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 cbId = ctx->gpCallback;

    if (cbId > 0) {
        sceKernelCancelCallback(cbId);
        ctx->gpCallback = 0;
    }

    pspSetK1(oldK1);
    return 0;
}

/*
 * Worker behind sceWlanDrv_lib_81579D36: load a block of GameMode connection
 * parameters from the caller's struct into the device's GP register area. Only
 * valid while NOT in the GameMode-active state (else SCE_WLAN_ERROR_IN_GAMEMODE);
 * the five words at arg[0..4] and the two 4-byte fields at arg+0x14 / arg+0x18
 * are copied into hwDev at 0x574.. / 0x5D4 / 0x5E0.. / 0x5E4...
 */
static s32 wlan81579D36Locked(WlanContext *ctx, const u32 *arg)
{
    u8 *hw;
    s32 ret;

    wlanLock(ctx);
    hw = (u8 *)ctx->hwDev;

    if (ctx->flags & 0x800) {
        ret = SCE_WLAN_ERROR_IN_GAMEMODE;
    } else {
        const u8 *src = (const u8 *)arg;
        s32 i;

        *(u32 *)(hw + 0x574) = arg[0];
        *(u32 *)(hw + 0x578) = arg[1];
        *(u32 *)(hw + 0x57C) = arg[2];
        *(u32 *)(hw + 0x580) = arg[3];
        *(u32 *)(hw + 0x5D4) = arg[4];
        for (i = 0; i < 4; i++) {
            hw[0x5E0 + i] = src[0x14 + i];
            hw[0x5E4 + i] = src[0x18 + i];
        }
        ret = 0;
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanDrv_lib_81579D36(const void *arg)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1PtrOk(arg))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlan81579D36Locked(ctx, (const u32 *)arg);

    pspSetK1(oldK1);
    return ret;
}

/*
 * Worker behind sceWlanDrv_lib_5BAA1FE5: reset the device's GameMode receive
 * bookkeeping. Only valid while NOT in the GameMode-active state (else
 * SCE_WLAN_ERROR_IN_GAMEMODE). Stores the caller's value at hwDev+0x570, clears
 * the 64-byte slot table at hwDev+0x588 and the surrounding counters, and seeds
 * hwDev+0x5D0 from the context byte at +0xB2.
 */
static s32 wlan5BAA1FE5Locked(WlanContext *ctx, s32 arg)
{
    u8 *hw;
    s32 ret;

    wlanLock(ctx);
    hw = (u8 *)ctx->hwDev;

    if (ctx->flags & 0x800) {
        ret = SCE_WLAN_ERROR_IN_GAMEMODE;
    } else {
        *(s32 *)(hw + 0x570) = arg;
        memset(hw + 0x588, 0, 64);
        *(s32 *)(hw + 0x584) = 0;
        *(s16 *)(hw + 0x5C8) = 0;
        *(s16 *)(hw + 0x5CA) = 0;
        *(s32 *)(hw + 0x5CC) = 0;
        *(s32 *)(hw + 0x5DC) = 0;
        *(s32 *)(hw + 0x5D0) = *((const u8 *)ctx + 0xB2);
        *(s32 *)(hw + 0x5D8) = 0;
        ret = 0;
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanDrv_lib_5BAA1FE5(s32 arg)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret = wlan5BAA1FE5Locked(ctx, arg);

    pspSetK1(oldK1);
    return ret;
}

/*
 * Worker behind sceWlanDrv_lib_4C14BACA: read back the live GameMode status word
 * (hwDev+0x5CC) and flag halfword (hwDev+0x5CA) into the caller's 6-byte struct.
 * When the pending-bit field hwDev+0x5DC is 1, OR an extra bit into the flag at
 * the shift held in hwDev+0x54E. GameMode-active state required (else 0xD14).
 */
static s32 wlan4C14BACALocked(WlanContext *ctx, void *out)
{
    u8 *hw;
    s32 ret;

    wlanLock(ctx);
    hw = (u8 *)ctx->hwDev;

    if ((ctx->flags & 0x3800) != 0x800) {
        ret = SCE_WLAN_ERROR_NOT_IN_GAMEMODE;
    } else {
        u16 flag = *(u16 *)(hw + 0x5CA);

        *(u32 *)out = *(u32 *)(hw + 0x5CC);
        if (*(u32 *)(hw + 0x5DC) == 1)
            flag = (u16)(flag | (1 << *(s16 *)(hw + 0x54E)));
        *(u16 *)((u8 *)out + 4) = flag;
        ret = 0;
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanDrv_lib_4C14BACA(void *out)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1PtrOk(out))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlan4C14BACALocked(ctx, out);

    pspSetK1(oldK1);
    return ret;
}

/*
 * Worker behind sceWlanDrv_lib_2D0FAE4E: program the three GameMode channel
 * parameters at hwDev 0x568/0x56A/0x56C from the caller's three halfwords. The
 * middle value is clamped to 1023 when the context field at +0x1D8 reads 0x1000.
 * Only valid while NOT in the GameMode-active state (else 0xD82).
 */
static s32 wlan2D0FAE4ELocked(WlanContext *ctx, const u16 *arg)
{
    u8 *hw;
    s32 ret;

    wlanLock(ctx);
    hw = (u8 *)ctx->hwDev;

    if (ctx->flags & 0x800) {
        ret = SCE_WLAN_ERROR_IN_GAMEMODE;
    } else {
        u16 mid;

        *(u16 *)(hw + 0x568) = arg[0];
        if (*(u16 *)((u8 *)ctx + 0x1D8) == 0x1000)
            mid = 1023;
        else
            mid = arg[1];
        *(u16 *)(hw + 0x56A) = mid;
        *(u16 *)(hw + 0x56C) = arg[2];
        ret = 0;
    }

    wlanUnlock(ctx);
    return ret;
}

s32 sceWlanDrv_lib_2D0FAE4E(const void *arg)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1PtrOk(arg))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlan2D0FAE4ELocked(ctx, (const u16 *)arg);

    pspSetK1(oldK1);
    return ret;
}

/*
 * Worker behind sceWlanDrv_lib_56F467CA: read the three GameMode channel
 * parameters at hwDev 0x568/0x56A/0x56C back into the caller's three halfwords
 * (the getter counterpart of 2D0FAE4E). No state gate.
 */
static s32 wlan56F467CALocked(WlanContext *ctx, u16 *out)
{
    u8 *hw;

    wlanLock(ctx);
    hw = (u8 *)ctx->hwDev;
    out[0] = *(u16 *)(hw + 0x568);
    out[1] = *(u16 *)(hw + 0x56A);
    out[2] = *(u16 *)(hw + 0x56C);
    wlanUnlock(ctx);
    return 0;
}

s32 sceWlanDrv_lib_56F467CA(void *out)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 ret;

    if (!pspK1PtrOk(out))
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else
        ret = wlan56F467CALocked(ctx, (u16 *)out);

    pspSetK1(oldK1);
    return ret;
}

s32 sceWlanGetSwitchState(void)
{
    return (s32)(g_wlanCtx->switchState == 1);
}

/*
 * Report whether the system is in the wake-up state that enables WLAN: read the
 * Syscon wake-up request and return 1 when its low two bits equal 2, else 0 (or
 * the Syscon error if the query fails).
 */
s32 sceWlanDrv_lib_40B0AA4A(void)
{
    s32 oldK1 = pspShiftK1();
    u32 req[4];
    s32 ret = sceSysconGetWakeUpReq(req);

    if (ret >= 0)
        ret = ((req[0] & 3) == 2) ? 1 : 0;

    pspSetK1(oldK1);
    return ret;
}

/*
 * Store a 24-bit identifier into the device context (ctx+0x1D4). The top byte
 * must be clear; a value that does not fit is rejected.
 */
s32 sceWlanDrv_lib_8D5F551B(s32 id)
{
    WlanContext *ctx = g_wlanCtx;

    if ((u32)id & 0xFF000000u)
        return SCE_WLAN_ERROR_INVALID_ID;

    *(u32 *)((u8 *)ctx + 0x1D4) = (u32)id;
    return 0;
}

static s32 sub_1625c(void *hwDev, s32 a, s32 b, s32 c, s32 d);

/*
 * sub_b3ec (retail 0xb3ec): thin forwarder that passes its arguments straight
 * through to the chip worker sub_1625c.
 */
static s32 sub_b3ec(void *hwDev, s32 a, s32 b, s32 c, s32 d)
{
    return sub_1625c(hwDev, a, b, c, d);
}

/*
 * sceWlanSetFirm (NID 0x90E5530F, retail 0x3e78): forward a four-argument request to
 * the chip worker (via sub_b3ec), prepending the device object from the context.
 */
s32 sceWlanSetFirm(s32 arg0, s32 arg1, s32 arg2, s32 arg3)
{
    WlanContext *ctx = g_wlanCtx;

    return sub_b3ec(ctx->hwDev, arg0, arg1, arg2, arg3);
}

/*
 * Report the current WLAN state as a small code derived from the context flags:
 * GameMode (0x800) -> 3, wake-up pending (0x8) -> 2, attached (0x1) -> 4, else 1.
 */
s32 sceWlanDrv_driver_7DD3787C(void)
{
    u32 flags = g_wlanCtx->flags;

    if (flags & 0x800)
        return 3;
    if (flags & 0x8)
        return 2;
    return (flags & 0x1) ? 4 : 1;
}

/*
 * Set the one-shot value at ctx+0x1F4 (a positive limit/count). It may be set
 * only once: a non-positive argument is rejected, and a second set fails.
 */
s32 sceWlanDrv_lib_1AE1B369(s32 value)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 *slot = (s32 *)((u8 *)ctx + 0x1F4);
    s32 ret = 0;

    if (value <= 0)
        ret = SCE_NET_WLAN_ERROR_INVALID_ARG;
    else if (*slot > 0)
        ret = SCE_WLAN_ERROR_ALREADY_CONFIGURED;
    else
        *slot = value;

    pspSetK1(oldK1);
    return ret;
}

/* Clear the one-shot value set by sceWlanDrv_lib_1AE1B369. */
s32 sceWlanDrv_lib_4ADEA1CF(void)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();

    *(s32 *)((u8 *)ctx + 0x1F4) = 0;

    pspSetK1(oldK1);
    return 0;
}

/*
 * Store a 3-byte identifier (e.g. a GameMode group address) into ctx+0x178.
 * The index argument must be 0, and none of the three bytes may be zero.
 */
s32 sceWlanDrv_driver_EDD207B1(s32 index, const u8 *id)
{
    WlanContext *ctx = g_wlanCtx;
    u8 *slot;

    if (index != 0)
        return -1;
    if (id[0] == 0 || id[1] == 0 || id[2] == 0)
        return (s32)0x80000101;

    slot = (u8 *)ctx + 0x178;
    slot[0] = id[0];
    slot[1] = id[1];
    slot[2] = id[2];
    return 0;
}

/*
 * GameMode discover/send throttle state. sceWlanDrv_driver_2519EAA7 draws from a
 * GFSR(521,32) pool and gates on wall-clock seconds so a caller is granted a
 * "send now" token only occasionally and then held open for a base window. The
 * pool and the count/base parameters are seeded elsewhere; while count is 0 (not
 * seeded) the generator is inert and always denies.
 */
/* Firmware image descriptors (module data 0x134..0x140), filled by the image
 * loader: two blocks, each an address/length pair, streamed to the chip by the
 * firmware upload routine (0x16288). */
static const u8 *g_wlanFwBlockA;    /* module data +0x134 */
static s32 g_wlanFwBlockALen;       /* module data +0x138 */
static const u8 *g_wlanFwBlockB;    /* module data +0x13C */
static s32 g_wlanFwBlockBLen;       /* module data +0x140 */
static u32 g_wlanChipOpStart;       /* module data +0x144: sceKernelGetSystemTimeLow() captured when the current chip operation began */
static u32 g_gpChipTimeoutUs;       /* module data +0x148: chip op timeout (us), default 5,000,000 */
/* module data +0x14C: latched once (under the HAL lock) the first time a scan
 * turns up a beacon whose entry flag word (+8) has bit 0 set, so the worker is
 * told "scan has results" (message 0x80000010) exactly one time. Re-armed
 * (cleared to 0) by the GameMode start/stop handler (commands 769/770). */
static u32 g_wlanScanResultPosted;
static u32 g_gpThrottleCount;       /* module data +0x150: GFSR range / modulus  */
static u32 g_gpThrottleBase;        /* module data +0x154: window length (seconds) */
static u32 g_gpThrottleUntilA;      /* module data +0x15C: open-token deadline    */
static u32 g_gpThrottleNextB;       /* module data +0x160: earliest next draw      */
static u32 g_gpThrottleOpen;        /* module data +0x164: a token is currently open */
static u32 g_gpPool[521];           /* module data +0x168: GFSR state              */
static u32 g_gpPoolIdx;             /* module data +0x98C: GFSR read cursor         */
static u32 g_gpSeeded;              /* module data +0x158: pool-seeded-once flag    */

/*
 * Seed the GFSR(521,32) pool: build 17 words bit-by-bit from the top bit of an
 * LCG (x = x*0x5D588B65 + 1), expand to 521 words with the twist recurrence
 * table[i] = (table[i-17]<<23) ^ (table[i-16]>>9) ^ table[i-1], then warm up with
 * three full scramble passes. Leaves the read cursor at the last slot.
 */
static void gpPoolSeed(u32 seed)
{
    u32 word = 0;
    s32 i, j;

    for (i = 0; i < 17; i++) {
        for (j = 0; j < 32; j++) {
            seed = seed * 0x5D588B65u + 1;
            word = (word >> 1) | (seed & 0x80000000u);
        }
        g_gpPool[i] = word;
    }

    g_gpPool[16] = (g_gpPool[16] << 23) ^ (g_gpPool[0] >> 9) ^ g_gpPool[15];
    for (i = 17; i < 521; i++)
        g_gpPool[i] = (g_gpPool[i - 17] << 23) ^ (g_gpPool[i - 16] >> 9) ^ g_gpPool[i - 1];

    for (j = 0; j < 3; j++) {
        for (i = 0; i < 32; i++)
            g_gpPool[i] ^= g_gpPool[i + 489];
        for (i = 0; i < 489; i++)
            g_gpPool[i + 32] ^= g_gpPool[i];
    }

    g_gpPoolIdx = 520;
}

s32 sceWlanDrv_driver_2519EAA7(void)
{
    u32 sec, flags, idx, rnd;
    s32 granted = 0;

    if (g_gpThrottleCount == 0)
        return 0;

    /* wall-clock seconds = systime_us * 0x431BDE83 >> 32 >> 18 */
    sec = (u32)(((u64)sceKernelGetSystemTimeLow() * 0x431BDE83u) >> 32) >> 18;
    flags = sceKernelCpuSuspendIntr();

    if (g_gpThrottleOpen == 1) {
        if (sec < g_gpThrottleUntilA) {
            granted = 1;
            goto out;
        }
        g_gpThrottleUntilA = 0;
        g_gpThrottleOpen = 0;
    }

    if (sec >= g_gpThrottleNextB) {
        idx = g_gpPoolIdx + 1;
        g_gpPoolIdx = idx;
        if (idx >= 521) {
            s32 i;

            for (i = 0; i < 32; i++)
                g_gpPool[i] ^= g_gpPool[i + 489];
            for (i = 0; i < 489; i++)
                g_gpPool[i + 32] ^= g_gpPool[i];
            g_gpPoolIdx = 0;
        }

        idx = g_gpPoolIdx;
        rnd = (u32)(((u64)g_gpPool[idx] * 0xC7FFFFFDu) >> 32) >> 25;
        if (rnd < g_gpThrottleCount) {
            g_gpThrottleOpen = 1;
            g_gpThrottleUntilA = sec + g_gpThrottleBase;
            granted = 1;
        }
        g_gpThrottleNextB = sec + g_gpThrottleBase;
    }

out:
    sceKernelCpuResumeIntr(flags);
    return granted;
}

/*
 * sceWlanGetDropRate (NID 0xB6A9700D): read back the GameMode send-throttle
 * parameters configured by sceWlanSetDropRate.
 * Kernel-only (no K1 guard). Rejects null out-pointers.
 */
s32 sceWlanGetDropRate(u32 *outCount, u32 *outBase)
{
    if (outCount == NULL || outBase == NULL)
        return SCE_WLAN_ERROR_INVALID_PARAM;

    *outCount = g_gpThrottleCount;
    *outBase = g_gpThrottleBase;
    return 0;
}

/*
 * sceWlanSetDropRate (NID 0x325F7172): configure the GameMode send-throttle: a modulus (count, must be < 101) and a
 * window length in seconds (base). The GFSR pool is lazily seeded from the system
 * clock on the first call. The live parameter swap and the deadline reset run
 * with interrupts disabled. Kernel-only.
 */
s32 sceWlanSetDropRate(u32 count, u32 base)
{
    s32 flags;

    if (count >= 101)
        return SCE_WLAN_ERROR_INVALID_PARAM;

    if (g_gpSeeded == 0) {
        g_gpSeeded = 1;
        gpPoolSeed(sceKernelGetSystemTimeLow());
    }

    flags = sceKernelCpuSuspendIntr();
    g_gpThrottleCount = count;
    g_gpThrottleBase = base;
    g_gpThrottleUntilA = 0;
    g_gpThrottleNextB = 0;
    sceKernelCpuResumeIntr(flags);
    g_gpThrottleOpen = 0;

    return 0;
}

/* ------------------------------------------------------------------------- */
/* Device re-initialisation support: interrupt handlers, init-ready wait and  */
/* the full device power-down. Reached (and address-taken) only from          */
/* wlanHwReinit; kept non-static as WIP until that root is reversed.          */
/* ------------------------------------------------------------------------- */

/*
 * Top-level WLAN interrupt handler (retail 0xb56c). Registered on intr 8 by
 * wlanHwReinit with the device object as its argument. Under an interrupt
 * lock it peeks the controller's shared status word (a pointer kept at
 * hwDev+0x30): if its "sub-handler busy" bit (4) is clear it dispatches the
 * registered sub-interrupt handler, then always reports the interrupt as
 * handled (-1).
 */
int wlanHwIntrHandler(int intrNum, void *hwDev, int arg)
{
    u8 *d = hwDev;
    int flags = sceKernelCpuSuspendIntr();

    if ((*(volatile u16 *)*(void **)(d + 0x30) & 4) == 0)
        sceKernelCallSubIntrHandler(intrNum, 0, intrNum, arg);

    sceKernelCpuResumeIntr(flags);
    return -1;
}

/*
 * WLAN sub-interrupt handler (retail 0xb5f0). Reads the controller status
 * register, acknowledges by setting control bit 0x800, then wakes the device
 * event flag (hwDev+0x10) per pending cause: command-complete (status 0x1000)
 * -> bit 2; data ready (0x2000) -> bit 1, or bit 8 when the device advertises
 * the fast-path (flags2 bit 0) and both status bits 0x2 and 0x8 are set;
 * error/fault (0x4000) -> bit 4. Reports the interrupt as handled (-1).
 */
int wlanHwSubIntrHandler(int unused, void *hwDev)
{
    u8 *d = hwDev;
    vu32 *statReg = *(vu32 **)(d + 0x20);
    vu32 *ctrlReg = *(vu32 **)(d + 0x24);
    u32 st;
    int flags;

    (void)unused;
    flags = sceKernelCpuSuspendIntr();
    st = *statReg;
    *ctrlReg = *ctrlReg | 0x800;

    if (st & 0x1000)
        sceKernelSetEventFlag(*(SceUID *)(d + 0x10), 2);
    if (st & 0x2000) {
        if ((*(u32 *)(d + 8) & 1) && (st & 0xa) == 0xa)
            sceKernelSetEventFlag(*(SceUID *)(d + 0x10), 8);
        else
            sceKernelSetEventFlag(*(SceUID *)(d + 0x10), 1);
    }
    if (st & 0x4000)
        sceKernelSetEventFlag(*(SceUID *)(d + 0x10), 4);

    sceKernelCpuResumeIntr(flags);
    return -1;
}

/*
 * Wait for the controller to finish its power-on self-init (retail 0xb408).
 * Polls the one-byte MMIO status until it reports ready (0x80); a status read
 * error returns -3, a hard-fault code (0xC0) returns -1 and a soft-fault code
 * (0xC1) returns -2. On ready, reads back config register 36 to confirm the
 * link is alive: returns 0 on success, -3 if that read fails.
 */
s32 wlanHwWaitInitReady(void *hwDev)
{
    u8 *d = hwDev;
    WlanHwXfer *x = (WlanHwXfer *)(d + 0x0C);
    u8 buf;
    s32 r;

    for (;;) {
        if (wlanMmioReadStatus(x, &buf) < 0)
            return -3;
        if (buf == 0x80)
            break;
        if (buf == 0xC0)
            return -1;
        if (buf == 0xC1)
            return -2;
    }

    buf = 0;
    r = wlanHwRegRead(d, 36, &buf);
    return (r == 0) ? 0 : -3;
}

/*
 * Full device power-down (retail 0x9430). Stops the receive thread, gates the
 * MSIF/WLAN clock domain off (mirror of wlanHwMsifPowerOff), then, if the chip
 * is still powered (flags bit 0), cuts WLAN power at the syscon and clears the
 * power flag. Returns 0.
 */
__attribute__((noipa)) s32 wlanHwPowerDown(void *hwDev)
{
    wlanHwStopRxThread(hwDev);
    sceSysregMsifResetEnable(1);
    sceSysregMsifIoDisable(1);
    sceSysregMsifClkDisable(1);
    sceSysregMsifBusClockDisable(1);
    sceSysregMsifClkSelect(1, 0);
    sceSysregMsifDelaySelect(1, 4);
    sceSysregMsifResetDisable(1);

    if (*(u32 *)hwDev & 1) {
        sceSysconCtrlWlanPower(0);
        *(u32 *)hwDev &= ~1u;
    }
    return 0;
}

/*
 * Receive/bring-up thread body (retail 0x95c0). Created and started by
 * wlanHwCreateRxThread with a pointer to the device object as its single
 * argument word. It programs the controller's startup registers, reads the
 * chip descriptor and detects the chip variant (installing its method table),
 * then signals the creator through the device event flag (hwDev+0xF4): bit 1 =
 * up, bit 2 = failed. On success it runs the chip-specific service method
 * (hwDev+0xC4) until it returns, invokes the cleanup method (hwDev+0xBC), wipes
 * the descriptor + method table and exits the thread (status 0); on any failure
 * it signals bit 2 and exits with status 1.
 *
 * Build-clean (-Wall -Wextra -Werror); funcdiff vs retail 0x95c0 = semantically
 * equivalent (branch-sense and register allocation only).
 */
s32 wlanHwRxThread(SceSize args, void *argp)
{
    u8 *d = *(u8 **)argp;
    u8 buf[16];

    (void)args;

    wlanHwRegRead(d, 34, &buf[0]);              /* result discarded */
    buf[1] = 127;
    wlanHwRegWrite(d, 16, &buf[1]);
    wlanHwMsifClockGate(d, 1);

    if (wlanHwSetReg37Bit(d, 0) != 0)
        goto fail;

    buf[2] = 1;
    wlanHwRegWrite(d, 38, &buf[2]);

    if (wlanHwRegRead(d, 39, &buf[3]) >= 0) {
        u8 v = buf[3];
        if (v & 1) {
            buf[3] = (u8)(v & ~1u);
            if (wlanHwRegWrite(d, 39, &buf[3]) >= 0)
                *(u32 *)(d + 8) &= ~2u;
        } else {
            *(u32 *)(d + 8) &= ~2u;
        }
    }

    if (wlanHwRegRead(d, 35, &buf[4]) >= 0) {
        if ((s8)buf[4] < 0) {
            buf[4] = 1;
            wlanHwRegWrite(d, 40, &buf[4]);
        }
    }

    wlanHwReadChipDescriptor(d);

    if (wlanHwChipDetect(d) != 0)
        goto fail;

    sceKernelSetEventFlag(*(SceUID *)(d + 0xF4), 1);

    {
        s32 (*service)(void *) = *(s32 (**)(void *))(d + 0xC4);
        if (service != NULL)
            service(d);
    }
    {
        s32 (*cleanup)(void *) = *(s32 (**)(void *))(d + 0xBC);
        if (cleanup != NULL) {
            cleanup(d);
            *(s32 *)(d + 0xBC) = 0;
        }
    }

    memset(d + 0x78, 0, 62);
    *(s32 *)(d + 0xB8) = 0;
    *(s32 *)(d + 0xBC) = 0;
    *(s32 *)(d + 0xC0) = 0;
    *(s32 *)(d + 0xC4) = 0;
    *(s32 *)(d + 0xC8) = 0;
    *(s32 *)(d + 0xCC) = 0;
    *(s32 *)(d + 0xD0) = 0;
    *(s32 *)(d + 0xD4) = 0;
    *(s32 *)(d + 0xD8) = 0;
    *(s32 *)(d + 0xDC) = 0;
    *(s32 *)(d + 0xE0) = 0;
    *(s32 *)(d + 0xE4) = 0;

    sceKernelExitDeleteThread(0);
    return 0;

fail:
    sceKernelSetEventFlag(*(SceUID *)(d + 0xF4), 2);
    sceKernelExitDeleteThread(1);
    return 1;
}

/*
 * Create and start the receive/bring-up thread (retail 0xb6c4), called by
 * wlanHwReinit as wlanHwCreateRxThread(hwDev, priority, stackSize). It raises
 * the run flag (hwDev+0xEC), cancels the ready event flag (hwDev+0xF4) and drains
 * any packets still queued on the receive mailbox (hwDev+0xF8, bounded to 99),
 * then under an interrupt lock creates the thread entry wlanHwRxThread (name
 * "SceWlanHal", attr 0x100001) if one does not already exist, using priority 16
 * when the context requests the fast path (ctx flags bit 0x2000) or the caller's
 * priority otherwise. The thread is started with a pointer to the device object.
 * Returns the thread id, or -1 on create/start failure.
 *
 * Build-clean (-Wall -Wextra -Werror); funcdiff vs retail 0xb6c4 = semantically
 * equivalent (frame size and register allocation only).
 */
s32 wlanHwCreateRxThread(void *hwDev, s32 priority, SceSize stackSize)
{
    u8 *d = hwDev;
    void *msg;
    s32 i;
    int flags;

    *(s32 *)(d + 0xEC) = 1;
    sceKernelCancelEventFlag(*(SceUID *)(d + 0xF4), 0, NULL);

    /* Bounded drain of any packets still queued on the receive mailbox. */
    i = 99;
    do {
        s32 r = sceKernelPollMbx(*(SceUID *)(d + 0xF8), &msg);
        if (r != 0) {
            if (r == (s32)0x800201B2)   /* mailbox empty */
                break;
        } else if (msg != NULL) {
            wlanFreeBuffer(*(WlanContext **)(d + 0xFC), msg);
        }
        i--;
    } while (i != 0);

    flags = sceKernelCpuSuspendIntr();
    if (*(SceUID *)(d + 0xF0) == 0) {
        WlanContext *ctx = *(WlanContext **)(d + 0xFC);
        s32 prio = (ctx->flags & 0x2000) ? 16 : priority;

        *(SceUID *)(d + 0xF0) =
            sceKernelCreateThread("SceWlanHal",
                                  (SceKernelThreadEntry)wlanHwRxThread,
                                  prio, stackSize, 0x100001, NULL);
    }
    sceKernelCpuResumeIntr(flags);

    if (*(SceUID *)(d + 0xF0) < 0) {
        *(SceUID *)(d + 0xF0) = 0;
        return -1;
    }

    if (sceKernelStartThread(*(SceUID *)(d + 0xF0), 4, &hwDev) < 0)
        return -1;

    return *(SceUID *)(d + 0xF0);
}

/* ------------------------------------------------------------------------- */
/* Forward declarations for the chip method-table (DESC) callees and the      */
/* hardware-layer helpers they share; their bodies are defined further below.  */
/* ------------------------------------------------------------------------- */
static s32 sub_136b0(void *hwDev, void *frame, void *arg);
static s32 sub_16288(void *hwDev);
s32 sub_f434(void *hwDev, s32 arg);
static s32 sub_16784(void *hwDev, u32 *evt);
void sub_b398(void *buf, s32 len);
s32 sub_17014(void *hwDev, s32 cmd, u32 *out);
static s32 sub_13c1c(void *hwDev, s32 cmd, void *arg);
static s32 sub_16df4(void *hwDev, s32 cmd, void *arg);
static s32 sub_171d0(void *hwDev, void *msg, void *arg);
static s32 sub_13770(void *hwDev, void *buf, s32 len);
static void sub_156d0(void *hwDev);
static void sub_15cd8(void *hwDev);
static void sub_1582c(void *hwDev);
static s32 sub_168ec(void *hwDev);
s32 sub_cf00(void *hwDev);
s32 sub_8f80(void *hwDev, s32 mode);

/* ========================================================================= */
/* Chip method table (DESC vtable, retail 0x137f0..0x16198).                  */
/*                                                                            */
/* wlanHwChipDetect (0xba6c) installs twelve function pointers taken from the */
/* read-only DESC table at 0x18FC0 into the device object at hwDev+0xB8..0xE4 */
/* (DESC[0] is the chip-object constructor whose result lands at hwDev+0xB8;  */
/* the remaining eleven are the chip's service / command / transfer methods). */
/* The chip object itself is a separate structure allocated by the ctor; its  */
/* fields are reached here through byte offsets, like the device object.      */
/* ========================================================================= */

/*
 * DESC[1] (retail 0x137f0), installed at hwDev+0xBC as the chip cleanup method
 * and run by wlanHwRxThread on shutdown. Tears down the chip object at
 * hwDev+0xB8 built by the constructor (DESC[0], 0x15e08): deletes its two event
 * flags (chip+0x34 / chip+0x38) and two semaphores (chip+0x3C and the one
 * embedded at the head of chip+0x40's buffer), frees its four pool buffers
 * (chip+0x40 / +0x50 / +0x54 / +0x7C), then frees the chip object itself.
 */
static s32 wlanChipCleanup(void *hwDev)
{
    u8 *d = hwDev;
    u8 *chip = *(u8 **)(d + 0xB8);
    WlanContext *ctx;

    if (chip == NULL)
        return 0;

    sceKernelDeleteEventFlag(*(SceUID *)(chip + 0x38));
    sceKernelDeleteEventFlag(*(SceUID *)(chip + 0x34));
    sceKernelDeleteSema(*(SceUID *)(chip + 0x3C));
    sceKernelDeleteSema(**(SceUID **)(chip + 0x40));

    ctx = *(WlanContext **)(d + 0xFC);
    if (*(void **)(chip + 0x40) != NULL) {
        wlanFreeBuffer(ctx, *(void **)(chip + 0x40));
        *(void **)(chip + 0x40) = NULL;
    }
    if (*(void **)(chip + 0x50) != NULL) {
        wlanFreeBuffer(ctx, *(void **)(chip + 0x50));
        *(void **)(chip + 0x50) = NULL;
    }
    if (*(void **)(chip + 0x54) != NULL) {
        wlanFreeBuffer(ctx, *(void **)(chip + 0x54));
        *(void **)(chip + 0x54) = NULL;
    }
    if (*(void **)(chip + 0x7C) != NULL) {
        wlanFreeBuffer(ctx, *(void **)(chip + 0x7C));
        *(void **)(chip + 0x7C) = NULL;
    }

    return wlanFreeBuffer(ctx, chip);
}

/*
 * DESC[9] (retail 0x16118), installed at hwDev+0xE0 and invoked by the
 * sceWlanGPPrevEstablishActive worker. Linear-searches the peer table (an array
 * of record pointers at hwDev+0x55C, hwDev+0x54A entries) for the record whose
 * leading six bytes equal the supplied address, returning its index or -1.
 */
static s32 wlanChipGpLookupAddr(void *hwDev, const void *addr)
{
    u8 *d = hwDev;
    s32 count = *(s16 *)(d + 0x54A);
    s32 i;

    for (i = 0; i < count; i++) {
        u8 **tbl = *(u8 ***)(d + 0x55C);
        if (memcmp(tbl[i], addr, 6) == 0)
            return i;
    }

    return -1;
}

/*
 * DESC[10] (retail 0x16198), installed at hwDev+0xE4 and invoked by the
 * sceWlanGPGetOptData worker. Looks the address up in the same peer table;
 * on a hit, when the caller's buffer is large enough (out[0] >= 16) it copies
 * three per-peer words (record +0x08/+0x10/+0x14) into out[1..3]. Returns 0 on a
 * hit, -1 when the address is not present.
 */
static s32 wlanChipGpQueryAddr(void *hwDev, const void *addr, u32 *out)
{
    u8 *d = hwDev;
    s32 count = *(s16 *)(d + 0x54A);
    s32 i;

    for (i = 0; i < count; i++) {
        u8 **tbl = *(u8 ***)(d + 0x55C);
        if (memcmp(tbl[i], addr, 6) == 0) {
            if (out[0] >= 16) {
                u8 *e = tbl[i];
                out[1] = *(u32 *)(e + 0x08);
                out[2] = *(u32 *)(e + 0x10);
                out[3] = *(u32 *)(e + 0x14);
            }
            return 0;
        }
    }

    return -1;
}

/*
 * DESC[5] (retail 0x1520c), installed at hwDev+0xCC. Receive-path method: it
 * gates on the chip object's ready state (chip+0x30 == 1 -> nothing to do),
 * polls bit 1 of the receive event flag (chip+0x34) and clears it, then runs
 * the low-level receive helper (sub_136b0). On a successful receive (> 0) it
 * optionally reports per-frame metadata through the caller's two-halfword
 * buffer: out[0] = frame byte +2, out[1] = the signal level decoded from frame
 * byte +6 (-24 - ((~b & 0x1f) << 2)). Returns the receive length, or 0.
 */
static s32 wlanChipMethodCC(void *hwDev, u8 *frame, void *arg, u16 *out)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    u32 pollBits;
    s32 r;

    if (*(s32 *)(chip + 0x30) == 1)
        return 0;

    if (sceKernelPollEventFlag(*(SceUID *)(chip + 0x34), 2, SCE_KERNEL_EW_OR, &pollBits) < 0)
        return 0;

    sceKernelClearEventFlag(*(SceUID *)(chip + 0x34), ~2u);

    r = sub_136b0(hwDev, frame, arg);
    if (r <= 0)
        return 0;

    if (out != NULL) {
        s32 lvl = -24 - (((~(s32)frame[6]) & 0x1f) << 2);
        out[0] = frame[2];
        *(s16 *)(out + 1) = (s8)lvl;
    }

    return r;
}

/*
 * DESC[8] (retail 0x154f0), installed at hwDev+0xD8 and invoked (five args, the
 * fifth in $t0) by the sceWlanGPRecv worker. Under an interrupt lock it takes
 * the per-channel peer record (table at hwDev+0x55C, index chan), optionally
 * reports metadata through the caller's info buffer - gated on the buffer
 * capacity info[0] and, for the +0x10/+0x14 words, on the context id at
 * ctx+0x1D4 exceeding 0x1FFFF - clears bit 0 of the record's flags (record
 * +0x08), then copies size bytes of the received frame (record's buffer at
 * +0x18, offset 16) into the caller's buffer. Returns 0.
 */
static s32 wlanChipGpRecv(void *hwDev, s32 chan, void *buf, u32 size, u32 *info)
{
    u8 *d = hwDev;
    u8 *peer;
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    peer = (*(u8 ***)(d + 0x55C))[chan];

    if (info != NULL) {
        WlanContext *ctx = *(WlanContext **)(d + 0xFC);
        if (*(u32 *)((u8 *)ctx + 0x1D4) > 0x1FFFF) {
            if (info[0] >= 16) {
                info[2] = *(u32 *)(peer + 0x10);
                info[3] = *(u32 *)(peer + 0x14);
            }
        }
        if (info[0] >= 8)
            info[1] = *(u32 *)(peer + 0x08);
    }

    *(u32 *)(peer + 0x08) &= ~1u;
    memcpy(buf, *(u8 **)(peer + 0x18) + 16, size);
    sceKernelCpuResumeIntr(intr);

    return 0;
}

/*
 * Chip method +0xDC (retail 0x155dc): enable/disable a GP channel.
 *
 * The command selects one of the two channel-active bits in chip+0x78
 * (bit 0 for channel 0, bit 1 for channel 1): a positive command n enables
 * bit n, its one's-complement ~n disables it. Enabling a bit that was clear
 * also pokes the GP service thread via event flag bit 8 on the hwDev event
 * flag at hwDev+0x10; every other case (already in the requested state, or a
 * disable) only updates the field. Always returns 0.
 */
static s32 wlanChipGpSetEnable(void *hwDev, s32 cmd)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    u32 flags;

    if (cmd == 1) {
        flags = *(u32 *)(chip + 0x78);
        if (!(flags & 1)) {
            *(u32 *)(chip + 0x78) = flags | 1;
            sceKernelSetEventFlag(*(SceUID *)((u8 *)hwDev + 0x10), 8);
        }
    } else if (~cmd == 1) {
        flags = *(u32 *)(chip + 0x78);
        if (flags & 1)
            *(u32 *)(chip + 0x78) = flags & ~1u;
    } else if (cmd == 2) {
        flags = *(u32 *)(chip + 0x78);
        if (!(flags & 2)) {
            *(u32 *)(chip + 0x78) = flags | 2;
            sceKernelSetEventFlag(*(SceUID *)((u8 *)hwDev + 0x10), 8);
        }
    } else if (~cmd == 2) {
        flags = *(u32 *)(chip + 0x78);
        if (flags & 2)
            *(u32 *)(chip + 0x78) = flags & ~2u;
    }

    return 0;
}

/*
 * Chip method +0xB8 (retail 0x15e08): allocate and initialise the chip object.
 *
 * Carves a 324-byte chip record from the context VPL, zeroes it, then fills it
 * out: a 3076-byte command buffer (chip+0x40) whose first word holds a new
 * "SceWlanChipCmdLock" semaphore; a "SceWlanChipCommLock" semaphore (chip+0x3C);
 * "SceWlanChipHostEvent" / "SceWlanChipCardEvent" event flags (chip+0x34 /
 * chip+0x38); two more buffers of 4564 and 2370 bytes (chip+0x50 / chip+0x54);
 * the back-pointer to hwDev (chip+0x44); and both GP channel-active bits in
 * chip+0x78. Also primes the shared chip-op timeout to 5,000,000 us. Returns the
 * chip object, or NULL if the record or command buffer could not be allocated
 * (the record is freed on the latter failure). Mirrors wlanChipCleanup.
 */
static void *wlanChipCreate(void *hwDev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    u8 *chip;
    u8 *cmdBuf;

    chip = wlanTryAllocateBuf(ctx, 324);
    if (chip == NULL)
        return NULL;

    memset(chip, 0, 324);
    *(void **)chip = NULL;

    cmdBuf = wlanTryAllocateBuf(*(WlanContext **)((u8 *)hwDev + 0xFC), 3076);
    if (cmdBuf == NULL) {
        wlanFreeBuffer(*(WlanContext **)((u8 *)hwDev + 0xFC), chip);
        return NULL;
    }
    *(void **)(chip + 0x40) = cmdBuf;

    *(SceUID *)cmdBuf        = sceKernelCreateSema("SceWlanChipCmdLock", 1, 1, 1, NULL);
    *(SceUID *)(chip + 0x3C) = sceKernelCreateSema("SceWlanChipCommLock", 1, 1, 1, NULL);
    *(SceUID *)(chip + 0x34) = sceKernelCreateEventFlag("SceWlanChipHostEvent", 0x201, 0, NULL);
    *(SceUID *)(chip + 0x38) = sceKernelCreateEventFlag("SceWlanChipCardEvent", 0x201, 0, NULL);

    *(void **)(chip + 0x50) = wlanTryAllocateBuf(*(WlanContext **)((u8 *)hwDev + 0xFC), 4564);
    *(void **)(chip + 0x54) = wlanTryAllocateBuf(*(WlanContext **)((u8 *)hwDev + 0xFC), 2370);

    *(u32 *)(chip + 0x78) |= 3;
    g_gpChipTimeoutUs = 5000000;
    *(void **)(chip + 0x44) = hwDev;
    *(u32 *)(chip + 0x7C) = 0;

    return chip;
}

/*
 * Chip method +0xC0 (retail 0x15f5c): reset the chip and wait for it to come
 * ready. Drives registers 0x5A/0x5C/0x5E to 0xFF, then (unless chip+0x00 bit 0
 * is already set) waits on the HostEvent flag for bit 0x80 with a 100 ms timeout,
 * retrying on timeout up to five times before giving up with -1; any time the
 * chip+0x00 ready bit is seen set it proceeds. Then it clears HostEvent bit 0x80,
 * runs sub_16288 (bailing with -1 on error), waits 20 ms, drives the same three
 * registers to 0x7F, runs sub_f434, waits 100 ms and returns 0.
 */
static s32 wlanChipMethodC0(void *hwDev)
{
    u8 *chip;
    u8 val = 0xFF;
    s32 count = 0;
    u32 pat = 0;

    wlanHwRegWrite(hwDev, 0x5A, &val);
    wlanHwRegWrite(hwDev, 0x5C, &val);
    wlanHwRegWrite(hwDev, 0x5E, &val);

    chip = *(u8 **)((u8 *)hwDev + 0xB8);

    while (!(*(u32 *)chip & 1)) {
        u32 timeout = 100000;
        s32 r = sceKernelWaitEventFlag(*(SceUID *)(chip + 0x34), 0x80,
                                       SCE_KERNEL_EW_OR, &pat, &timeout);
        if (r == 0)
            break;
        if (r == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT && count >= 4)
            return -1;
        count++;
    }

    sceKernelClearEventFlag(*(SceUID *)(chip + 0x34), ~0x80u);
    if (sub_16288(hwDev) < 0)
        return -1;

    sceKernelDelayThread(20000);

    val = 0x7F;
    wlanHwRegWrite(hwDev, 0x5E, &val);
    wlanHwRegWrite(hwDev, 0x5C, &val);
    wlanHwRegWrite(hwDev, 0x5A, &val);

    sub_f434(hwDev, 0);
    sceKernelDelayThread(100000);

    return 0;
}

/*
 * Chip method +0xC4 (retail 0x13a40): the chip interrupt-service loop. While
 * the device is running (hwDev+0xEC != 0) it fetches the next pending event
 * word via sub_16784; a read error is treated as event bit 0x10 (unless the
 * context flag 0x1000 is set, in which case it just re-checks the run flag).
 * Each event bit is then serviced independently, in order 0x10, 0x2, 0x8, 0x1,
 * 0x4:
 *   0x10 - chip fault: sub_cf00.
 *   0x02 - command-complete: if chip+0x00 bit 2 is set run sub_156d0, signal
 *          HostEvent bit 2 and run sub_1582c; otherwise signal HostEvent bit 2
 *          and, if GP channel 0 is active (chip+0x78 bit 0), disable it, post a
 *          0x80000001 fault message to the worker mailbox (freeing it if the
 *          send fails) and re-enable it.
 *   0x08 - reset request: sub_168ec then drive register 0x54 to 0xF7.
 *   0x01 - signal HostEvent bit 1.
 *   0x04 - signal HostEvent bit 4.
 * Returns 0 when the run flag clears.
 */
static s32 wlanChipMethodC4(void *hwDev)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    u8 regval;

    while (*(u32 *)((u8 *)hwDev + 0xEC) != 0) {
        u32 evt = 0;
        s32 r = sub_16784(hwDev, &evt);

        if (r < 0) {
            if (ctx->flags & 0x1000)
                continue;
            evt = 0x10;
        }

        if (evt & 0x10)
            sub_cf00(hwDev);

        if (evt & 0x2) {
            if (*(u32 *)chip & 4) {
                sub_156d0(hwDev);
                sceKernelSetEventFlag(*(SceUID *)(chip + 0x34), 2);
                sub_1582c(hwDev);
            } else {
                sceKernelSetEventFlag(*(SceUID *)(chip + 0x34), 2);
                if (*(u32 *)(chip + 0x78) & 1) {
                    u32 *msg;
                    wlanChipGpSetEnable(hwDev, -2);
                    msg = wlanTryAllocateBuf(ctx, 36);
                    if (msg != NULL) {
                        msg[2] = 0x80000001u;
                        msg[6] = 0;
                        if (sceKernelSendMbx(ctx->mbx, msg) != 0)
                            wlanFreeBuffer(ctx, msg);
                    }
                    wlanChipGpSetEnable(hwDev, 1);
                }
            }
        }

        if (evt & 0x8) {
            sub_168ec(hwDev);
            regval = 0xF7;
            wlanHwRegWrite(hwDev, 0x54, &regval);
        }

        if (evt & 0x1)
            sceKernelSetEventFlag(*(SceUID *)(chip + 0x34), 1);

        if (evt & 0x4)
            sceKernelSetEventFlag(*(SceUID *)(chip + 0x34), 4);
    }

    return 0;
}

/*
 * Rate/channel code table (rodata), indexed by the context channel selector
 * (ctx+0xAC) when building a GameMode transmit header. Values are small so
 * only the low byte of each word is used.
 */
static const u32 g_gpRateTable[6] = { 0, 2, 4, 0x0B, 0x16, 0x2C };

/*
 * Chip method +0xD4 (retail 0x152ec): build and queue a GameMode transmit
 * frame. The chip send buffer (chip+0x54) receives a 40-byte header followed
 * by the caller's payload. Runs with interrupts suspended. The second argument
 * is unused by this path. Layout:
 *   [0]      = 1, [1..3] = 0
 *   [4..6]   = 24-bit tag: bit16 = (ctx+0xA8 == 1), bits12..15 = ctx+0xCC & 0xF,
 *              bits0..7 = rate code g_gpRateTable[ctx+0xAC]
 *   [7]      = 0
 *   [8]      = 0x18 (header length), [9..11] = 0
 *   [12..13] = (bodyLen - 8) little-endian  (bodyLen = u16 at hwDev+0x54C)
 *   [14..19] = source MAC  (hwDev+0x550..0x555)
 *   [24..29] = source MAC  (hwDev+0x550..0x555)
 *   [30..35] = our MAC     (ctx->etherAddr)
 *   [36..37] = EtherType 0x88C8 (big-endian), [38..39] = 0
 *   [40..]   = payload (memcpy of payload/payloadLen)
 * Then records the aligned frame length ((s16 bodyLen + 19) & ~3) in chip+0x4C
 * and hands the frame to sub_b398 before restoring interrupts. Returns 0.
 */
static s32 wlanChipMethodD4(void *hwDev, s32 arg1, const void *payload, u32 payloadLen)
{
    u8 *chip;
    u8 *buf;
    WlanContext *ctx;
    s32 bodyLen;
    s32 alignedLen;
    u32 lenU;
    u32 tag;
    s32 intr;
    const u8 *srcMac;

    (void)arg1;

    intr = sceKernelCpuSuspendIntr();
    chip = *(u8 **)((u8 *)hwDev + 0xB8);
    buf = *(u8 **)(chip + 0x54);
    bodyLen = *(s16 *)((u8 *)hwDev + 0x54C);
    alignedLen = (bodyLen + 19) & ~3;
    memset(buf, 0, alignedLen);
    ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);

    buf[0] = 1;
    buf[1] = 0;
    buf[2] = 0;
    buf[3] = 0;

    tag = ((u32)(*(u32 *)((u8 *)ctx + 0xA8) == 1) << 16)
        | ((*(u32 *)((u8 *)ctx + 0xCC) & 0xF) << 12)
        | (u8)g_gpRateTable[*(u32 *)((u8 *)ctx + 0xAC)];
    buf[8] = 0x18;
    buf[4] = (u8)tag;
    buf[5] = (u8)(tag >> 8);
    buf[6] = (u8)(tag >> 16);
    buf[7] = 0;
    buf[9] = 0;
    buf[10] = 0;
    buf[11] = 0;

    lenU = *(u16 *)((u8 *)hwDev + 0x54C);
    buf[12] = (u8)(lenU - 8);
    buf[13] = (u8)((lenU - 8) >> 8);

    srcMac = (const u8 *)hwDev + 0x550;
    __builtin_memcpy(buf + 14, srcMac, 4);
    buf[18] = srcMac[4];
    buf[19] = srcMac[5];

    __builtin_memcpy(buf + 24, srcMac, 4);
    buf[28] = srcMac[4];
    buf[29] = srcMac[5];

    __builtin_memcpy(buf + 30, ctx->etherAddr, 4);
    buf[34] = ctx->etherAddr[4];
    buf[35] = ctx->etherAddr[5];

    buf[36] = 0x88;
    buf[37] = 0xC8;
    buf[38] = 0;
    buf[39] = 0;

    memcpy(buf + 40, payload, payloadLen);

    *(s32 *)(chip + 0x4C) = alignedLen;
    sub_b398(buf, alignedLen);
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/*
 * Chip method +0xD0 (retail 0x14c90): submit a command to the chip and wait
 * for its completion, translating the chip's internal status into a driver
 * return code. Two command codes are handled specially:
 *   0x80000002 - release the command lock semaphore and return 0.
 *   0x00000501 - set the per-op chip timeout (g_gpChipTimeoutUs) from *arg, or
 *                reset it to the 5,000,000 us default when arg is NULL; return 0.
 * Otherwise, when chip+0x00 bit 1 is set it first runs sub_17014 (which may set
 * a local follow-up flag). If chip+0x00 bit 2 is clear the command is issued
 * synchronously via sub_13c1c; if set, the command/arg are latched into
 * chip+0x58/+0x5C, HostEvent bit 0x100 is raised, and the method waits on
 * HostEvent bit 0x200 in 1-second slices up to g_gpChipTimeoutUs (bailing out
 * early with WAIT_TIMEOUT if ctx flag 0x3000 appears), then reads the chip
 * status from chip+0x60. The status is dispatched: 0 -> sub_16df4; <0 ->
 * release the command lock; HostEvent bits 0x300/0x400 are cleared around this.
 * A non-timeout result with the follow-up flag set issues a 12-byte keepalive
 * (sub_13c1c then sub_16df4). Finally the status is mapped to a return code.
 */
static s32 wlanChipMethodD0(void *hwDev, s32 cmd, void *arg)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    WlanContext *ctx;
    s32 ret = 0;
    u32 followUp = 0;
    u32 timeout;
    u16 keepAlive[6];
    u32 st;

    if (cmd == (s32)0x80000002) {
        sceKernelSignalSema(*(SceUID *)(*(void **)(chip + 0x40)), 1);
        return 0;
    }
    ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    if (cmd == 0x501) {
        if (arg != NULL)
            g_gpChipTimeoutUs = *(u32 *)arg;
        else
            g_gpChipTimeoutUs = 5000000;
        return 0;
    }

    st = *(u32 *)chip;
    if (st & 2)
        sub_17014(hwDev, cmd, &followUp);

    if (!(st & 4)) {
        ret = sub_13c1c(hwDev, cmd, arg);
    } else {
        u32 us = g_gpChipTimeoutUs;

        *(void **)(chip + 0x5C) = arg;
        *(s32 *)(chip + 0x58) = cmd;
        sceKernelSetEventFlag(*(SceUID *)(chip + 0x34), 0x100);

        if (us != 0) {
            for (;;) {
                if (1000000u < us) {
                    us -= 1000000;
                    timeout = 1000000;
                } else {
                    timeout = us;
                    us = 0;
                }
                ret = sceKernelWaitEventFlag(*(SceUID *)(chip + 0x34), 0x200,
                                             SCE_KERNEL_EW_OR, NULL, &timeout);
                if (ret == 0 && timeout != 0)
                    break;
                if (ctx->flags & 0x3000) {
                    ret = (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT;
                    break;
                }
                if (us == 0)
                    break;
            }
        }

        sceKernelClearEventFlag(*(SceUID *)(chip + 0x34), ~0x300u);
        if (ret != 0)
            return ret;
        ret = *(s32 *)(chip + 0x60);
    }

    /* dispatch on the command status */
    if (ret == 0) {
        ret = sub_16df4(hwDev, cmd, arg);
    } else if (ret < 0) {
        sceKernelSignalSema(*(SceUID *)(*(void **)(chip + 0x40)), 1);
    }

    sceKernelClearEventFlag(*(SceUID *)(chip + 0x34), ~0x400u);

    if (ret != (s32)0xFFFFF830 && followUp != 0) {
        keepAlive[0] = 1;
        if (sub_13c1c(hwDev, 12, keepAlive) == 0)
            sub_16df4(hwDev, 12, keepAlive);
    }

    /* translate the chip status code into the driver return value */
    if ((u32)ret < 2)
        ret = 0;
    else if (ret == 2)
        ret = -6;
    else if (ret == 3)
        ret = -7;
    else if (ret == -2)
        ret = -3;
    else if (ret == (s32)0xFFFFF830)
        ret = -5;
    else
        ret = -1;

    return ret;
}

/* module data +0x12c: consecutive-failure backoff counter for the reliable
 * GameMode send path; force-sends once it reaches 6 and resets on a send. */
static u32 g_gpSendBackoff;

/*
 * Chip method +0xC8 (retail 0x14f30): reliable GameMode transmit. The caller
 * supplies the frame buffer (payload already placed at offset 24) and its
 * payload length. The 24-byte header is built in place (same tag/rate scheme
 * as wlanChipMethodD4, padded to a 46-byte minimum payload), the destination
 * MAC at buf[24..29] is mirrored into buf[14..19], then the method waits for a
 * clear-to-send ack on HostEvent bit 1 (10,000 us slices, up to 10 tries,
 * aborting if hwDev+0x5E8 becomes 1). On ack - or after 6 consecutive give-ups
 * tracked in g_gpSendBackoff - it queues the frame (sub_b398) and submits it
 * (sub_13770), returning 0; otherwise it returns -1. For chip revisions
 * 0x1b11/0x1b18 with context flag 8 set and a negative buf[24], a fixed rate
 * code (table entry 4) is used instead of the per-context rate.
 */
static s32 wlanChipMethodC8(void *hwDev, void *buf, u32 len)
{
    u8 *b = (u8 *)buf;
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    u32 maxLen = (len < 46) ? 46 : len;
    s32 alignedLen = (s32)((maxLen + 27) & ~3u);
    s32 submitLen = (s32)(maxLen + 24);
    u16 rev;
    u8 rateByte;
    u32 tag;
    s32 retries;
    s32 gotAck;

    memset(b, 0, 24);
    if (len < 46)
        memset(b + len + 24, 0, 46 - len);

    b[0] = 1;
    b[1] = 0;
    b[2] = 0;
    b[3] = 0;

    rev = *(u16 *)((u8 *)hwDev + 0x7C);
    if ((rev == 0x1b11 || rev == 0x1b18) && (ctx->flags & 8) && (s8)b[24] < 0) {
        rateByte = (u8)g_gpRateTable[4];
    } else {
        rateByte = (u8)g_gpRateTable[*(u32 *)((u8 *)ctx + 0xAC)];
    }
    tag = ((u32)(*(u32 *)((u8 *)ctx + 0xA8) == 1) << 16)
        | ((*(u32 *)((u8 *)ctx + 0xCC) & 0xF) << 12)
        | rateByte;
    b[5] = (u8)(tag >> 8);
    b[6] = (u8)(tag >> 16);
    b[4] = (u8)tag;

    b[8] = 0x18;
    b[13] = (u8)(maxLen >> 8);
    b[7] = 0;
    b[9] = 0;
    b[10] = 0;
    b[11] = 0;
    b[12] = (u8)maxLen;

    /* mirror the destination MAC from buf[24..29] into buf[14..19] */
    __builtin_memcpy(b + 14, b + 24, 4);
    b[18] = b[28];
    b[19] = b[29];

    retries = 0;
    gotAck = 0;
    for (;;) {
        u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
        u32 timeout = 10000;
        u32 outbits;
        s32 r;

        retries++;
        r = sceKernelWaitEventFlag(*(SceUID *)(chip + 0x34), 1,
                                   SCE_KERNEL_EW_OR, &outbits, &timeout);
        if (r >= 0) {
            sceKernelClearEventFlag(*(SceUID *)(chip + 0x34), ~1u);
            gotAck = 1;
            break;
        }
        if (*(u32 *)((u8 *)hwDev + 0x5E8) == 1)
            return -1;
        if (retries >= 10)
            break;
    }

    if (!gotAck) {
        u32 cnt = g_gpSendBackoff;
        if (cnt < 6) {
            g_gpSendBackoff = cnt + 1;
            return -1;
        }
    }
    if (*(u32 *)((u8 *)hwDev + 0x5E8) == 1)
        return -1;

    sub_b398(b, alignedLen);
    g_gpSendBackoff = 0;
    sub_13770(hwDev, b, submitLen);
    return 0;
}

/* ========================================================================= */
/* Hardware-layer and chip-engine bodies: controller reinit and chip detect,  */
/* the DESC method-table callees and the helpers they share.                  */
/* ========================================================================= */
/*
 * Static interrupt-handler descriptor passed as the fifth argument of
 * sceKernelRegisterIntrHandler (retail rodata 0x18F9C, whose callback block
 * lives at 0x18F70). The block advertises its size (44 bytes) and leaves every
 * optional callback NULL.
 */
static const SceIntrCb g_wlanIntrCb = { .size = 0x2c };
static const SceIntrHandler g_wlanIntrHandler = { 0xc, 2, (void *)&g_wlanIntrCb };

/*
 * Reinitialise the WLAN controller (retail 0x91A8). When the chip is already
 * powered (device flags bit0 set) it tears the receive path down and performs a
 * full MSIF power-off; otherwise it leaves MSIF off and brings chip power up.
 * The common tail pulses the device reset line, reprograms the controller and
 * status registers, reinstalls the interrupt handlers, waits for the chip to
 * report ready, starts the receive thread and blocks on the bring-up event flag.
 * Returns 0 on success, or -1 after powering the device back down on failure.
 */
static s32 wlanHwReinit(void *hwDev)
{
    u8 *d = hwDev;
    vu32 *reg24;
    vu32 *reg28;
    u32 buf = 0;
    s32 intr;
    s32 ret;

    if (*(u32 *)d & 1) {
        wlanHwStopRxThread(hwDev);
        sceSysregMsifResetEnable(1);
        sceSysregMsifIoDisable(1);
        sceSysregMsifClkDisable(1);
        sceSysregMsifBusClockDisable(1);
        sceSysregMsifClkSelect(1, 0);
        sceSysregMsifDelaySelect(1, 4);
        sceSysregMsifResetDisable(1);
    } else {
        sceSysregMsifResetEnable(1);
        sceSysregMsifIoDisable(1);
        sceSysregMsifClkDisable(1);
        sceSysregMsifBusClockDisable(1);
        sceSysregMsifClkSelect(1, 0);
        sceSysregMsifDelaySelect(1, 4);
        sceSysregMsifResetDisable(1);
        if ((*(u32 *)d & 1) == 0) {
            sceSysconCtrlWlanPower(1);
            *(u32 *)d |= 1;
            sceKernelDelayThread(20000);
        }
    }

    sceSysconResetDevice(4, 1);
    sceKernelDelayThread(100000);
    sceSysconResetDevice(4, 0);
    sceKernelDisableIntr(8);

    sceSysregMsifResetEnable(1);
    sceSysregMsifClkSelect(1, 0);
    sceSysregMsifDelaySelect(1, 4);
    sceSysregMsifBusClockEnable(1);
    sceSysregMsifClkEnable(1);
    sceSysregMsifIoEnable(1);
    sceSysregMsifResetDisable(1);

    intr = sceKernelCpuSuspendIntr();
    reg24 = *(vu32 **)(d + 0x24);
    reg28 = *(vu32 **)(d + 0x28);
    *reg24 |= 0x2020;
    *reg28 |= 0x10000;
    *(u32 *)(d + 8) |= 4;
    *reg28 |= 0x20;
    *(u32 *)(d + 8) |= 8;
    *reg28 |= 0x400;
    sceKernelCpuResumeIntrWithSync(intr);

    sceKernelRegisterIntrHandler(8, 2, (void *)wlanHwIntrHandler, hwDev,
                                 (SceIntrHandler *)&g_wlanIntrHandler);
    sceKernelRegisterSubIntrHandler(8, 0, (void *)wlanHwSubIntrHandler, hwDev);
    sceKernelEnableIntr(8);
    sceKernelEnableSubIntr(8, 0);
    sceKernelClearEventFlag(*(SceUID *)(d + 0x10), 0);
    sceKernelCancelSema(*(SceUID *)(d + 0x0C), 1, NULL);

    ret = wlanHwWaitInitReady(hwDev);
    if (ret < 0)
        goto fail;
    ret = wlanHwCreateRxThread(hwDev, 39, 2048);
    if (ret < 0)
        goto fail;
    sceKernelWaitEventFlag(*(SceUID *)(d + 0xF4), 3, 17, &buf, NULL);
    if (buf & 2)
        goto fail;
    return 0;

fail:
    wlanHwPowerDown(hwDev);
    return -1;
}

/*
 * Read-only chip-method descriptor table (retail rodata 0x18FC0): the chip
 * object constructor (DESC[0]) followed by the eleven chip service methods, in
 * the order the table stores them. wlanHwChipDetect copies these pointers into
 * the device object's method slots at hwDev+0xB8..0xE4.
 */
static void * const g_wlanChipDesc[12] = {
    (void *)wlanChipCreate,       /* 0x15e08 ctor  -> hwDev+0xB8 (result) */
    (void *)wlanChipCleanup,      /* 0x137f0       -> hwDev+0xBC */
    (void *)wlanChipMethodC0,     /* 0x15f5c       -> hwDev+0xC0 */
    (void *)wlanChipMethodC4,     /* 0x13a40       -> hwDev+0xC4 */
    (void *)wlanChipMethodC8,     /* 0x14f30       -> hwDev+0xC8 */
    (void *)wlanChipMethodCC,     /* 0x1520c       -> hwDev+0xCC */
    (void *)wlanChipMethodD0,     /* 0x14c90       -> hwDev+0xD0 */
    (void *)wlanChipMethodD4,     /* 0x152ec       -> hwDev+0xD4 */
    (void *)wlanChipGpRecv,       /* 0x154f0       -> hwDev+0xD8 */
    (void *)wlanChipGpLookupAddr, /* 0x16118       -> hwDev+0xE0 */
    (void *)wlanChipGpQueryAddr,  /* 0x16198       -> hwDev+0xE4 */
    (void *)wlanChipGpSetEnable,  /* 0x155dc       -> hwDev+0xDC */
};

/*
 * The (idVendor, idProduct, chipRevision) triples this driver supports (retail
 * rodata 0x18FA8); a device matches an entry when all three halfwords agree.
 */
static const u16 g_wlanChipMatch[4][3] = {
    { 0x0011, 0x0001, 0x0001 },
    { 0x0011, 0x0001, 0x1b18 },
    { 0x0011, 0x0002, 0x1b11 },
    { 0x0011, 0x0002, 0x0b11 },
};

/*
 * wlanHwChipDetect (retail 0xba6c): identify the attached WLAN chip and, on a
 * match, build its command object and bind its method table. The device's
 * reported (vendor, product, revision) at hwDev+0x78/0x7A/0x7C is matched
 * against g_wlanChipMatch; on the first hit the chip constructor (DESC[0]) runs
 * and its result plus the eleven method pointers are installed into
 * hwDev+0xB8..0xE4. A legacy 0x0b11 revision is finally normalised to 0x1b11.
 * Returns 0 when a supported chip was found, -1 otherwise.
 */
static s32 wlanHwChipDetect(void *hwDev)
{
    u8 *d = hwDev;
    s32 ret = -1;
    s32 i;

    for (i = 0; i < 4; i++) {
        if (g_wlanChipMatch[i][0] == *(u16 *)(d + 0x78)
         && g_wlanChipMatch[i][1] == *(u16 *)(d + 0x7A)
         && g_wlanChipMatch[i][2] == (*(u16 *)(d + 0x7C) & 0xffff)) {
            *(void **)(d + 0xB8) = ((void *(*)(void *))g_wlanChipDesc[0])(hwDev);
            *(void **)(d + 0xBC) = g_wlanChipDesc[1];
            *(void **)(d + 0xC0) = g_wlanChipDesc[2];
            *(void **)(d + 0xC4) = g_wlanChipDesc[3];
            *(void **)(d + 0xC8) = g_wlanChipDesc[4];
            *(void **)(d + 0xCC) = g_wlanChipDesc[5];
            *(void **)(d + 0xD0) = g_wlanChipDesc[6];
            *(void **)(d + 0xD4) = g_wlanChipDesc[7];
            *(void **)(d + 0xD8) = g_wlanChipDesc[8];
            *(void **)(d + 0xDC) = g_wlanChipDesc[11];
            *(void **)(d + 0xE0) = g_wlanChipDesc[9];
            *(void **)(d + 0xE4) = g_wlanChipDesc[10];
            ret = 0;
            break;
        }
    }

    if ((*(u16 *)(d + 0x7C) & 0xffff) == 0x0b11)
        *(u16 *)(d + 0x7C) = 0x1b11;

    return ret;
}

/*
 * Reprogram the chip interrupt/handshake enables (retail 0x8f80). Run with
 * interrupts suspended, it updates the device flags word at hwDev+8 and the
 * control register pointed to by hwDev+0x28 according to the bits of `mode`:
 *   bit2  - enter the command/reset state: flags = (flags & ~0xC) | 0x10 and
 *           nothing else (early return);
 *   otherwise clear flags bit4, then
 *     bit0 set   - flags |= 0x4,  *ctrl |= 0x10020
 *     bit0 clear - flags &= ~0x4, *ctrl = (*ctrl | 0x10000) & ~0x20
 *     bit1 set   - flags |= 0x8,  *ctrl |= 0x10400
 *     bit1 clear - flags &= ~0x8, *ctrl = (*ctrl | 0x10000) & ~0x400
 * Always returns 0.
 */
s32 sub_8f80(void *hwDev, s32 mode)
{
    u8 *d = hwDev;
    vu32 *ctrl;
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    if (mode & 4) {
        *(u32 *)(d + 8) = (*(u32 *)(d + 8) & ~0xCu) | 0x10;
        sceKernelCpuResumeIntrWithSync(intr);
        return 0;
    } else {
        ctrl = *(vu32 **)(d + 0x28);
        if (mode & 1) {
            *(u32 *)(d + 8) = (*(u32 *)(d + 8) & ~0x10u) | 0x4;
            *ctrl |= 0x10020;
        } else {
            *(u32 *)(d + 8) &= ~0x14u;
            *ctrl |= 0x10000;
            *ctrl &= ~0x20u;
        }
        if (mode & 2) {
            *(u32 *)(d + 8) |= 0x8;
            *ctrl |= 0x10400;
        } else {
            *(u32 *)(d + 8) &= ~0x8u;
            *ctrl |= 0x10000;
            *ctrl &= ~0x400u;
        }
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/*
 * Locked bulk-receive loop (retail 0xf33c): take the chip's receive semaphore
 * (chip+0x3C), and for a short transfer (count < 64) arm the engine with
 * sub_8f80 mode 2 beforehand and mode 3 afterwards. Repeatedly issues the bulk
 * read command (wlanHwCmdReadBulk, cmd 256, length = count truncated to 16 bits)
 * until at least `count` bytes have been transferred, then releases the
 * semaphore. Always returns 0.
 */
s32 sub_f33c(void *hwDev, void *buf, s32 count)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    SceUID sema = *(SceUID *)(chip + 0x3C);

    sceKernelWaitSema(sema, 1, NULL);
    if (count < 64)
        sub_8f80(hwDev, 2);
    while (wlanHwCmdReadBulk(hwDev, 256, (u16)count, buf) < count)
        ;
    if (count < 64)
        sub_8f80(hwDev, 3);
    sceKernelSignalSema(sema, 1);
    return 0;
}

/*
 * Worker keep-alive / reassociation step (retail 0x17014). When the chip is in
 * state 1 (chip+0x30) it first waits up to 5 s for event-flag bit 0x200 on the
 * chip event flag (chip+0x38). Unless the command is 12 it then issues command
 * 12 through sub_13c1c with the sub-result slot primed to 2; if that succeeds it
 * forwards command 12 to sub_16df4, and when the slot still reads 2 afterwards it
 * records 1 in the caller's output word. Always returns 0.
 */
s32 sub_17014(void *hwDev, s32 cmd, u32 *out)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    SceUInt timeout = 5000000;
    u16 sub = 2;

    if (*(s32 *)(chip + 0x30) == 1)
        sceKernelWaitEventFlag(*(SceUID *)(chip + 0x38), 0x200,
                               SCE_KERNEL_EW_OR, NULL, &timeout);

    if (cmd == 12)
        return 0;
    if (sub_13c1c(hwDev, 12, &sub) != 0)
        return 0;
    if (sub_16df4(hwDev, 12, &sub) != 0)
        return 0;
    if (sub == 2)
        *out = 1;
    return 0;
}

/*
 * Worker command post-handler (retail 0x170ec), called by sub_16df4 with the
 * context lock held. For a few command codes it performs the command's required
 * settling action before unlocking: command 2 clears arg2+0x3C, commands 6/7/8
 * sleep 0.5 s / 1 s / 0.1 s. It then releases the context lock and returns 0 for
 * the recognised no-op commands (3 and 514) or -2 for everything else.
 */
s32 sub_170ec(void *ctx, s32 cmd, void *arg2)
{
    s32 ret = -2;

    switch (cmd) {
    case 2:
        *(u32 *)((u8 *)arg2 + 0x3C) = 0;
        break;
    case 3:
        ret = 0;
        break;
    case 6:
        sceKernelDelayThread(500000);
        break;
    case 7:
        sceKernelDelayThread(1000000);
        break;
    case 8:
        sceKernelDelayThread(100000);
        break;
    case 514:
        ret = 0;
        break;
    default:
        break;
    }
    wlanUnlock(ctx);
    return ret;
}

/*
 * Chip pending-state bit manager (retail 0x155dc), called from sub_138c0.
 * Updates bits 0/1 of the chip word at chip+0x78 according to `mode`: mode 1
 * sets bit 0 and mode 2 sets bit 1 (and, when the bit was previously clear,
 * pulses the transfer event flag hwDev+0x10 with mask 8); mode -2 clears bit 0
 * and mode -3 clears bit 1. Any other mode is a no-op. Always returns 0.
 */
s32 sub_155dc(void *hwDev, s32 mode)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    u32 *pflags = (u32 *)(chip + 0x78);
    u32 f = *pflags;

    switch (mode) {
    case 1:
        if ((f & 1) == 0) {
            *pflags = f | 1;
            sceKernelSetEventFlag(*(SceUID *)((u8 *)hwDev + 0x10), 8);
        }
        break;
    case 2:
        if ((f & 2) == 0) {
            *pflags = f | 2;
            sceKernelSetEventFlag(*(SceUID *)((u8 *)hwDev + 0x10), 8);
        }
        break;
    case -2:
        if ((f & 1) != 0)
            *pflags = f & ~1u;
        break;
    case -3:
        if ((f & 2) != 0)
            *pflags = f & ~2u;
        break;
    default:
        break;
    }
    return 0;
}

/*
 * Chip status probe (retail 0xaf00): read the MMIO status byte of the transfer
 * block (hwDev+0x0C) and report whether it equals 0x88.
 */
s32 sub_af00(void *hwDev)
{
    WlanHwXfer *x = (WlanHwXfer *)((u8 *)hwDev + 0x0C);
    u8 st = 0;

    wlanMmioReadStatus(x, &st);
    return st == 0x88;
}

/*
 * Chip interrupt wait/dispatch (retail 0x138c0), called from sub_f228 and the
 * worker. Waits up to `ms` milliseconds for the chip event flag (chip+0x34) bit
 * 2. If the event fired, clears it and returns 0. Otherwise it polls status
 * register 84, acknowledging pending bits 1/2 by re-posting them to the event
 * flag, and either returns 0 (bit 4 already pending) or enters the completion
 * loop: write 4 to register 86, run sub_b06c, abort with -1 if that fails, and
 * when sub_af00 reports status 0x88 re-read and acknowledge the status bits.
 * The loop ends (returning 0, having cleared the event flag) once status bit 4
 * is set.
 */
s32 sub_138c0(void *hwDev, u32 ms)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    SceUID ev = *(SceUID *)(chip + 0x34);
    u32 outbits;
    SceUInt timeout = ms * 1000;
    SceUInt *toPtr = (timeout != 0) ? &timeout : NULL;
    u8 buf = 0;

    if (sceKernelWaitEventFlag(ev, 4, SCE_KERNEL_EW_OR, &outbits, toPtr) == 0) {
        sceKernelClearEventFlag(ev, ~4u);
        return 0;
    }

    wlanHwRegRead(hwDev, 84, &buf);
    if (buf & 2)
        sceKernelSetEventFlag(ev, 2);
    if (buf & 1)
        sceKernelSetEventFlag(ev, 1);
    if (buf & 4) {
        sceKernelClearEventFlag(ev, ~4u);
        return 0;
    }

    for (;;) {
        buf = 4;
        wlanHwRegWrite(hwDev, 86, &buf);
        if (sub_b06c(hwDev, ms) == -1)
            return -1;
        if (sub_af00(hwDev)) {
            wlanHwRegRead(hwDev, 84, &buf);
            if (buf & 2)
                sceKernelSetEventFlag(ev, 2);
            if (buf & 1)
                sceKernelSetEventFlag(ev, 1);
        }
        if (buf & 4) {
            sceKernelClearEventFlag(ev, ~4u);
            return 0;
        }
    }
}

/*
 * Frame transmit helper (retail 0xf228). Under the chip send semaphore
 * (chip+0x3C): bail with -1 if the controller is busy (hwDev+8 bit 0x20);
 * otherwise program the transmit length register 68 with `len` (16 bits,
 * -1 on write error), arm the engine (sub_8f80 mode 1) and wait for it
 * (sub_138c0, 200 ms) re-arming the length register if that wait did not
 * complete cleanly. Then issue the bulk write command (wlanHwCmdWrite, cmd
 * 256) for `buf`, acknowledge status register 84 with 0xFB, disarm the engine
 * (sub_8f80 mode 3) and release the semaphore. Returns 0 on success.
 */
s32 sub_f228(void *hwDev, void *buf, s32 len)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    SceUID sema = *(SceUID *)(chip + 0x3C);
    u16 len16 = (u16)len;
    u8 ack;

    sceKernelWaitSema(sema, 1, NULL);
    if ((*(u32 *)((u8 *)hwDev + 8) & 0x20) != 0) {
        sceKernelSignalSema(sema, 1);
        return -1;
    }
    if (wlanHwReg16Write(hwDev, 68, &len16) < 0) {
        sceKernelSignalSema(sema, 1);
        return -1;
    }
    sub_8f80(hwDev, 1);
    if (sub_138c0(hwDev, 200) != 0)
        wlanHwReg16Write(hwDev, 68, &len16);
    wlanHwCmdWrite(hwDev, 256, len16, buf);
    ack = (u8)-5;
    wlanHwRegWrite(hwDev, 84, &ack);
    sub_8f80(hwDev, 3);
    sceKernelSignalSema(sema, 1);
    return 0;
}

/*
 * Broadcast management-frame sender (retail 0xf434). Builds a 48-byte frame in
 * the chip send region (*(chip+0x40)+4) after taking that region's semaphore
 * (its first word): a 4-byte header (type 3, length 46), the next 16-bit
 * sequence number from g_wlanTxSeqNo, and the broadcast destination address at
 * offset 16. The frame is byte-swapped (sub_b398) and transmitted (sub_f228).
 * The second argument is unused. Always returns 0.
 */
s32 sub_f434(void *hwDev, s32 arg)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    u8 *region = *(u8 **)(chip + 0x40);
    u8 *frame = region + 4;
    u16 seq;

    (void)arg;
    sceKernelWaitSema(*(SceUID *)region, 1, NULL);
    memset(frame, 0, 46);
    frame[0] = 3;
    frame[1] = 0;
    frame[2] = 46;
    frame[3] = 0;
    if (g_wlanTxSeqNo == 0xFFFF) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        seq = g_wlanTxSeqNo;
        g_wlanTxSeqNo = (u16)(g_wlanTxSeqNo + 1);
    }
    frame[4] = (u8)seq;
    frame[5] = (u8)(seq >> 8);
    memcpy(frame + 16, g_wlanBcastAddr, sizeof(g_wlanBcastAddr));
    sub_b398(frame, 48);
    sub_f228(hwDev, frame, 48);
    return 0;
}

/*
 * Low-level receive helper (retail 0x136b0), called by wlanChipMethodCC. If the
 * controller is busy (hwDev+8 bit 0x20) it bails. Otherwise it reads the pending
 * frame length from register 64, rounds it up to a multiple of 4 and rejects
 * runt frames (< 24 bytes). When the caller's buffer capacity (arg) is large
 * enough the frame is read into `frame` (wlanHwCmdReadBulk, cmd 258), the engine
 * is re-armed (sub_8f80 mode 3) and the raw frame length is returned; when it is
 * too small the controller stream is drained in place (wlanHwCmdReadBulkInplace)
 * and 0 returned. Returns 0 on every busy/runt/overflow path.
 */
static s32 sub_136b0(void *hwDev, void *frame, void *arg)
{
    u16 len16;
    s32 r;
    u32 rounded;

    if ((*(u32 *)((u8 *)hwDev + 8) & 0x20) != 0)
        return 0;

    r = wlanHwReg16Read(hwDev, 64, &len16);
    if (r < 0)
        return 0;

    rounded = ((u32)len16 + 3) & 0xFFFC;
    if (len16 < 24)
        return 0;

    if ((u32)arg < rounded) {
        wlanHwCmdReadBulkInplace(hwDev, 258, rounded & 0xFFFF, frame);
        return 0;
    }

    wlanHwCmdReadBulk(hwDev, 258, rounded & 0xFFFF, frame);
    sub_8f80(hwDev, 3);
    return len16;
}

/* chip-engine subtree callees (forward-declared above), still to be reversed.  */
/* noipa keeps the stub opaque so callers emit their full code for funcdiff.     */

/*
 * Fetch the next pending chip event byte (retail 0x16784). Polls in a loop:
 * wait for the controller (sub_afc4 when hwDev+8 bit0 is set, else sub_b06c,
 * 50 ms); a wait release (-3) returns 0. Then reads status register 0x54. A
 * read error backs off 100 ms and returns -1 with the stale byte. A zero byte
 * re-polls. When the byte's high bit (0x80) is set and the chip's shared flag
 * (chip+0x00 bit0) is clear, the flag is latched under an interrupt lock and
 * HostEvent bit 0x80 is raised. If any of the low five event bits (0x1F) are
 * set the byte is reported in *evt and the read status returned; otherwise the
 * byte is acknowledged (its complement written back to register 0x54) and the
 * loop repeats. chip = hwDev+0xB8; its event flag UID is at chip+0x34.
 */
static s32 sub_16784(void *hwDev, u32 *evt)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    u8 statusByte = 0;
    u8 ackByte;
    s32 r;

    for (;;) {
        if ((*(u32 *)((u8 *)hwDev + 8) & 1) != 0) {
            r = sub_afc4(hwDev, 50);
            if (r == -3)
                return 0;
        } else {
            r = sub_b06c(hwDev, 50);
            if (r != 0 && wlanHwIsReady(hwDev) == 0)
                continue;
            if (r == -3)
                return 0;
        }

        r = wlanHwRegRead(hwDev, 0x54, &statusByte);
        if (r < 0) {
            sceKernelDelayThread(100000);
            *evt = statusByte;
            return -1;
        }
        if (statusByte == 0)
            continue;

        if ((*(u32 *)chip & 1) == 0 && (s8)statusByte < 0) {
            s32 intr = sceKernelCpuSuspendIntr();
            *(u32 *)chip |= 1;
            sceKernelCpuResumeIntr(intr);
            sceKernelSetEventFlag(*(SceUID *)(chip + 0x34), 0x80);
        }

        if ((statusByte & 0x1F) != 0) {
            *evt = statusByte;
            return r;
        }
        ackByte = ~statusByte;
        wlanHwRegWrite(hwDev, 0x54, &ackByte);
    }
}

/* 0x156d0: command-complete handler (chip+0x00 bit 2 path). */
/*
 * Scan-table change notifier (retail 0x156d0): when the chip's active-entry
 * count reached threshold, detect whether the selected scan entry changed and,
 * if so, post an 0x8000000C notification to the worker mailbox; then, under an
 * interrupt lock, let sub_15cd8 update bookkeeping and, if an output buffer is
 * registered (hwDev+0x560), copy the entry table out and hand it to sub_13770.
 */
static void sub_156d0(void *hwDev)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    int flags;

    if (*(s32 *)(chip + 0x6C) != 0)
        return;
    if (*(u32 *)(chip + 0x4C) < 25u) {
        *(s32 *)(chip + 0x6C) = 1;
        return;
    }

    if (*(void **)((u8 *)hwDev + 0x570) != NULL) {
        u32 idx;
        u8 cur;

        if (*(u16 *)((u8 *)hwDev + 0x5CA) != 0 || *(s32 *)((u8 *)hwDev + 0x5DC) == 1)
            idx = (u32)(*(s32 *)((u8 *)hwDev + 0x5D4) - 1);
        else
            idx = *(u32 *)((u8 *)hwDev + 0x5CC);

        cur = *((u8 *)hwDev + idx + 0x5E0);
        if ((s32)cur != *(s32 *)((u8 *)hwDev + 0x5D0)) {
            void *ctx = *(void **)((u8 *)hwDev + 0xFC);
            void *buf;

            *(s32 *)((u8 *)hwDev + 0x5D0) = cur;
            buf = wlanAllocateBuf(ctx, 36);
            if (buf != NULL) {
                *(u32 *)((u8 *)buf + 8) = 0x8000000C;
                *(u32 *)((u8 *)buf + 0x18) = 0;
                if (sceKernelSendMbx(*(SceUID *)((u8 *)ctx + 0x174), buf) != 0)
                    wlanFreeBuffer(ctx, buf);
            }
        }
    }

    flags = sceKernelCpuSuspendIntr();
    sub_15cd8(hwDev);
    if (*(void **)((u8 *)hwDev + 0x560) != NULL) {
        memcpy(*(void **)((u8 *)hwDev + 0x560), *(void **)(chip + 0x54),
               *(s32 *)(chip + 0x4C));
        sceKernelCpuResumeIntr(flags);
        g_wlanNotifyCounter = (g_wlanNotifyCounter == 0xFF)
                                  ? 0
                                  : (u8)(g_wlanNotifyCounter + 1);
        sub_13770(hwDev, *(void **)((u8 *)hwDev + 0x560), *(s32 *)(chip + 0x4C));
        *(s32 *)(chip + 0x6C) = 1;
    } else {
        sceKernelCpuResumeIntr(flags);
    }
}

/*
 * Patch the selected scan entry's rate and channel/flags fields (retail
 * 0x15cd8). The entry (chip+0x54) stores big-endian words: the low byte of the
 * word at +4 is overwritten with the data-rate template entry chosen by
 * hwDev[idx+0x5E4], and the high halfword of the word at +0x24 is set to the
 * current channel value (hwDev+0x5CA), optionally OR'd with a flag bit when
 * hwDev+0x5DC == 1. idx selects the active scan slot the same way sub_156d0 does.
 */
static void sub_15cd8(void *hwDev)
{
    u8 *chip = *(u8 **)((u8 *)hwDev + 0xB8);
    u32 idx;
    u8 *entry;
    u8 rate;
    u32 v;
    u32 t;
    u16 val;

    if (*(u16 *)((u8 *)hwDev + 0x5CA) != 0 || *(s32 *)((u8 *)hwDev + 0x5DC) == 1)
        idx = (u32)(*(s32 *)((u8 *)hwDev + 0x5D4) - 1);
    else
        idx = *(u32 *)((u8 *)hwDev + 0x5CC);

    if (*(void **)((u8 *)hwDev + 0x570) == NULL)
        return;

    entry = *(u8 **)(chip + 0x54);

    /* rate byte: low byte of the big-endian word at entry+4 */
    rate = *((u8 *)hwDev + idx + 0x5E4);
    __builtin_memcpy(&v, entry + 4, 4);
    v = __builtin_bswap32(v);
    v = (v & ~0xFFu) | ((const u8 *)g_wlanRateTemplate)[rate * 4];
    v = __builtin_bswap32(v);
    __builtin_memcpy(entry + 4, &v, 4);

    /* channel/flags: high halfword of the big-endian word at entry+0x24 */
    __builtin_memcpy(&t, entry + 0x24, 4);
    t = __builtin_bswap32(t);
    if (*(s32 *)((u8 *)hwDev + 0x5DC) == 1)
        val = (u16)(*(u16 *)((u8 *)hwDev + 0x5CA)
                    | (*(s32 *)((u8 *)hwDev + 0x5DC)
                       << *(s16 *)((u8 *)hwDev + 0x54E)));
    else
        val = *(u16 *)((u8 *)hwDev + 0x5CA);
    *(u16 *)((u8 *)&t + 2) = val;
    t = __builtin_bswap32(t);
    __builtin_memcpy(entry + 0x24, &t, 4);
}
/*
 * 0x1582c: scan-result ingest. Latches the chip's receive buffer (sub_136b0),
 * clears HostEvent bit 1, and - if a scan descriptor is active (+0x548) and the
 * buffer's two u16 header fields (at +16 and +18) multiply out to the payload
 * length - folds each of the hdrB fixed-size (hdrA-byte) beacon records into the
 * live scan table: a record whose 6-byte BSSID already appears is refreshed in
 * place (flags, wide timestamp, fixed fields, variable tail) and its per-slot
 * bookkeeping updated (the hit counters at +0x588, the channel/rate bitmaps at
 * +0x5CA with the shift at +0x54E, and the +0x5CC / +0x5DC state words). The
 * first flagged beacon of a scan posts a one-time "results" message
 * (0x80000010) to the worker. Finally notifies the scan callback and marks the
 * chip method done (+0x70).
 */
static void sub_1582c(void *hwDevp)
{
    u8 *hwDev = (u8 *)hwDevp;
    u8 *chip = *(u8 **)(hwDev + 0xB8);
    WlanContext *ctx;
    s32 buflen;
    s32 idx = 0;

    if (*(s32 *)(chip + 0x74) == 1)
        return;
    ctx = *(WlanContext **)(hwDev + 0xFC);

    *(s32 *)(chip + 0x48) = sub_136b0(hwDev, *(void **)(chip + 0x50), (void *)4564);
    sceKernelClearEventFlag(*(SceUID *)(chip + 0x34), ~2u);
    buflen = *(s32 *)(chip + 0x48);
    if (buflen == 0)
        return;

    if (*(s16 *)(hwDev + 0x548) != 0) {
        u8 *buf = *(u8 **)(chip + 0x50);
        u8 *ent = buf + 20;
        u32 hdrA = buf[16] | (buf[17] << 8);
        u32 hdrB = buf[18] | (buf[19] << 8);

        if ((u32)(buflen - 20) == hdrA * hdrB
            && hdrA >= 25 && (u32)*(s16 *)(hwDev + 0x54C) >= hdrA) {
            s64 ts = sceKernelGetSystemTimeWide();
            s32 flags = sceKernelCpuSuspendIntr();
            s32 doBcast;

            if (hdrB != 0) {
                u32 counter = 0;

                do {
                    s32 count = *(s16 *)(hwDev + 0x54A);
                    u8 *match = NULL;
                    s32 mi = 0;
                    s32 i;

                    for (i = 0; i < count; i++) {
                        u8 *e = ((u8 **)*(u8 **)(hwDev + 0x55C))[i];
                        if (memcmp(ent + 6, e, 6) == 0) {
                            match = e;
                            mi = i;
                            break;
                        }
                    }
                    if (match != NULL) {
                        u8 *sub = *(u8 **)(match + 0x18);

                        *(u32 *)(match + 8) |= 1;
                        *(u32 *)(match + 0x10) = (u32)ts;
                        *(u32 *)(match + 0x14) = (u32)((u64)ts >> 32);
                        __builtin_memcpy(sub, ent, 6);
                        __builtin_memcpy(sub + 6, ent + 6, 6);
                        sub[12] = ent[20];
                        sub[13] = ent[21];
                        sub[14] = ent[22];
                        sub[15] = ent[23];
                        memcpy(sub + 16, ent + 24, hdrA - 24);

                        if (*(s32 *)(hwDev + 0x570) != 0) {
                            s32 shift = *(s16 *)(hwDev + 0x54E);
                            s32 entBits = (ent[23] << 8) | ent[22];
                            u16 chmask;

                            ((s32 *)(hwDev + 0x588))[mi] += 1;
                            if (((entBits >> shift) & 1) != 0) {
                                if (*(s32 *)(hwDev + 0x5DC) == 0) {
                                    *(s32 *)(hwDev + 0x5DC) = 1;
                                    *(s32 *)(hwDev + 0x5CC) =
                                        *(s32 *)(hwDev + 0x5D4) - 1;
                                }
                                *(u32 *)(match + 8) |= 0x10000;
                            } else {
                                *(u32 *)(match + 8) &= ~0x10000u;
                                idx++;
                            }
                            chmask = *(u16 *)(hwDev + 0x5CA);
                            if (((chmask >> mi) & 1) != 0
                                && ((entBits >> mi) & 1) != 0)
                                *(u16 *)(hwDev + 0x5CA) = chmask & ~(1u << mi);
                        }
                    }
                    ent += hdrA;
                    counter = (counter + 1) & 0xFFFF;
                } while (counter < hdrB);
            }

            doBcast = 0;
            if (g_wlanScanResultPosted == 0) {
                u8 *first = ((u8 **)*(u8 **)(hwDev + 0x55C))[0];
                if ((*(u32 *)(first + 8) & 1) != 0) {
                    g_wlanScanResultPosted = 1;
                    doBcast = 1;
                }
            }
            sceKernelCpuResumeIntr(flags);

            if (doBcast != 0) {
                void *m = wlanAllocateBuf(ctx, 36);

                if (m != NULL) {
                    *(u32 *)((u8 *)m + 8) = 0x80000010;
                    *(void **)((u8 *)m + 0x18) = NULL;
                    if (sceKernelSendMbx(*(SceUID *)((u8 *)ctx + 0x174), m) != 0)
                        wlanFreeBuffer(ctx, m);
                }
            }
        }
    }

    if (*(s32 *)(hwDev + 0x570) != 0) {
        if (idx == (s32)*(s16 *)(hwDev + 0x54A) - 1)
            *(s32 *)(hwDev + 0x5DC) = 0;
    }
    if (*(s32 *)((u8 *)ctx + 0x1CC) > 0)
        sceKernelNotifyCallback(*(s32 *)((u8 *)ctx + 0x1CC), 2);
    *(s32 *)(chip + 0x70) = 1;
}

/*
 * Chip-event notification handlers (retail 0xd000-0xe000 and 0x11000-0x13000).
 *
 * These are the targets of the fault-dispatcher sub_cf00's two function-pointer
 * tables (module data 0x19080 and 0x19140). Each decodes one chip event from the
 * raw event packet `ev` (the body that follows the 4-byte header of the chip
 * receive buffer) and builds a 188-byte host notification message, which it posts
 * to the control mailbox at hwDev+0xF8. The 16-bit event fields are stored
 * big-endian in the packet, so each is read as (ev[hi] << 8) | ev[lo].
 *
 * WIP: external linkage until sub_cf00 and its dispatch tables are reversed; the
 * final module makes them static (they are address-taken by the tables).
 */
s32 sub_119e0(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8)  = 514;
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[7] << 8) | ev[6];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11c48(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8)  = 3;
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[11] << 8) | ev[10];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11cc8(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8)  = 4;
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[7] << 8) | ev[6];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11e90(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8)  = 10;
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[7] << 8) | ev[6];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11f10(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8)  = 11;
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[7] << 8) | ev[6];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12078(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 9;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * Several handlers read the event not from the dispatcher's packet argument but
 * from the device receive buffer directly: pkt = *(dev+0x40) + 4, where dev is
 * hwDev+0xB8. (The dispatcher passes the same pointer, so the result matches.)
 */
s32 sub_11d48(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *pkt = *(u8 **)((u8 *)dev + 0x40) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);

    (void)ev;
    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 6;
    if ((((u32)pkt[7] << 8) | pkt[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11ae4(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *pkt = *(u8 **)((u8 *)dev + 0x40) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);

    (void)ev;
    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 14;
    if ((((u32)pkt[7] << 8) | pkt[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_e1ec(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 b;

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) == 0)
        *(u32 *)((u8 *)msg + 8) = 268;
    else
        *(u32 *)((u8 *)msg + 8) = 267;
    b = ev[10];
    if (b & 4)
        *(u32 *)((u8 *)msg + 16) = 0;
    else if (b & 2)
        *(u32 *)((u8 *)msg + 16) = 1;
    else
        *(u32 *)((u8 *)msg + 16) = 2;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11a60(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 w;

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1283;
    __builtin_memcpy(&w, ev + 8, 4);
    *(u32 *)((u8 *)msg + 16) = w;
    __builtin_memcpy(&w, ev + 12, 4);
    *(u32 *)((u8 *)msg + 20) = w;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12108(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 w;

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) == 1)
        *(u32 *)((u8 *)msg + 8) = 523;
    else
        *(u32 *)((u8 *)msg + 8) = 522;
    *(u16 *)((u8 *)msg + 16) = (u16)(((u32)ev[11] << 8) | ev[10]);
    __builtin_memcpy(&w, ev + 12, 4);
    *(u32 *)((u8 *)msg + 20) = w;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_121d0(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 w;

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) == 1)
        *(u32 *)((u8 *)msg + 8) = 525;
    else
        *(u32 *)((u8 *)msg + 8) = 524;
    *(u16 *)((u8 *)msg + 16) = (u16)(((u32)ev[11] << 8) | ev[10]);
    __builtin_memcpy(&w, ev + 12, 4);
    *(u32 *)((u8 *)msg + 20) = w;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/* 0x12298: like the 522/524 pair but does not pre-zero the message. */
s32 sub_12298(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 w;

    if ((((u32)ev[9] << 8) | ev[8]) == 1)
        *(u32 *)((u8 *)msg + 8) = 527;
    else
        *(u32 *)((u8 *)msg + 8) = 526;
    *(u16 *)((u8 *)msg + 16) = (u16)(((u32)ev[11] << 8) | ev[10]);
    __builtin_memcpy(&w, ev + 12, 4);
    *(u32 *)((u8 *)msg + 20) = w;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12344(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *pkt = *(u8 **)((u8 *)dev + 0x40) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);

    (void)ev;
    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 8;
    if ((((u32)pkt[7] << 8) | pkt[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_126ac(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *pkt = *(u8 **)((u8 *)dev + 0x40) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);

    (void)ev;
    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 516;
    if ((((u32)pkt[7] << 8) | pkt[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12744(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) == 0)
        *(u32 *)((u8 *)msg + 8) = 521;
    else
        *(u32 *)((u8 *)msg + 8) = 520;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    *(u32 *)((u8 *)msg + 16) = ev[10];
    *(u32 *)((u8 *)msg + 20) = (u32)(ev[11] == 1);
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12804(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) == 0)
        *(u32 *)((u8 *)msg + 8) = 1034;
    else
        *(u32 *)((u8 *)msg + 8) = 1033;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_128ac(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1027;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_1293c(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1029;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_129cc(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 f = ((u32)ev[9] << 8) | ev[8];

    memset(msg, 0, 188);
    if (f == 0 || f == 2)
        *(u32 *)((u8 *)msg + 8) = 1037;
    else
        *(u32 *)((u8 *)msg + 8) = 1036;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/* 0x11944: copy the raw event record into the device status block (hwDev+0xB8). */
s32 sub_11944(void *hwDev, const u8 *ev)
{
    u8 *dev = *(u8 **)((u8 *)hwDev + 0xB8);
    u32 w;

    *(u16 *)(dev + 4)  = (u16)(((u32)ev[9]  << 8) | ev[8]);
    *(u16 *)(dev + 6)  = (u16)(((u32)ev[11] << 8) | ev[10]);
    *(u16 *)(dev + 8)  = (u16)(((u32)ev[13] << 8) | ev[12]);
    *(u16 *)(dev + 10) = (u16)(((u32)ev[15] << 8) | ev[14]);
    __builtin_memcpy(dev + 12, ev + 16, 6);
    *(u16 *)(dev + 20) = (u16)(((u32)ev[23] << 8) | ev[22]);
    __builtin_memcpy(&w, ev + 26, 4);
    *(u32 *)(dev + 24) = w;
    return 0;
}

s32 sub_dfa8(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    s32 x = (s16)(((u32)ev[9] << 8) | ev[8]);

    memset(msg, 0, 188);
    if (x < 0)
        *(u32 *)((u8 *)msg + 8) = 260;
    else if (x < 2)
        *(u32 *)((u8 *)msg + 8) = x;
    else
        *(u32 *)((u8 *)msg + 8) = 259;
    if (ev[13] != 0)
        *(u32 *)((u8 *)msg + 16) = 0;
    else if (ev[12] == 1)
        *(u32 *)((u8 *)msg + 16) = 2;
    else if (ev[12] == 2)
        *(u32 *)((u8 *)msg + 16) = 3;
    else
        *(u32 *)((u8 *)msg + 16) = 4;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_123dc(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 b = ev[8];
    u32 field2;

    memset(msg, 0, 188);
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    if (b & 3)
        *(u32 *)((u8 *)msg + 8) = 263;
    else
        *(u32 *)((u8 *)msg + 8) = 264;
    if (b & 5)
        *(u32 *)((u8 *)msg + 16) = 0;
    else
        *(u32 *)((u8 *)msg + 16) = 1;
    field2 = ((u32)ev[11] << 8) | ev[10];
    if (field2 == 1)
        *(u32 *)((u8 *)msg + 20) = 0;
    else if (field2 == 2)
        *(u32 *)((u8 *)msg + 20) = 1;
    else
        *(u32 *)((u8 *)msg + 20) = 0xffff;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0x124c8: field2 selects between tagging the message (type 265) and reporting
 * a 16-bit value at +16. (Retail materializes a sentinel 266 for the movz/beq
 * test but never stores it; observably only the two branches below happen.)
 */
s32 sub_124c8(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 field2;

    memset(msg, 0, 188);
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    field2 = ((u32)ev[9] << 8) | ev[8];
    if (field2 != 0)
        *(u32 *)((u8 *)msg + 8) = 265;
    else
        *(u32 *)((u8 *)msg + 16) = ((u32)ev[11] << 8) | ev[10];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12a84(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 f = ((u32)ev[9] << 8) | ev[8];

    memset(msg, 0, 188);
    if (f == 0 || f == 2 || f == 4 || f == 6)
        *(u32 *)((u8 *)msg + 8) = 1039;
    else
        *(u32 *)((u8 *)msg + 8) = 1038;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_11ddc(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *pkt = *(u8 **)((u8 *)dev + 0x40) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);

    (void)ev;
    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 7;
    if ((((u32)pkt[7] << 8) | pkt[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    __builtin_memcpy((u8 *)msg + 16, pkt + 8, 6);
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/* 0xebf4: reports the index of the first set bit of ev[10] (0..7). */
s32 sub_ebf4(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    s32 i;

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) == 0)
        *(u32 *)((u8 *)msg + 8) = 519;
    else
        *(u32 *)((u8 *)msg + 8) = 518;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    for (i = 0; i < 8; i++) {
        if ((ev[10] >> i) & 1)
            break;
    }
    if (i < 8) {
        *(u32 *)((u8 *)msg + 16) = i;
        *(u32 *)((u8 *)msg + 20) = (ev[11] >> i) & 1;
    } else {
        *(s32 *)((u8 *)msg + 12) = -1;
    }
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12584(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *pkt = *(u8 **)((u8 *)dev + 0x40) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);

    (void)ev;
    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 16;
    if ((((u32)pkt[7] << 8) | pkt[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_1261c(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 772;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/* 0x12b54..0x12d94: the cf00 TABLE2 handlers (event codes 0x8079..0x807d), types 1537..1541. */
s32 sub_12b54(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1537;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12be4(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1538;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12c74(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1539;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12d04(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1540;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

s32 sub_12d94(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 1541;
    if ((((u32)ev[7] << 8) | ev[6]) != 0)
        *(s32 *)((u8 *)msg + 12) = -1;
    else
        *(s32 *)((u8 *)msg + 12) = 0;
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0x160c8: {value, key} lookup table (5 entries). Returns the value whose key
 * matches the low 16 bits of the argument, or -1 when none matches.
 */
static u32 g_wlan160c8Table[10] = {
    0x0101010a, 0, 0x0101010b, 1, 0x02010101, 5, 0x02010104, 8, 0x02010102, 6,
};

__attribute__((noipa)) static s32 sub_160c8(u32 key)
{
    int i;

    key &= 0xffff;
    for (i = 0; i < 5; i++) {
        if (g_wlan160c8Table[i * 2 + 1] == key)
            return (s32)g_wlan160c8Table[i * 2];
    }
    return -1;
}

/*
 * 0xe8c0: handles a device-queued command record (the event argument is
 * ignored). The record sits at *(dev+0x40)+4; its command word at +8 indexes a
 * twelve-way table that tags the reply at msg+8 and, for the power-up/down
 * commands, toggles the device control word and the ready event flag.
 */
s32 sub_e8c0(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    const u8 *rec = (const u8 *)(*(u8 **)((u8 *)dev + 0x40)) + 4;
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 sel;

    (void)ev;
    memset(msg, 0, 188);
    __builtin_memcpy(&sel, rec + 8, 4);
    switch (sel) {
    case 0:
        *(u32 *)((u8 *)msg + 8) = 770;
        *(u32 *)dev &= ~4u;
        sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x34), 1);
        break;
    case 1:
        *(u32 *)((u8 *)msg + 8) = 769;
        if ((((u32)rec[7] << 8) | rec[6]) != 0) {
            *(u32 *)dev &= ~4u;
        } else {
            sceKernelClearEventFlag(*(SceUID *)((u8 *)dev + 0x38), ~0x600u);
            *(u32 *)((u8 *)dev + 0x48) = 0;
            *(u32 *)dev |= 4;
            *(u32 *)((u8 *)dev + 0x4c) = 0;
        }
        break;
    case 7:
        *(u32 *)((u8 *)msg + 8) = 773;
        break;
    case 9:
        *(u32 *)((u8 *)msg + 8) = 774;
        break;
    case 10:
        *(u32 *)((u8 *)msg + 8) = 775;
        break;
    case 11:
        *(u32 *)((u8 *)msg + 8) = 776;
        break;
    default:
        break;
    }
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0xe40c: type-12 power/radio-state handler. When the event is not flagged as
 * an error it acts on the sub-command in the second field: 48 sets bit 1 of the
 * device control word, 49 clears it, 52 raises the reset word at dev+0x30. The
 * acknowledged state (1/2/3) goes into msg+0x10.
 */
s32 sub_e40c(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 cmd;

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 12;
    if (((((u32)ev[7] << 8) | ev[6]) == 0)) {
        cmd = ((u32)ev[9] << 8) | ev[8];
        switch (cmd) {
        case 48:
            *(u16 *)((u8 *)msg + 16) = 1;
            *(u32 *)dev |= 2;
            break;
        case 49:
            *(u16 *)((u8 *)msg + 16) = 2;
            *(u32 *)dev &= ~2u;
            break;
        case 52:
            *(u16 *)((u8 *)msg + 16) = 3;
            *(u32 *)((u8 *)dev + 48) = 1;
            break;
        default:
            break;
        }
    }
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0x191d4: ascending u16 thresholds searched by sub_d0b4.
 */
static u16 g_wlanD0b4Table[8] = { 3, 4, 5, 6, 7, 8, 9, 10 };

/*
 * 0xd0b4: maps a 16-bit event field onto a bucket index (0..7) with the
 * threshold table above, reporting both the index at msg+0x11 and the matching
 * threshold at msg+0x12. Retail scans the table with a two-sided comparison;
 * the single "<=" test here selects the same bucket.
 */
s32 sub_d0b4(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 field;
    int i;

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[7] << 8) | ev[6];
    if ((((u32)ev[9] << 8) | ev[8]) != 0)
        *(u32 *)((u8 *)msg + 8) = 261;
    else
        *(u32 *)((u8 *)msg + 8) = 262;
    field = ((u32)ev[11] << 8) | ev[10];
    for (i = 0; i < 8; i++) {
        if (field <= g_wlanD0b4Table[i])
            break;
    }
    if (i >= 8)
        i = 7;
    *((u8 *)msg + 17) = (u8)i;
    *(u16 *)((u8 *)msg + 18) = g_wlanD0b4Table[i];
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0xde20: posts a BSS/scan-table update (type 17 when the reported count is at
 * or above the stored capacity, 18 otherwise). On a valid report it refreshes
 * the device-side record array: it clears 32 six-byte slots at dev+0x84 and
 * refills the first "count" of them from the event, then stores the new count
 * at dev+0x80.
 */
s32 sub_de20(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 count;
    int i;

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) != 0) {
        count = ((u32)ev[11] << 8) | ev[10];
        if (count < *(u32 *)((u8 *)dev + 0x80))
            *(u32 *)((u8 *)msg + 8) = 18;
        else
            *(u32 *)((u8 *)msg + 8) = 17;
        if ((((u32)ev[7] << 8) | ev[6]) != 0) {
            *(s32 *)((u8 *)msg + 12) = -1;
        } else {
            memset((u8 *)dev + 132, 0, 32 * 6);
            count = ((u32)ev[11] << 8) | ev[10];
            if (count != 0) {
                u32 off = 0;
                for (i = 0; (u32)i < count; i++) {
                    __builtin_memcpy((u8 *)dev + off + 132, ev + off + 12, 4);
                    *((u8 *)dev + off + 136) = ev[off + 16];
                    *((u8 *)dev + off + 137) = ev[off + 17];
                    off += 6;
                }
            }
            *(u32 *)((u8 *)dev + 0x80) = ((u32)ev[11] << 8) | ev[10];
            *(s32 *)((u8 *)msg + 12) = 0;
        }
    }
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0x12e24: decodes the raw scan-result descriptor list at "src" (its extent
 * bounded by "field") into up to "count" fixed 152-byte entries written to
 * "buf", using the per-request template at "p14". The buffer is passed in the
 * fifth (kernel-ABI) argument register.
 */
static s32 sub_12e24(const u8 *src, u32 field, u32 count, const u8 *p14, void *buf);
static s32 sub_3db0(s32 chan);

/*
 * 0x11b7c: posts a scan-result list (type 2). When the event reports a non-zero
 * entry count it allocates a count*152 result array, hangs it off msg+0x14, and
 * fills it from the event via sub_12e24.
 */
s32 sub_11b7c(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    u32 count;
    void *buf;

    memset(msg, 0, 188);
    *(u32 *)((u8 *)msg + 8) = 2;
    *(u32 *)((u8 *)msg + 12) = 0;
    count = ev[32];
    if (count == 0) {
        *(u32 *)((u8 *)msg + 16) = 0;
        *(u32 *)((u8 *)msg + 20) = 0;
    } else {
        *(u32 *)((u8 *)msg + 16) = count;
        buf = wlanAllocateBuf(ctx, count * 152);
        *(void **)((u8 *)msg + 20) = buf;
        sub_12e24(ev + 33, ((u32)ev[31] << 8) | ev[30], count, ev + 14, buf);
    }
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/*
 * 0x18cc0: per-channel center-frequency table indexed by DS channel number.
 * Sony bug (faithful): indices 4, 5, 11 and 12 hold 10x-inflated values
 * (24270000/24320000/24620000/24670000 instead of 2427000/2432000/2462000/
 * 2467000) verbatim from the retail ROM (retail data 0x18cd0/0x18cd4/0x18cec/
 * 0x18cf0). Reproduced as-is; these are not transcription errors.
 */
static const u32 g_wlanChannelFreq[16] = {
             0, 2412000, 2417000,  2422000, 24270000, 24320000, 2437000, 2442000,
       2447000, 2452000, 2457000, 24620000, 24670000,  2472000, 2484000, 2097168,
};

/* 0x3db0: map an 802.11 DS-parameter channel number to its center frequency. */
__attribute__((noipa)) static s32 sub_3db0(s32 chan)
{
    return (s32)g_wlanChannelFreq[chan];
}

/*
 * 0x3dc8: map a center frequency back to its DS channel number by scanning the
 * frequency table. Returns the 1-based index of the match, or 15 when none of
 * channels 1..14 matches.
 */
/* 0x3dc8 */ __attribute__((noipa)) s32 sub_3dc8(u32 freq)
{
    s32 i;

    for (i = 1; i < 15; i++) {
        if (g_wlanChannelFreq[i] == freq)
            break;
    }
    return i;
}

/*
 * 0x3cd8: classify a rate/length value against a fixed table of six, returning
 * the matching index, clamped to 5 (which also covers "not found").
 */
/* 0x3cd8 */ __attribute__((noipa)) s32 sub_3cd8(const u16 *p)
{
    static const u16 tbl[6] = { 16, 32, 48, 49, 50, 64 };
    u16 v = *p;
    s32 i;

    for (i = 0; i < 6; i++) {
        if (tbl[i] == v)
            break;
    }
    return i < 5 ? i : 5;
}

/*
 * 0x3d10: look up a channel number from the per-regulatory-domain channel
 * table (six rows of fourteen), indexed by domain and position.
 */
/* 0x3d10 */ __attribute__((noipa)) u8 sub_3d10(s32 domain, s32 pos)
{
    static const u8 tbl[6][14] = {
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11,  0,  0,  0 },
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11,  0,  0,  0 },
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13,  0 },
        { 10, 11,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0 },
        { 10, 11, 12, 13,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0 },
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14 },
    };

    return tbl[domain][pos];
}

/*
 * 0x12e24: parse a scan-result event payload into fixed 152-byte descriptors.
 *
 * "src" points at the first packed record, "field" bounds the total payload,
 * "count" (low byte) is the number of records, "p14" is a per-record type
 * array and "buf" the output array (fifth kernel-ABI argument). Each record is
 * [len:2][BSSID:6][timestamp:8][interval:2][capability:2][IEs...]; the parser
 * copies the fixed fields, reshuffles the capability bits, then walks the
 * information elements (SSID, rates, DS, RSN and WPA/vendor cipher lists),
 * writing flags and values into the descriptor. Returns the records written.
 */
__attribute__((noipa)) static s32 sub_12e24(const u8 *src, u32 field, u32 count,
                                            const u8 *p14, void *buf)
{
    static const u8 ouiWpa[4] = { 0x00, 0x50, 0xF2, 0x01 };
    static const u8 ouiAlt[4] = { 0x00, 0x04, 0x1F, 0x00 };
    static const u8 ouiRsn[3] = { 0x00, 0x0F, 0xAC };
    u8 wpaBuf[4], altBuf[4], rsnBuf[3];
    u32 n = count & 0xFF;
    s32 remaining;
    u32 recIdx;
    u8 *rec;

    if (n >= 17)
        return 0;
    memset(buf, 0, n * 152);
    remaining = (s32)field;
    if (remaining <= 0 || n == 0)
        return 0;

    rec = (u8 *)buf;
    recIdx = 0;
    while (1) {
        u16 reclen = (u16)(src[0] | (src[1] << 8));
        const u8 *ie;
        u32 rem;
        u16 cap;
        u32 capStatus;

        if (remaining < (s32)reclen)
            break;

        *(u32 *)(rec + 0) = 152;
        *(u32 *)(rec + 56) = 36;
        __builtin_memcpy(rec + 4, src + 2, 6);                  /* BSSID */
        if ((u16)((reclen - 6) & 0xFFFF) < 12)
            break;

        *(u32 *)(rec + 44) = p14[recIdx];
        __builtin_memcpy(rec + 112, src + 8, 8);                /* timestamp */
        *(u32 *)(rec + 60) = (u32)(src[16] | (src[17] << 8));   /* interval */

        cap = (u16)(src[18] | (src[19] << 8));
        capStatus = (cap & 0xFF)
                  | (((cap >> 10) & 1) << 8)
                  | (((cap >> 11) & 1) << 9)
                  | (((cap >> 13) & 1) << 10);
        *(u32 *)(rec + 92) = (capStatus & 2) ? 0 : 1;
        *(u32 *)(rec + 48) = capStatus;

        ie = src + 20;
        rem = (u16)((reclen - 18) & 0xFFFF);

        if (rem < 385) {
            while (rem >= 3) {
                u8 ieId = ie[0];
                u8 ieLen = ie[1];
                const u8 *d = ie + 2;

                if (rem < ieLen || ieLen == 0) {
                    ie += rem;
                    rem = 0;
                    break;
                }

                switch (ieId) {
                case 0: {                               /* SSID */
                    u16 slen = (ieLen >= 33) ? 32 : ieLen;
                    *(u16 *)(rec + 10) = slen;
                    memcpy(rec + 12, d, slen & 0xFFFF);
                    break;
                }
                case 1: {                               /* supported rates */
                    u32 nr = (ieLen < 9) ? ieLen : 8;
                    u8 *o = rec + 96;
                    u32 k;
                    for (k = 0; k < nr; k++) {
                        o[0] = (d[k] & 0x80) ? 0 : 1;
                        o[1] = d[k] & 0x7F;
                        o += 2;
                    }
                    break;
                }
                case 2:
                    *(u32 *)(rec + 76) = 16;
                    *(u32 *)(rec + 52) = 0;
                    *(u32 *)(rec + 80) = d[3];
                    *(u32 *)(rec + 84) = d[2];
                    *(u32 *)(rec + 88) = (u32)(d[0] | (d[1] << 8));
                    break;
                case 3:                                 /* DS parameter set */
                    *(u32 *)(rec + 52) = 1;
                    *(u32 *)(rec + 76) = sub_3db0(d[0]);
                    break;
                case 4:
                    rec[68] = d[0];
                    rec[69] = d[1];
                    *(u16 *)(rec + 70) = (u16)(d[2] | (d[3] << 8));
                    *(u16 *)(rec + 72) = (u16)(d[4] | (d[5] << 8));
                    break;
                case 6:
                    *(u32 *)(rec + 64) = (u32)(d[0] | (d[1] << 8));
                    break;
                case 48: {                              /* RSN */
                    const u8 *q = ie + 4;
                    u16 pc, ac, i;
                    rec[142] = 1;
                    __builtin_memcpy(rsnBuf, ouiRsn, 3);
                    if (memcmp(q, rsnBuf, 3) == 0) {
                        switch (q[3]) {
                        case 1:  rec[143] |= 0x1; break;
                        case 2:  rec[143] |= 0x4; break;
                        case 4:  rec[143] |= 0x8; break;
                        default: rec[143] |= 0x80; break;
                        }
                    } else {
                        rec[143] |= 0x80;
                    }
                    q += 4;
                    pc = (u16)(q[0] | (q[1] << 8));
                    q += 2;
                    for (i = 0; i < pc; i++) {
                        if (memcmp(q, rsnBuf, 3) != 0) {
                            rec[144] |= 0x80;
                        } else {
                            switch (q[3]) {
                            case 2:  rec[144] |= 0x4; break;
                            case 4:  rec[144] |= 0x8; break;
                            default: rec[144] |= 0x80; break;
                            }
                        }
                        q += 4;
                    }
                    ac = (u16)(q[0] | (q[1] << 8));
                    q += 2;
                    for (i = 0; i < ac; i++) {
                        if (memcmp(q, rsnBuf, 3) != 0) {
                            rec[145] |= 0x80;
                        } else {
                            switch (q[3]) {
                            case 1:  rec[145] |= 0x1; break;
                            case 2:  rec[145] |= 0x2; break;
                            default: rec[145] |= 0x80; break;
                            }
                        }
                        q += 4;
                    }
                    break;
                }
                case 221: {                             /* vendor-specific */
                    __builtin_memcpy(wpaBuf, ouiWpa, 4);
                    __builtin_memcpy(altBuf, ouiAlt, 4);
                    if (memcmp(d, wpaBuf, 4) == 0) {    /* WPA */
                        const u8 *q = ie + 8;
                        u16 pc, ac, i;
                        rec[136] = 1;
                        if (memcmp(q, wpaBuf, 3) == 0) {
                            switch (q[3]) {
                            case 1:  rec[137] |= 0x1; break;
                            case 2:  rec[137] |= 0x4; break;
                            case 4:  rec[137] |= 0x8; break;
                            default: rec[137] |= 0x80; break;
                            }
                        } else {
                            rec[137] |= 0x80;
                        }
                        q += 4;
                        pc = (u16)(q[0] | (q[1] << 8));
                        q += 2;
                        for (i = 0; i < pc; i++) {
                            if (memcmp(q, wpaBuf, 3) != 0) {
                                rec[138] |= 0x80;
                            } else {
                                switch (q[3]) {
                                case 2:  rec[138] |= 0x4; break;
                                case 4:  rec[138] |= 0x8; break;
                                default: rec[138] |= 0x80; break;
                                }
                            }
                            q += 4;
                        }
                        ac = (u16)(q[0] | (q[1] << 8));
                        q += 2;
                        for (i = 0; i < ac; i++) {
                            if (memcmp(q, wpaBuf, 3) != 0) {
                                rec[139] |= 0x80;
                            } else {
                                switch (q[3]) {
                                case 1:  rec[139] |= 0x1; break;
                                case 2:  rec[139] |= 0x2; break;
                                default: rec[139] |= 0x80; break;
                                }
                            }
                            q += 4;
                        }
                    } else if (memcmp(d, altBuf, 4) == 0) {
                        if (ie[5] == 0) {
                            rec[128] = ie[7];
                            rec[129] = ie[8];
                            rec[130] = ie[9];
                            rec[131] = ie[10];
                            rec[132] = ie[11];
                        }
                    }
                    break;
                }
                default:
                    break;
                }

                /*
                 * u16 wrap + unsigned `rem >= 3` / `rem < 385` checks mirror
                 * retail (andi 0xffff at 0x12f50, sltiu at 0x12f5c/0x13050): a
                 * malformed final IE underflows rem here exactly as retail does,
                 * bounded only by the outer signed record budget. Faithful.
                 */
                rem = (u16)((rem - ieLen - 2) & 0xFFFF);
                ie += ieLen + 2;
            }
        }

        src += reclen + 2;
        remaining -= reclen;
        recIdx++;
        if (remaining <= 0 || recIdx >= n)
            break;
        rec += 152;
    }
    return (s32)recIdx;
}

s32 sub_11f90(void *hwDev, const u8 *ev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *msg = wlanAllocateBuf(ctx, 188);
    void *buf;
    u32 len;

    memset(msg, 0, 188);
    if ((((u32)ev[9] << 8) | ev[8]) != 0)
        *(u32 *)((u8 *)msg + 8) = 257;
    else
        *(u32 *)((u8 *)msg + 8) = 258;
    *(u32 *)((u8 *)msg + 12) = ((u32)ev[7] << 8) | ev[6];
    *(s32 *)((u8 *)msg + 16) = sub_160c8(((u32)ev[11] << 8) | ev[10]);
    len = ((u32)ev[13] << 8) | ev[12];
    *(u32 *)((u8 *)msg + 20) = len;
    /*
     * Sony bug (faithful): retail 0x12018 loads `li $a1, 4`, so retail too
     * allocates a 4-byte pool block and then memcpy's `len` (event field 0x14,
     * a 16-bit count) bytes into it. Reproduced verbatim; the `4` is retail's.
     */
    buf = wlanAllocateBuf(ctx, 4);
    *(void **)((u8 *)msg + 24) = buf;
    memcpy(buf, ev + 14, len);
    sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
    return 0;
}

/* Default (empty-slot) event handler (retail 0xd0ac): ignores the event and
 * returns 0. Every NULL entry in the dispatch tables falls through to it. */
__attribute__((noipa)) static s32 wlanHwIgnoreEvent(void *hwDev, const u8 *ev)
{
    (void)hwDev;
    (void)ev;
    return 0;
}

/*
 * Command-engine transaction wrapper (retail 0xb120): take the command-engine
 * semaphore, run a type-2 transaction for command `cmd` into `out`, byte-swap
 * the 16-bit result the chip returns big-endian, release the semaphore and
 * return the transaction status. The request/response transaction itself is
 * wlanMmioRead (retail 0xbc8c), over the chip-I/O primitives wlanMmioIssue
 * (retail 0x9a90) and wlanMmioReadResp (retail 0x9d60), all reversed above.
 */
__attribute__((noipa)) static s32 sub_b120(void *hwDev, s32 cmd, u16 *out)
{
    s32 status;

    *out = 0;
    sceKernelWaitSema(*(SceUID *)((u8 *)hwDev + 12), 1, NULL);
    status = wlanMmioRead((WlanHwXfer *)((u8 *)hwDev + 12), cmd, 2, (u8 *)out);
    *out = __builtin_bswap16(*out);
    sceKernelSignalSema(*(SceUID *)((u8 *)hwDev + 12), 1);
    return status;
}

/*
 * Chip-event dispatch tables (retail module data 0x19080 and 0x191c0). Table 1
 * is indexed by (event code - 0x8000) for codes 0x8000..0x804f; table 2 by
 * (event code - 0x8079) for codes 0x8079..0x807d. Empty slots are NULL and
 * fall through to wlanHwIgnoreEvent.
 */
typedef s32 (*WlanEventHandler)(void *hwDev, const u8 *ev);

static const WlanEventHandler g_wlanEventTable1[80] = {
    [3]  = sub_11944, [5]  = sub_119e0, [6]  = sub_11b7c, [16] = sub_de20,
    [17] = sub_11e90, [18] = sub_11c48, [19] = sub_11ae4, [22] = sub_11f90,
    [25] = sub_12108, [26] = sub_121d0, [27] = sub_12298, [28] = sub_e1ec,
    [29] = sub_124c8, [30] = sub_d0b4,  [31] = sub_11a60, [32] = sub_123dc,
    [33] = sub_e40c,  [34] = sub_dfa8,  [36] = sub_11f10, [37] = sub_11c48,
    [38] = sub_11cc8, [40] = sub_12078, [42] = sub_e8c0,  [43] = sub_11ddc,
    [44] = sub_11d48, [47] = sub_128ac, [48] = sub_1293c, [50] = sub_12804,
    [52] = sub_129cc, [53] = sub_12a84, [64] = sub_12344, [65] = sub_ebf4,
    [66] = sub_12744, [67] = sub_126ac, [71] = sub_1261c, [73] = sub_12584,
};

static const WlanEventHandler g_wlanEventTable2[5] = {
    sub_12b54, sub_12be4, sub_12c74, sub_12d04, sub_12d94,
};

/*
 * 0xcf00: chip-event dispatcher. Runs a 74-byte "read event" command through
 * the command engine, then decodes the returned event packet and routes it to
 * the matching handler in one of the two dispatch tables (or wlanHwIgnoreEvent for an
 * empty slot). On a command-engine failure it posts an error notification
 * (0x80000001) to the control mailbox. The command-engine semaphore at the
 * head of the receive buffer is always released before returning.
 */
s32 sub_cf00(void *hwDev)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    void *buf = *(void **)((u8 *)chip + 0x40);
    WlanEventHandler h;
    u16 len;
    s32 ret;

    ret = sub_b120(hwDev, 74, &len);
    if (ret < 0) {
        WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);

        if (sceKernelPollSema(*(SceUID *)buf, 1) != 0) {
            void *msg = wlanAllocateBuf(ctx, 188);

            memset(msg, 0, 188);
            *(u32 *)((u8 *)msg + 8)  = 0x80000001;
            *(s32 *)((u8 *)msg + 12) = -1;
            sceKernelSendMbx(*(SceUID *)((u8 *)hwDev + 0xF8), msg);
        } else {
            wlanPostEvent(ctx, (s32)0x80000001);
        }
    } else if (len < 4) {
        ret = -1;
    } else {
        u8 *rec = (u8 *)buf + 4;
        u32 code;

        if (len >= 3073)
            len = 3072;
        memset(rec, 0, 3072);
        if (sub_f33c(hwDev, rec, len) != 0) {
            ret = 0;
        } else {
            code = ((u32)*(u16 *)rec - 0x8000) & 0xFFFF;
            if (code < 80) {
                h = g_wlanEventTable1[code];
            } else {
                u32 idx = (code - 121) & 0xFFFF;

                if (idx >= 5) {
                    ret = 0;
                    goto release;
                }
                h = g_wlanEventTable2[idx];
            }
            if (h != NULL)
                h(hwDev, rec);
            else
                wlanHwIgnoreEvent(hwDev, rec);
            ret = 0;
        }
    }

release:
    {
        void *c = *(void **)((u8 *)hwDev + 0xB8);
        void *b = *(void **)((u8 *)c + 0x40);

        sceKernelSignalSema(*(SceUID *)b, 1);
    }
    return ret;
}

/*
 * Byte-swap a buffer in place (retail 0xb398). Each full 32-bit word is
 * endian-reversed; a trailing partial word of 1..3 bytes is reversed and then
 * left-shifted so its meaningful bytes keep the high end of the word. Used by
 * the command-engine helpers to convert little-endian host words to the chip's
 * big-endian register/command layout. (The stub's old "queue a frame" label was
 * a guess; the retail body is purely an endian conversion.)
 */
void sub_b398(void *buf, s32 len)
{
    u32 *p = buf;
    s32 words = len >> 2;
    s32 rem = len - (words << 2);
    s32 i;

    if (words > 0) {
        i = words;
        do {
            *p = __builtin_bswap32(*p);
            p++;
            i--;
        } while (i != 0);
    }
    if (rem != 0)
        *p = __builtin_bswap32(*p) << ((4 - rem) << 3);
}

/* ---- HW command-buffer builder subtree (callees of sub_13c1c) ---- */

/*
 * 0x0: claim a free entry from the circular node ring at *(arg+0x140).
 * With interrupts suspended, take the first entry whose first word is zero
 * (the head itself if it is free, otherwise the first free entry after it),
 * tag that word with `owner`, and advance the ring head to the next free
 * entry at or after the one taken. Returns the claimed entry, or NULL when
 * the ring holds no free entry. The ring layout (word[0] = owner/free flag,
 * word[1] = next) matches sub_35e8/sub_3644.
 */
/* 0x0 */ __attribute__((noipa)) void *sub_0(void *arg, u32 owner)
{
    s32 intr = sceKernelCpuSuspendIntr();
    void **head = *(void ***)((u8 *)arg + 0x140);
    void **node;
    void *result = NULL;

    if (*(u32 *)head == 0) {
        node = (void **)head[1];
        result = head;
        *(u32 *)head = owner;
    } else {
        for (node = (void **)head[1]; node != head; node = (void **)node[1]) {
            if (*(u32 *)node == 0) {
                result = node;
                *(u32 *)node = owner;
                break;
            }
        }
        /* nothing free leaves node == head, so the rotate loop is skipped */
    }
    for (; node != head; node = (void **)node[1]) {
        if (*(u32 *)node == 0) {
            *(void ***)((u8 *)arg + 0x140) = node;
            break;
        }
    }
    sceKernelCpuResumeIntr(intr);
    return result;
}

/* 0x35e8: count ring entries at *(arg+0x140) whose first word is zero. */
/* 0x35e8 */ static __attribute__((noipa)) s32 sub_35e8(void *arg)
{
    s32 intr = sceKernelCpuSuspendIntr();
    void **head = *(void ***)((u8 *)arg + 0x140);
    s32 count = (*(u32 *)head == 0);
    void **node = (void **)head[1];

    while (node != head) {
        count += (*(u32 *)node == 0);
        node = (void **)node[1];
    }
    sceKernelCpuResumeIntr(intr);
    return count;
}

/* 0x3644: clear the first word of every ring entry at *(arg+0x140). */
/* 0x3644 */ static __attribute__((noipa)) void sub_3644(void *arg)
{
    s32 intr = sceKernelCpuSuspendIntr();
    void **head = *(void ***)((u8 *)arg + 0x140);
    void **node;

    if (*(u32 *)head != 0)
        *(u32 *)head = 0;
    for (node = (void **)head[1]; node != head; node = (void **)node[1]) {
        if (*(u32 *)node != 0)
            *(u32 *)node = 0;
    }
    sceKernelCpuResumeIntr(intr);
}

/* 0x8b70: allocate a packet buffer from the context VPL (NULL on failure). */
/* 0x8b70 */ static __attribute__((noipa)) void *sub_8b70(void *ctx, SceSize size)
{
    void *buf = NULL;

    if (sceKernelAllocateVpl(*(SceUID *)((u8 *)ctx + 0x17C), size, &buf, NULL) < 0)
        return NULL;
    return buf;
}

/*
 * Short fixed-length chip commands (retail 0x10034..0x10ba0).  Each grabs the
 * command-buffer slot (*(chip+0x40), chip = *(hwDev+0xB8); body at buf+4),
 * writes a 4-byte header {opcode, 0, len, 0} followed by the running 16-bit
 * transmit sequence number (g_wlanTxSeqNo) in bytes 4..5, byte-swaps the body
 * (sub_b398) and hands it to the transmit helper (sub_f228).
 */

/* 0x10034: "idle" control command (opcode 64). */
/* 0x10034 */ static __attribute__((noipa)) s32 sub_10034(void *hwDev)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 8);
    b[0] = 64;
    b[2] = 8;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    sub_b398(b, 8);
    return sub_f228(hwDev, b, 8);
}

/* 0x109ec: control command (opcode 31, 16-byte body). */
/* 0x109ec */ static __attribute__((noipa)) s32 sub_109ec(void *hwDev)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 16);
    b[0] = 31;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    sub_b398(b, 16);
    return sub_f228(hwDev, b, 16);
}

/* 0x10810: control command (opcode 34, 20-byte body, sub-field 2 at byte 8). */
/* 0x10810 */ static __attribute__((noipa)) s32 sub_10810(void *hwDev)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 20);
    b[0] = 34;
    b[2] = 20;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[8] = 2;
    b[9] = 0;
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    sub_b398(b, 20);
    return sub_f228(hwDev, b, 20);
}

/* 0x10ba0: query command (opcode 73); does not gate on the slot semaphore. */
/* 0x10ba0 */ static __attribute__((noipa)) s32 sub_10ba0(void *hwDev)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    memset(b, 0, 8);
    b[0] = 73;
    b[2] = 8;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    sub_b398(b, 8);
    return sub_f228(hwDev, b, 8);
}

/* 0x10ab8: control command (opcode 40, 12-byte body) carrying a 9-bit channel. */
/* 0x10ab8 */ static __attribute__((noipa)) s32 sub_10ab8(void *hwDev, s32 chan)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 c = (u32)chan & 0x1ff;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 12);
    b[0] = 40;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[9] = (u8)(c >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)c;
    sub_b398(b, 12);
    return sub_f228(hwDev, b, 12);
}

/* 0xf550: control command (opcode 5, 12-byte body); byte 8 is 1 when mode==0,
 * otherwise 2. */
/* 0xf550 */ static __attribute__((noipa)) s32 sub_f550(void *hwDev, s32 mode)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    b[0] = 5;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (mode == 0) ? 1 : 2;
    b[9] = 0;
    sub_b398(b, 12);
    return sub_f228(hwDev, b, 12);
}

/*
 * 0xfa1c / 0xfc5c: control commands (16-byte body) carrying a 6-byte address
 * from *src and a 16-bit value. 0xfa1c uses opcode 38 and returns the transmit
 * status; 0xfc5c uses opcode 36 and returns 0.
 */
/* 0xfa1c */ static __attribute__((noipa)) s32 sub_fa1c(void *hwDev, const u8 *src, s32 val)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 v = (u32)val & 0xffff;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 16);
    b[0] = 38;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    __builtin_memcpy(b + 8, src, 4);
    b[12] = src[4];
    b[13] = src[5];
    b[15] = (u8)(v >> 8);
    b[14] = (u8)v;
    sub_b398(b, 16);
    return sub_f228(hwDev, b, 16);
}

/* 0xfc5c */ static __attribute__((noipa)) s32 sub_fc5c(void *hwDev, const u8 *src, s32 val)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 v = (u32)val & 0xffff;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 16);
    b[0] = 36;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    __builtin_memcpy(b + 8, src, 4);
    b[12] = src[4];
    b[13] = src[5];
    b[15] = (u8)(v >> 8);
    b[14] = (u8)v;
    sub_b398(b, 16);
    sub_f228(hwDev, b, 16);
    return 0;
}

/*
 * 0x10c5c: control command (opcode 65, 12-byte body). p2 selects a bit mask
 * (1 << p2); byte 8 flags p1==0, byte 10 always carries the mask and byte 11
 * carries it only when p3==1.
 */
/* 0x10c5c */ static __attribute__((noipa)) s32 sub_10c5c(void *hwDev, s32 p1, s32 p2, s32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 mask = 1u << (p2 & 31);
    u32 seq;

    memset(b, 0, 12);
    b[0] = 65;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[9] = 0;
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[8] = (p1 == 0) ? 1 : 0;
    b[4] = (u8)seq;
    b[10] = (u8)mask;
    b[11] = (p3 == 1) ? (u8)mask : 0;
    sub_b398(b, 12);
    sub_f228(hwDev, b, 12);
    return 0;
}

/*
 * 0x10d68: control command (opcode 66, 12-byte body). Byte 8 flags p1==0,
 * byte 10 carries p2, byte 11 flags p3!=0.
 */
/* 0x10d68 */ static __attribute__((noipa)) s32 sub_10d68(void *hwDev, s32 p1, s32 p2, s32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 66;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[8] = (p1 == 0) ? 1 : 0;
    b[11] = (p3 != 0) ? 1 : 0;
    b[4] = (u8)seq;
    b[10] = (u8)p2;
    b[9] = 0;
    sub_b398(b, 12);
    sub_f228(hwDev, b, 12);
    return 0;
}

/*
 * 0x10e64: control command (opcode 71, 12-byte body). Byte 8 flags p1!=0,
 * bytes 10..11 carry the 16-bit p2. Returns the transmit status.
 */
/* 0x10e64 */ static __attribute__((noipa)) s32 sub_10e64(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p2 & 0xffff;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 71;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[8] = (p1 != 0) ? 1 : 0;
    b[11] = (u8)(x >> 8);
    b[4] = (u8)seq;
    b[10] = (u8)x;
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[9] = 0;
    sub_b398(b, 12);
    return sub_f228(hwDev, b, 12);
}

/*
 * 0x10f54: control command (opcode 47, 12-byte body) carrying the 16-bit p1 in
 * bytes 8..9. When p1==1 byte 10 additionally flags p2!=0.
 */
/* 0x10f54 */ static __attribute__((noipa)) s32 sub_10f54(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 47;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1)
        b[10] = (p2 == 0) ? 0 : 1;
    sub_b398(b, 12);
    sub_f228(hwDev, b, 12);
    return 0;
}

/*
 * 0x1139c: control command (opcode 121, 41-byte body, padded to 44). Carries
 * the 16-bit p1 in bytes 8..9; when p1==1 a 29-byte record from *src is copied
 * into bytes 12..40.
 */
/* 0x1139c */ static __attribute__((noipa)) s32 sub_1139c(void *hwDev, s32 p1, const u8 *src)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 seq;

    memset(b, 0, 41);
    b[0] = 121;
    b[2] = 41;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1)
        __builtin_memcpy(b + 12, src, 29);
    sub_b398(b, 44);
    sub_f228(hwDev, b, 44);
    return 0;
}

/*
 * 0x114d8: control command (opcode 122, 16-byte body). Carries the 16-bit p1
 * in bytes 8..9; when p1==1 a 6-byte address from *src fills bytes 10..15.
 */
/* 0x114d8 */ static __attribute__((noipa)) s32 sub_114d8(void *hwDev, s32 p1, const u8 *src)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 seq;

    memset(b, 0, 16);
    b[0] = 122;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1)
        __builtin_memcpy(b + 10, src, 6);
    sub_b398(b, 16);
    sub_f228(hwDev, b, 16);
    return 0;
}

/*
 * 0x1160c: control command (opcode 123, 12-byte body). Carries the 16-bit p1
 * in bytes 8..9; when p1==1 bytes 10..11 carry the 16-bit p2.
 */
/* 0x1160c */ static __attribute__((noipa)) s32 sub_1160c(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 y = (u32)p2 & 0xffff;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 123;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1) {
        b[10] = (u8)y;
        b[11] = (u8)(y >> 8);
    }
    sub_b398(b, 12);
    sub_f228(hwDev, b, 12);
    return 0;
}

/*
 * 0x11720: control command (opcode 124, 12-byte body). Carries the 16-bit p1
 * in bytes 8..9; when p1==1 byte 10 flags p2!=0.
 */
/* 0x11720 */ static __attribute__((noipa)) s32 sub_11720(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 124;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1)
        b[10] = (p2 == 0) ? 0 : 1;
    sub_b398(b, 12);
    sub_f228(hwDev, b, 12);
    return 0;
}

/*
 * 0x11830: control command (opcode 125, 12-byte body). Carries the 16-bit p1
 * in bytes 8..9; when p1==1 bytes 10..11 carry the 16-bit p2.
 */
/* 0x11830 */ static __attribute__((noipa)) s32 sub_11830(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 y = (u32)p2 & 0xffff;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 125;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1) {
        b[10] = (u8)y;
        b[11] = (u8)(y >> 8);
    }
    sub_b398(b, 12);
    sub_f228(hwDev, b, 12);
    return 0;
}

/*
 * 0x108e8: control command (opcode 29, 48-byte body). Byte 8 flags p1!=1,
 * bytes 10..11 carry the 16-bit p2. Returns the transmit status.
 */
/* 0x108e8 */ static __attribute__((noipa)) s32 sub_108e8(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 y = (u32)p2 & 0xffff;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 48);
    b[0] = 29;
    b[2] = 48;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[11] = (u8)(y >> 8);
    b[4] = (u8)seq;
    b[10] = (u8)y;
    b[8] = (p1 != 1) ? 1 : 0;
    b[9] = 0;
    sub_b398(b, 48);
    return sub_f228(hwDev, b, 48);
}

/*
 * 0xf8b4: 24-byte command (opcode 18). Bytes 8..13 carry a 6-byte address
 * from *src, bytes 14..15/16..17/18..19 carry the 16-bit v3/v5/v4 and bytes
 * 20..23 carry the 32-bit w. Returns the transmit status.
 */
/* 0xf8b4 */ static __attribute__((noipa)) s32 sub_f8b4(void *hwDev, u32 w, const u8 *src,
                                                 s32 v3, s32 v4, s32 v5)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x3 = (u32)v3 & 0xffff;
    u32 x4 = (u32)v4 & 0xffff;
    u32 x5 = (u32)v5 & 0xffff;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 24);
    b[0] = 18;
    b[2] = 24;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    __builtin_memcpy(b + 8, src, 4);
    b[12] = src[4];
    b[13] = src[5];
    b[14] = (u8)x3;
    b[15] = (u8)(x3 >> 8);
    b[16] = (u8)x5;
    b[17] = (u8)(x5 >> 8);
    b[18] = (u8)x4;
    b[19] = (u8)(x4 >> 8);
    b[20] = (u8)w;
    b[21] = (u8)(w >> 8);
    b[22] = (u8)(w >> 16);
    b[23] = (u8)(w >> 24);
    sub_b398(b, 24);
    return sub_f228(hwDev, b, 24);
}

/*
 * 0xfb30: 17-byte command (opcode 17, rounded to a 20-byte transfer). Bytes
 * 8..13 carry a 6-byte address from *src, byte 14 flags p2==1 and bytes
 * 15..16 carry the 16-bit p3.
 */
/* 0xfb30 */ static __attribute__((noipa)) s32 sub_fb30(void *hwDev, const u8 *src,
                                                 s32 p2, s32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x3 = (u32)p3 & 0xffff;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 17);
    b[0] = 17;
    b[2] = 17;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    __builtin_memcpy(b + 8, src, 4);
    b[12] = src[4];
    b[13] = src[5];
    b[14] = (p2 == 1) ? 1 : 0;
    b[16] = (u8)(x3 >> 8);
    b[15] = (u8)x3;
    sub_b398(b, 20);
    return sub_f228(hwDev, b, 20);
}

/*
 * 0x10100: 16-byte command (opcode 25, fields written individually without a
 * memset). Rejects p2 > 0xffff with -1. Bytes 10..11 carry the 16-bit p2;
 * when p1==1 byte 8 is set and bytes 12..15 carry the 32-bit p3.
 */
/* 0x10100 */ static __attribute__((noipa)) s32 sub_10100(void *hwDev, s32 p1, s32 p2, u32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 y = (u32)p2 & 0xffff;
    u32 seq;

    if ((u32)p2 > 0xffff)
        return -1;
    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    b[0] = 25;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[11] = (u8)(y >> 8);
    b[4] = (u8)seq;
    b[10] = (u8)y;
    if (p1 == 1) {
        b[13] = (u8)(p3 >> 8);
        b[14] = (u8)(p3 >> 16);
        b[15] = (u8)(p3 >> 24);
        b[8] = 1;
        b[9] = 0;
        b[12] = (u8)p3;
    } else {
        b[8] = 0;
        b[9] = 0;
        b[12] = 0;
        b[13] = 0;
        b[14] = 0;
        b[15] = 0;
    }
    sub_b398(b, 16);
    return sub_f228(hwDev, b, 16);
}

/*
 * 0x10254: 16-byte command (opcode 26). Identical layout to sub_10100 but a
 * different opcode.
 */
/* 0x10254 */ static __attribute__((noipa)) s32 sub_10254(void *hwDev, s32 p1, s32 p2, u32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 y = (u32)p2 & 0xffff;
    u32 seq;

    if ((u32)p2 > 0xffff)
        return -1;
    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    b[0] = 26;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[11] = (u8)(y >> 8);
    b[4] = (u8)seq;
    b[10] = (u8)y;
    if (p1 == 1) {
        b[13] = (u8)(p3 >> 8);
        b[14] = (u8)(p3 >> 16);
        b[15] = (u8)(p3 >> 24);
        b[8] = 1;
        b[9] = 0;
        b[12] = (u8)p3;
    } else {
        b[8] = 0;
        b[9] = 0;
        b[12] = 0;
        b[13] = 0;
        b[14] = 0;
        b[15] = 0;
    }
    sub_b398(b, 16);
    return sub_f228(hwDev, b, 16);
}

/*
 * 0x103a8: 16-byte command (opcode 27). Identical layout to sub_10100 but a
 * different opcode.
 */
/* 0x103a8 */ static __attribute__((noipa)) s32 sub_103a8(void *hwDev, s32 p1, s32 p2, u32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 y = (u32)p2 & 0xffff;
    u32 seq;

    if ((u32)p2 > 0xffff)
        return -1;
    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    b[0] = 27;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[11] = (u8)(y >> 8);
    b[4] = (u8)seq;
    b[10] = (u8)y;
    if (p1 == 1) {
        b[13] = (u8)(p3 >> 8);
        b[14] = (u8)(p3 >> 16);
        b[15] = (u8)(p3 >> 24);
        b[8] = 1;
        b[9] = 0;
        b[12] = (u8)p3;
    } else {
        b[8] = 0;
        b[9] = 0;
        b[12] = 0;
        b[13] = 0;
        b[14] = 0;
        b[15] = 0;
    }
    sub_b398(b, 16);
    return sub_f228(hwDev, b, 16);
}

/*
 * 0x104fc: 142-byte command (opcode 22, rounded to a 144-byte transfer) that
 * carries a variable-length (< 129) payload. Bytes 8..9/10..11 carry the
 * 16-bit p1/p2, bytes 12..13 the payload length and bytes 14.. the payload.
 * Rejects len >= 129 with -2.
 */
/* 0x104fc */ static __attribute__((noipa)) s32 sub_104fc(void *hwDev, s32 p1, s32 p2,
                                                   s32 len, const u8 *src)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x1 = (u32)p1 & 0xffff;
    u32 x2 = (u32)p2 & 0xffff;
    u32 xl = (u32)len & 0xffff;
    u32 seq;

    if ((u32)len >= 129)
        return -2;
    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 142);
    b[0] = 22;
    b[2] = 142;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[9] = (u8)(x1 >> 8);
    b[11] = (u8)(x2 >> 8);
    b[13] = (u8)(xl >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x1;
    b[10] = (u8)x2;
    b[12] = (u8)xl;
    b[5] = (u8)((seq & 0xffff) >> 8);
    memcpy(b + 14, src, len);
    sub_b398(b, 144);
    sub_f228(hwDev, b, 144);
    return 0;
}

/*
 * 0x111f4: 42-byte command (opcode 53, rounded to a 44-byte transfer). Bytes
 * 8..9 carry the 16-bit p1; for p1 in {1,3,5,7} bytes 10..41 carry a 32-byte
 * payload from *src.
 */
/* 0x111f4 */ static __attribute__((noipa)) s32 sub_111f4(void *hwDev, s32 p1, const u8 *src)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 seq;

    memset(b, 0, 42);
    b[0] = 53;
    b[2] = 42;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1 || x == 3 || x == 5 || x == 7)
        __builtin_memcpy(b + 10, src, 32);
    sub_b398(b, 44);
    sub_f228(hwDev, b, 44);
    return 0;
}

/*
 * 0x11064: 42-byte command (opcode 52, rounded to a 44-byte transfer). Like
 * sub_111f4 but the 32-byte payload is copied only for p1 in {1,3}.
 */
/* 0x11064 */ static __attribute__((noipa)) s32 sub_11064(void *hwDev, s32 p1, const u8 *src)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 x = (u32)p1 & 0xffff;
    u32 seq;

    memset(b, 0, 42);
    b[0] = 52;
    b[2] = 42;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)x;
    b[9] = (u8)(x >> 8);
    if (x == 1 || x == 3)
        __builtin_memcpy(b + 10, src, 32);
    sub_b398(b, 44);
    sub_f228(hwDev, b, 44);
    return 0;
}

/*
 * 0xe0a0: 12-byte command (opcode 28). When p1 != 0 the command carries a
 * cleared selector; otherwise byte 8 is set and byte 10 encodes p2 (0->4,
 * 1->2) with bit 0 reflecting p3 == 1.
 */
/* 0xe0a0 */ static __attribute__((noipa)) s32 sub_e0a0(void *hwDev, s32 p1, s32 p2, s32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    memset(b, 0, 12);
    b[0] = 28;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    if (p1 != 0) {
        b[8] = 0;
        b[9] = 0;
    } else {
        u8 f = 0;
        b[8] = 1;
        b[9] = 0;
        if (p2 == 1)
            f = 2;
        else if (p2 == 0)
            f = 4;
        if (p3 == 1)
            f |= 1;
        b[10] = f;
    }
    sub_b398(b, 12);
    return sub_f228(hwDev, b, 12);
}

/*
 * 0xe298: 12-byte command (opcode 33) with driver-state bookkeeping. The p1
 * selector sets the command byte and updates chip/device state, then the
 * 0xFFFFF9FF event-flag bits are cleared. Byte 10 reflects p2 == 1. Returns a
 * negative transmit error, else 1 for the p1==3 reset and 0 otherwise.
 */
/* 0xe298 */ static __attribute__((noipa)) s32 sub_e298(void *hwDev, s32 p1, s32 p2)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;
    s32 seed = 0;
    s32 r;

    memset(b, 0, 12);
    b[0] = 33;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    if (p1 == 2) {
        b[8] = 49;
        b[9] = 0;
        *(u32 *)((u8 *)chip + 48) = 0;
        *(u32 *)((u8 *)hwDev + 1512) = 0;
    } else if (p1 == 1) {
        b[8] = 48;
        b[9] = 0;
        *(u32 *)((u8 *)chip + 48) = 33;
        *(u32 *)((u8 *)hwDev + 1512) = 0;
    } else if (p1 == 3) {
        b[8] = 52;
        b[9] = 0;
        *(u32 *)((u8 *)chip + 48) = 1;
        seed = 1;
    }
    sceKernelClearEventFlag(*(SceUID *)((u8 *)chip + 56), 0xFFFFF9FF);
    b[10] = (p2 == 1) ? 1 : 0;
    b[11] = 0;
    sub_b398(b, 12);
    r = sub_f228(hwDev, b, 12);
    return (r < 0) ? r : seed;
}

/*
 * 0xf640: 12-byte command (opcode 30). When the request word p1[0] is set, the
 * command is enabled (byte 8 = 1) and p1[4] indexes a small code table whose
 * 16-bit entry is stored little-endian into bytes 10..11; otherwise the command
 * is issued disabled with those bytes clear.
 */
/* 0xf640 */ static __attribute__((noipa)) s32 sub_f640(void *hwDev, const u8 *p1)
{
    static const u16 codeTbl[8] = { 3, 4, 5, 6, 7, 8, 9, 10 };
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;
    u8 on;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 12);
    b[0] = 30;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[9] = 0;
    on = (*(const u16 *)(p1 + 0) != 0) ? 1 : 0;
    b[8] = on;
    if (on) {
        u16 e = codeTbl[*(const u16 *)(p1 + 4)];
        b[10] = (u8)e;
        b[11] = (u8)(e >> 8);
    } else {
        b[10] = 0;
        b[11] = 0;
    }
    sub_b398(b, 12);
    return sub_f228(hwDev, b, 12);
}

/*
 * 0xf760: 12-byte command (opcode 32). The mode selects a single-bit code from
 * {1,2,4,8}; modes >= 4 use 4. Only codes with bit0/bit1 set (modes 0 and 1)
 * carry a body: byte 8 = the code and bytes 10..11 = the 16-bit argument p2.
 */
/* 0xf760 */ static __attribute__((noipa)) s32 sub_f760(void *hwDev, s32 mode, s32 p2)
{
    const u16 codeBits[4] = { 1, 2, 4, 8 };
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;
    u16 v = (mode < 4) ? codeBits[mode] : 4;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 12);
    b[0] = 32;
    b[2] = 12;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[9] = (u8)(v >> 8);
    if ((v & 0xff) & 3) {
        b[8] = (u8)v;
        b[11] = (u8)((u32)p2 >> 8);
        b[10] = (u8)p2;
    }
    sub_b398(b, 12);
    return sub_f228(hwDev, b, 12);
}

/*
 * 0xdac4: 204-byte command (opcode 16) that maintains the hardware's MAC
 * address filter list. p1 selects the operation: 0 and 2 add the supplied
 * address (differing only in the flag byte), 1 removes it. The built command
 * carries the full resulting list. Early failures release the semaphore and
 * return a negative code or 1; success is deferred to the submit helper.
 */
/* 0xdac4 */ static __attribute__((noipa)) s32 sub_dac4(void *hwDev, s32 p1, const u8 *arg)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 204);
    b[0] = 16;
    b[2] = 204;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    if (p1 == 1) {
        u32 scanned = 0;
        u32 copied = 0;
        const u8 *slot = (const u8 *)chip + 132;
        u8 *dst = b + 12;

        if (*(u32 *)((u8 *)chip + 128) == 0) {
            sceKernelSignalSema(*(SceUID *)buf, 1);
            return -3;
        }
        b[8] = (u8)p1;
        b[9] = 0;
        while (scanned < *(u32 *)((u8 *)chip + 128)) {
            if (memcmp(slot, arg, 6) != 0) {
                memcpy(dst, slot, 6);
                copied++;
                dst += 6;
            }
            scanned++;
            slot += 6;
        }
        if (copied == scanned) {
            sceKernelSignalSema(*(SceUID *)buf, 1);
            return 1;
        }
        {
            u32 n = (u32)(*(u16 *)((u8 *)chip + 128)) - 1;
            b[10] = (u8)n;
            b[11] = (u8)(n >> 8);
        }
    } else if (p1 == 0 || p1 == 2) {
        u32 idx = 0;

        b[8] = (p1 == 0) ? 1 : 0;
        b[9] = 0;
        for (;;) {
            const u8 *slot = (const u8 *)chip + 132 + idx * 6;
            if (slot[0] == 0)
                break;
            if (memcmp(slot, arg, 6) == 0) {
                sceKernelSignalSema(*(SceUID *)buf, 1);
                return 1;
            }
            memcpy(b + 12 + idx * 6, slot, 6);
            idx++;
            if (idx >= 32)
                break;
        }
        if (idx >= 32) {
            sceKernelSignalSema(*(SceUID *)buf, 1);
            return -2;
        }
        memcpy(b + 12 + idx * 6, arg, 6);
        idx++;
        b[10] = (u8)idx;
        b[11] = (u8)(idx >> 8);
    }
    sub_b398(b, 204);
    return sub_f228(hwDev, b, 204);
}

/*
 * 0xd214: 76-byte command (opcode 6) that programs a channel scan. It derives
 * the regulatory domain from the hardware state, then either serializes the
 * caller's scan descriptor (expanding a channel bitmap into a channel list via
 * the per-domain table and clamping three dwell-time fields to 16 bits) or, in
 * the absence of a descriptor, fills in a default full-domain scan.
 */
/* 0xd214 */ static __attribute__((noipa)) s32 sub_d214(void *hwDev, s32 p1, const u8 *arg)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    void *dev2 = *(void **)((u8 *)hwDev + 0xFC);
    u16 tmp = (u16)(*(u16 *)((u8 *)dev2 + 0xB0) >> 8);
    s32 domain;
    u32 seq;
    s32 i;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 72);
    b[0] = 6;
    b[2] = 72;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    domain = sub_3cd8(&tmp);
    if (arg != NULL) {
        static const u8 t1[3] = { 2, 1, 3 };
        static const u8 t2[2] = { 0, 1 };
        u32 mask;
        u16 c;
        s32 count;

        b[10] = t1[*(const u32 *)arg];
        memcpy(b + 11, arg + 4, 38);
        b[49] = t2[arg[42]];
        {
            u32 v = *(const u32 *)(arg + 44);
            c = (v > 0xffff) ? (u16)0xffff : (u16)v;
        }
        b[50] = (u8)c;
        b[51] = (u8)(c >> 8);
        mask = *(const u32 *)(arg + 48);
        count = 0;
        for (i = 0; i < 14; i++) {
            if (mask & (1u << i)) {
                u8 ch = sub_3d10(domain, i);
                if (ch != 0)
                    b[52 + count++] = ch;
            }
        }
        {
            u32 v = *(const u32 *)(arg + 52);
            c = (v > 0xffff) ? (u16)0xffff : (u16)v;
        }
        b[66] = (u8)c;
        b[67] = (u8)(c >> 8);
        {
            u32 v = *(const u32 *)(arg + 56);
            c = (v > 0xffff) ? (u16)0xffff : (u16)v;
        }
        b[68] = (u8)c;
        b[69] = (u8)(c >> 8);
    } else {
        b[10] = 3;
        memset(b + 11, 0xFF, 6);
        memset(b + 17, 0, 32);
        b[49] = 0;
        b[50] = 20;
        b[51] = 0;
        for (i = 0; i < 14; i++)
            b[52 + i] = sub_3d10(domain, i);
        b[66] = 12;
        b[67] = 0;
        b[68] = 24;
        b[69] = 0;
    }
    b[8] = (p1 != 0) ? 1 : 0;
    b[9] = 0;
    sub_b398(b, 72);
    return sub_f228(hwDev, b, 72);
}

/*
 * 0xe9f8: 60-byte command (opcode 67). With no descriptor it sends the bare
 * header; otherwise it serializes a 32-byte parameter block plus several
 * scalar fields from the caller's descriptor. Does not wait on the semaphore.
 */
/* 0xe9f8 */ static __attribute__((noipa)) s32 sub_e9f8(void *hwDev, s32 p1, const u8 *arg)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    memset(b, 0, 57);
    b[0] = 67;
    b[2] = 57;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    if (arg != NULL) {
        b[8] = (p1 == 1) ? 1 : 0;
        b[9] = 0;
        b[10] = (arg[0] == 1) ? 2 : 1;
        b[11] = (arg[3] != 0) ? 0x80 : 4;
        b[12] = arg[1];
        b[13] = arg[2];
        memcpy(b + 14, arg + 4, 32);
        b[47] = arg[36];
        b[48] = arg[37];
        b[49] = arg[38];
        b[50] = arg[39];
        b[51] = arg[40];
        b[52] = arg[41];
        b[53] = arg[42];
        b[54] = arg[43];
        b[55] = 0xE8;
        b[56] = 3;
    }
    sub_b398(b, 60);
    return sub_f228(hwDev, b, 60);
}

/*
 * 0xf0a0: 16-byte command (opcode 50). When p1 == 1 it embeds a single WPA
 * (00:50:f2) cipher suite whose type byte is selected by p2 (1 or 2) and sets
 * a presence flag from p3; otherwise it sends the bare header.
 */
/* 0xf0a0 */ static __attribute__((noipa)) s32 sub_f0a0(void *hwDev, u32 p1, s32 p2, s32 p3)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    memset(b, 0, 16);
    b[0] = 50;
    b[2] = 16;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[8] = (u8)p1;
    b[9] = (u8)((p1 & 0xffff) >> 8);
    if ((p1 & 0xffff) == 1) {
        if (p2 == 1) {
            b[10] = 0x00;
            b[11] = 0x50;
            b[12] = 0xf2;
            b[13] = 0x01;
        } else if (p2 == 2) {
            b[10] = 0x00;
            b[11] = 0x50;
            b[12] = 0xf2;
            b[13] = 0x02;
        }
        b[14] = (p3 != 0) ? 1 : 0;
        b[15] = 0;
    }
    sub_b398(b, 16);
    sub_f228(hwDev, b, 16);
    return 0;
}

/*
 * 0xecec: 268-byte command (opcode 48) carrying a WPA or RSN security
 * information element. When arg[136] is set it emits a WPA (00:50:f2) vendor
 * IE; otherwise an RSN (00:0f:ac) IE, or nothing when arg[142] is also clear.
 * Each cipher/AKM suite's selector byte is chosen by priority-testing the bits
 * of the matching flags byte. Does not wait on the command semaphore.
 */
/* 0xecec */ static __attribute__((noipa)) s32 sub_ecec(void *hwDev, u32 p1, const u8 *arg)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    memset(b, 0, 267);
    b[0] = 48;
    b[2] = 11;
    b[3] = 1;
    b[1] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[9] = (u8)((p1 & 0xffff) >> 8);
    b[8] = (u8)p1;

    if (arg[136] != 0) {
        /* WPA (00:50:f2) vendor-specific IE. */
        b[10] = 0xDD;
        b[12] = 0x00;
        b[13] = 0x50;
        b[14] = 0xf2;
        b[15] = 1;
        b[16] = 1;
        b[17] = 0;
        b[18] = 0x00;
        b[19] = 0x50;
        b[20] = 0xf2;
        if (arg[137] & 1) b[21] = 1;
        if (arg[137] & 2) b[21] = 5;
        if (arg[137] & 4) b[21] = 2;
        if (arg[137] & 8) b[21] = 4;
        b[22] = 1;
        b[23] = 0;
        b[24] = 0x00;
        b[25] = 0x50;
        b[26] = 0xf2;
        if (arg[138] & 4) b[27] = 2;
        if (arg[138] & 8) b[27] = 4;
        b[28] = 1;
        b[29] = 0;
        b[30] = 0x00;
        b[31] = 0x50;
        b[32] = 0xf2;
        if (arg[139] & 1) b[33] = 1;
        if (arg[139] & 2) b[33] = 2;
        b[11] = 22;
    } else if (arg[142] != 0) {
        /* RSN (00:0f:ac) IE. */
        b[10] = 48;
        b[12] = 1;
        b[13] = 0;
        b[14] = 0x00;
        b[15] = 0x0f;
        b[16] = 0xac;
        if (arg[143] & 1) b[17] = 1;
        if (arg[143] & 2) b[17] = 5;
        if (arg[143] & 4) b[17] = 2;
        if (arg[143] & 8) b[17] = 4;
        b[18] = 1;
        b[19] = 0;
        b[20] = 0x00;
        b[21] = 0x0f;
        b[22] = 0xac;
        if (arg[144] & 1) b[23] = 1;
        if (arg[144] & 2) b[23] = 5;
        if (arg[144] & 4) b[23] = 2;
        if (arg[144] & 8) b[23] = 4;
        b[24] = 1;
        b[25] = 0;
        b[26] = 0x00;
        b[27] = 0x0f;
        b[28] = 0xac;
        if (arg[145] & 1) b[29] = 1;
        if (arg[145] & 2) b[29] = 2;
        b[30] = 0;
        b[31] = 0;
        b[11] = 20;
    }

    sub_b398(b, 268);
    sub_f228(hwDev, b, 268);
    return 0;
}

/*
 * 0xfd74: 104-byte command (opcode 44). Serializes the caller's association
 * descriptor: a 32-byte parameter block, several scalars, the channel index
 * resolved from the frequency at arg+76, a 6-bit flags byte from arg+48 and a
 * variable-length list of up to eight rate/flag pairs starting at arg+96.
 */
/* 0xfd74 */ static __attribute__((noipa)) s32 sub_fd74(void *hwDev, const u8 *arg, u32 p2, u32 p3, const u8 *p4)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;
    s32 i;

    (void)p3;
    (void)p4;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 103);
    b[0] = 44;
    b[2] = 103;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[92] = (u8)((p2 & 0xffff) >> 8);
    b[91] = (u8)p2;

    memcpy(b + 8, arg + 4, 4);
    b[12] = arg[8];
    b[13] = arg[9];
    memcpy(b + 14, arg + 12, 32);
    b[46] = (*(const u32 *)(arg + 92) != 0) ? 1 : 2;
    b[47] = arg[60];
    b[48] = arg[61];
    b[49] = arg[50];
    b[66] = 3;
    b[67] = 1;
    b[68] = (u8)sub_3dc8(*(const u32 *)(arg + 76));
    b[73] = 6;
    b[74] = 2;
    b[75] = arg[64];
    b[76] = arg[65];
    b[81] = (u8)(*(const u32 *)(arg + 48) & 0x3f);

    for (i = 0; i < 8; i++) {
        u8 v = arg[97 + 2 * i];
        if (v == 0)
            break;
        b[83 + i] = (u8)((arg[96 + 2 * i] == 0 ? 0x80 : 0) | v);
    }

    sub_b398(b, 104);
    return sub_f228(hwDev, b, 104);
}

/*
 * 0xd844: 80-byte command (opcode 19). Carries four 20-byte records from the
 * caller's buffer. Each record's u32 index selects a type (0..3) and a copy
 * length; non-zero types copy the record's payload into the command body.
 */
/* 0xd844 */ static __attribute__((noipa)) s32 sub_d844(void *hwDev, const u8 *arg)
{
    const u16 typeTbl[5] = { 0, 1, 2, 3, 4 };
    const u32 lenTbl[4] = { 0, 5, 13, 16 };
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;
    s32 idx;
    u8 type;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 80);
    b[0] = 19;
    b[2] = 80;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    b[9] = 0;
    b[8] = (*(const u32 *)arg == 1) ? 2 : 4;
    b[10] = arg[4];
    b[11] = arg[5];

    idx = *(const s32 *)(arg + 8);
    type = (idx < 4) ? (u8)typeTbl[idx] : 0;
    b[12] = type;
    if (type != 0)
        memcpy(b + 16, arg + 12, lenTbl[type]);
    idx = *(const s32 *)(arg + 28);
    type = (idx < 4) ? (u8)typeTbl[idx] : 0;
    b[13] = type;
    if (type != 0)
        memcpy(b + 32, arg + 32, lenTbl[type]);
    idx = *(const s32 *)(arg + 48);
    type = (idx < 4) ? (u8)typeTbl[idx] : 0;
    b[14] = type;
    if (type != 0)
        memcpy(b + 48, arg + 52, lenTbl[type]);
    idx = *(const s32 *)(arg + 68);
    type = (idx < 4) ? (u8)typeTbl[idx] : 0;
    b[15] = type;
    if (type != 0)
        memcpy(b + 64, arg + 72, lenTbl[type]);

    sub_b398(b, 80);
    return sub_f228(hwDev, b, 80);
}

/*
 * 0xd578: 80-byte command (opcode 43) serialized from the caller's config
 * structure. Copies a 32-byte block, several scalar fields, a conditional
 * block selected by the u32 at arg+60, and the eight low bits of the u32 at
 * arg+80 packed into one flags byte.
 */
/* 0xd578 */ static __attribute__((noipa)) s32 sub_d578(void *hwDev, const u8 *arg)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 79);
    b[0] = 43;
    b[2] = 79;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;
    memcpy(b + 8, arg + 6, 32);
    b[40] = (*(const u32 *)(arg + 40) != 0) ? 1 : 2;
    b[41] = arg[44];
    b[42] = arg[45];
    b[43] = arg[48];
    b[44] = 6;
    b[45] = 2;
    b[46] = arg[72];
    b[47] = arg[73];
    if (*(const u32 *)(arg + 60) != 0) {
        b[52] = 3;
        b[53] = 1;
        b[54] = arg[64];
    } else {
        b[52] = 2;
        b[53] = 5;
        b[54] = arg[64];
        b[55] = arg[65];
        b[56] = arg[66];
        b[57] = arg[67];
        b[58] = arg[68];
    }
    b[59] = arg[76];
    b[60] = arg[77];
    b[61] = (u8)(*(const u32 *)(arg + 80));
    sub_b398(b, 80);
    return sub_f228(hwDev, b, 80);
}

/*
 * 0x10648: 20-byte command (opcode 34). Selects the p1-th 10-byte record from a
 * fixed 5-entry template and copies it into the command body: the record's
 * first halfword becomes bytes 8..9 and its remaining eight bytes become bytes
 * 12..19 (bytes 10..11 stay clear).
 */
/* 0x10648 */ static __attribute__((noipa)) s32 sub_10648(void *hwDev, s32 p1)
{
    const u8 tpl[50] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        1, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        1, 0, 1, 0, 0, 0, 0, 0, 0, 0,
        1, 0, 2, 0, 0, 0, 0, 0, 0, 0,
        1, 0, 3, 0, 0, 0, 0, 0, 0, 0,
    };
    const u8 *rec = tpl + p1 * 10;
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    u32 seq;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);
    memset(b, 0, 20);
    b[0] = 34;
    b[2] = 20;
    b[1] = 0;
    b[3] = 0;
    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[4] = (u8)seq;
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[8] = rec[0];
    b[9] = rec[1];
    memcpy(b + 12, rec + 2, 8);
    sub_b398(b, 20);
    return sub_f228(hwDev, b, 20);
}

/*
 * retail rodata table used by commands 257/258 to translate the 32-bit
 * selector at arg[0] into a 16-bit channel/rate code (0xFFFF when unknown).
 */
static const struct { u32 key; u16 val; u16 pad; } g_wlanJoinChanMap[5] = {
    { 0x0101010A, 0, 0 },
    { 0x0101010B, 1, 0 },
    { 0x02010101, 5, 0 },
    { 0x02010104, 8, 0 },
    { 0x02010102, 6, 0 },
};

/* retail rodata: command 267 channel-index lookup (identity over 0..2). */
static const u32 g_wlanGmChanTab[3] = { 0, 1, 2 };

/* 0x13c1c: issue a command synchronously / build command buffer. */
__attribute__((noipa)) static s32 sub_13c1c(void *hwDev, s32 cmd, void *arg)
{
    u8 *cfg = *(u8 **)((u8 *)hwDev + 0xB8);
    s32 r;

    switch (cmd) {
    case 2:
        r = sub_d214(hwDev, 0, arg);
        return (r >= 0) ? 0 : -2000;
    case 3: {
        u32 w = *(u32 *)((u8 *)arg + 4);
        u32 flags = ((w >> 16) & 0xFF)
                  | (((w >> 24) & 1) << 10)
                  | (((w >> 25) & 1) << 11);
        flags = (w & 0x04000000) ? (flags | 0x2000) : (flags & 0xFFFF);
        r = sub_f8b4(hwDev, 0, arg, *(u16 *)((u8 *)arg + 8),
                     *(u16 *)((u8 *)arg + 12), flags);
        goto errmap;
    }
    case 4:
        r = sub_fa1c(hwDev, arg, *(u16 *)((u8 *)arg + 6));
        goto errmap;
    case 6:
        r = sub_fd74(hwDev, arg, *(u32 *)((u8 *)arg + 152),
                     *(u32 *)((u8 *)arg + 156), (u8 *)arg + 164);
        goto errmap;
    case 7:
        r = sub_d578(hwDev, arg);
        goto errmap;
    case 8:
        r = sub_10034(hwDev);
        goto errmap;
    case 9:
        r = sub_10ab8(hwDev, *(u32 *)arg);
        goto errmap;
    case 10:
        r = sub_fb30(hwDev, (u8 *)arg + 4, *(u32 *)arg, 0);
        goto errmap;
    case 11:
        r = sub_fc5c(hwDev, arg, *(u16 *)((u8 *)arg + 6));
        goto errmap;
    case 12: {
        u16 v1 = *(u16 *)arg;
        s32 mode = (v1 == 1) ? 1 : (v1 == 2) ? 2 : (v1 == 3) ? 3 : 0;
        if (mode == 3 && *(u32 *)(cfg + 48) != 3) {
            sceKernelClearEventFlag(*(SceUID *)(cfg + 56), ~0x400u);
            return 1;
        }
        r = sub_e298(hwDev, mode, 0);
        if (r >= 0)
            return r;
        return (mode == 3) ? 1 : -2000;
    }
    case 14:
        r = sub_d844(hwDev, arg);
        goto errmap;
    case 16:
        return sub_10ba0(hwDev);
    case 17:
        r = sub_dac4(hwDev, 0, arg);
        if (r == -1)
            return -2000;
        if (r == -2)
            return 2;
        return 0;
    case 18:
        r = sub_dac4(hwDev, 1, arg);
        if (r == -1)
            return -2000;
        if (r == 1)
            return 1;
        if (r == -3)
            return -3;
        return 0;
    case 257:
    case 258: {
        u32 key = *(u32 *)arg;
        u16 val = 0xFFFF;
        s32 i;
        for (i = 0; i < 5; i++) {
            if (g_wlanJoinChanMap[i].key == key) {
                val = g_wlanJoinChanMap[i].val;
                break;
            }
        }
        r = sub_104fc(hwDev, (cmd == 257), val & 0xFFFF,
                      *(s32 *)((u8 *)arg + 4), *(const u8 **)((u8 *)arg + 8));
        goto errmap;
    }
    case 259:
        r = sub_10648(hwDev, *(u32 *)arg);
        goto errmap;
    case 260:
        r = sub_10810(hwDev);
        goto errmap;
    case 261: {
        u16 w[3];
        w[0] = 1;
        w[2] = *(u8 *)((u8 *)arg + 1);
        r = sub_f640(hwDev, (const u8 *)w);
        goto errmap;
    }
    case 262: {
        u16 w[3];
        w[0] = 0;
        r = sub_f640(hwDev, (const u8 *)w);
        goto errmap;
    }
    case 263: {
        u32 v1 = *(u32 *)((u8 *)arg + 4);
        r = sub_f760(hwDev, (*(u32 *)arg != 0),
                     (v1 == 0) ? 1 : (v1 == 1) ? 2 : 0xFFFF);
        goto errmap;
    }
    case 264:
        r = sub_f760(hwDev, (*(u32 *)arg != 0) ? 3 : 2, 0);
        goto errmap;
    case 265:
    case 266:
        r = sub_108e8(hwDev, (cmd != 265), *(u32 *)arg);
        goto errmap;
    case 267:
        r = sub_e0a0(hwDev, 0, (s32)g_wlanGmChanTab[*(u32 *)arg], 1);
        goto errmap;
    case 268:
        r = sub_e0a0(hwDev, 1, 0, 0);
        goto errmap;
    case 513:
        memcpy((u8 *)arg + 6, cfg + 12, 4);
        *(u16 *)((u8 *)arg + 10) = (u16)*(s16 *)(cfg + 16);
        *(u16 *)((u8 *)arg + 12) = *(u16 *)(cfg + 20);
        *(u32 *)((u8 *)arg + 16) = *(u32 *)(cfg + 24);
        return 1;
    case 514: {
        u32 v1 = *(u32 *)arg;
        s32 p;
        if (v1 == 1)
            return -1;
        p = (v1 == 4) ? 2 : (v1 == 3) ? 0 : 1;
        sub_f550(hwDev, p);
        return 0;
    }
    case 516: {
        void *ctx = *(void **)((u8 *)hwDev + 252);
        u8 *buf = sub_8b70(ctx, 44);
        memset(buf, 0, 44);
        buf[0] = (*(u32 *)((u8 *)arg + 4) != 0);
        buf[1] = *(u8 *)((u8 *)arg + 8);
        buf[2] = *(u8 *)((u8 *)arg + 12);
        buf[3] = *(u8 *)((u8 *)arg + 64);
        memcpy(buf + 4, (u8 *)arg + 16, 32);
        *(u16 *)(buf + 36) = *(u16 *)((u8 *)arg + 48);
        *(u16 *)(buf + 38) = *(u16 *)((u8 *)arg + 52);
        *(u16 *)(buf + 40) = *(u16 *)((u8 *)arg + 56);
        *(u16 *)(buf + 42) = *(u16 *)((u8 *)arg + 60);
        r = sub_e9f8(hwDev, *(u32 *)arg, buf);
        sub_8bd4(ctx);
        return r;
    }
    case 518:
    case 519:
        return sub_10c5c(hwDev, (cmd != 518), *(u32 *)arg,
                         (*(u32 *)((u8 *)arg + 4) != 0));
    case 520:
    case 521:
        return sub_10d68(hwDev, (cmd != 520), *(u32 *)arg,
                         (*(u32 *)((u8 *)arg + 4) == 1));
    case 522:
    case 523:
        r = sub_10100(hwDev, (cmd != 522), *(u16 *)arg,
                      *(u32 *)((u8 *)arg + 4));
        goto errmap;
    case 524:
    case 525:
        r = sub_10254(hwDev, (cmd != 524), *(u16 *)arg,
                      *(u32 *)((u8 *)arg + 4));
        goto errmap;
    case 526:
    case 527:
        r = sub_103a8(hwDev, (cmd != 526), *(u16 *)arg,
                      *(u32 *)((u8 *)arg + 4));
        goto errmap;
    case 769: {
        void *ctx = *(void **)((u8 *)hwDev + 252);
        u8 *buf = sub_8b70(ctx, 76);
        s32 i, n, cnt;
        u8 **array;

        memset(buf, 0, 76);
        buf[0] = (*(u8 *)arg != 0);
        buf[1] = *(u8 *)((u8 *)arg + 1);
        buf[2] = *(u8 *)((u8 *)arg + 2);
        buf[3] = *(u8 *)((u8 *)arg + 3);
        buf[4] = (*(u8 *)((u8 *)arg + 4) == 0);
        buf[5] = *(u8 *)((u8 *)arg + 5);
        buf[6] = *(u8 *)((u8 *)arg + 6);
        buf[7] = *(u8 *)((u8 *)arg + 7);
        *(u32 *)(buf + 8) = *(u32 *)((u8 *)arg + 8);
        *(u32 *)(buf + 12) = *(u32 *)((u8 *)arg + 12);
        *(u16 *)(buf + 16) = *(u16 *)((u8 *)arg + 16);
        memcpy(buf + 18, (u8 *)arg + 18, 32);
        memcpy(buf + 50, (u8 *)arg + 50, 4);
        *(u16 *)(buf + 54) = (u16)*(s16 *)((u8 *)arg + 54);
        *(u16 *)(buf + 56) = *(u16 *)((u8 *)arg + 56);
        *(u32 *)(buf + 60) = *(u32 *)((u8 *)arg + 60);
        *(u16 *)(buf + 64) = *(u16 *)((u8 *)arg + 64);
        *(u16 *)(buf + 66) = *(u16 *)((u8 *)arg + 66);
        *(u32 *)(buf + 68) = *(u32 *)((u8 *)arg + 68);
        *(u16 *)(buf + 72) = *(u16 *)((u8 *)arg + 72);

        *(u32 *)((u8 *)hwDev + 1412) = 0;
        memset((u8 *)hwDev + 1416, 0, 64);
        *(u32 *)((u8 *)hwDev + 1484) = 0;
        *(u16 *)((u8 *)hwDev + 1480) = 0;
        *(u16 *)((u8 *)hwDev + 1482) = 0;
        *(u32 *)((u8 *)hwDev + 1496) = 0;
        *(u32 *)((u8 *)hwDev + 1488) = *(u8 *)((u8 *)ctx + 178);
        *(u32 *)((u8 *)hwDev + 1500) = 0;
        r = sub_e510(hwDev, 0, buf);
        g_wlanScanResultPosted = 0;
        if (r != 0) {
            sub_8bd4(ctx);
            return r;
        }

        n = *(u8 *)((u8 *)arg + 2);
        cnt = sub_35e8(ctx);
        if (cnt < n + 1)
            sub_3644(ctx);
        *(u32 *)((u8 *)hwDev + 1368) = 0;

        n = *(u8 *)((u8 *)arg + 2);
        *(u16 *)((u8 *)hwDev + 1354) = (u16)n;
        *(u16 *)((u8 *)hwDev + 1356) = *(u16 *)((u8 *)arg + 66);
        *(u16 *)((u8 *)hwDev + 1352) = *(u16 *)((u8 *)arg + 64);
        *(u16 *)((u8 *)hwDev + 1358) = *(u8 *)((u8 *)arg + 1);
        *(u32 *)((u8 *)hwDev + 1360) = *(u32 *)((u8 *)arg + 68);
        *(u16 *)((u8 *)hwDev + 1364) = *(u16 *)((u8 *)arg + 72);
        array = sub_8b70(ctx, (SceSize)((s16)n * 4));

        if ((s16)*(s16 *)((u8 *)hwDev + 1354) > 0) {
            *(u32 *)((u8 *)hwDev + 1372) = (u32)array;
            for (i = 0; i < (s16)*(s16 *)((u8 *)hwDev + 1354); i++) {
                u8 *node = sub_0(ctx, 3);
                u8 *nodeBuf = *(u8 **)((u8 *)node + 16);
                const u8 *src = (const u8 *)arg + 74 + i * 6;
                s16 bodyLen = (s16)(*(u16 *)((u8 *)arg + 66) - 24);

                array[i] = nodeBuf;
                memcpy(nodeBuf, src, 6);
                *(u8 **)(nodeBuf + 24) = nodeBuf + 32;
                *(u32 *)(nodeBuf + 16) = 0;
                *(u32 *)(nodeBuf + 20) = 0;
                *(u16 *)(nodeBuf + 6) = (u16)bodyLen;
                *(u32 *)(nodeBuf + 8) = 0;
                memset(nodeBuf + 32, 0, ((u32)(u16)bodyLen) + 24);

                if (i == *(s16 *)((u8 *)hwDev + 1358)) {
                    u8 *ext = *(u8 **)(nodeBuf + 24);
                    memcpy(ext, (u8 *)hwDev + 1360, 4);
                    ext[4] = *(u8 *)((u8 *)hwDev + 1364);
                    ext[5] = *(u8 *)((u8 *)hwDev + 1365);
                }
            }
        }
        {
            u8 *node2 = sub_0(ctx, 3);
            *(u32 *)((u8 *)hwDev + 1376) = *(u32 *)((u8 *)node2 + 16);
        }
        sub_8bd4(ctx);
        return 0;
    }
    case 770:
        r = sub_e510(hwDev, 1, 0);
        *(u32 *)((u8 *)hwDev + 1412) = 0;
        memset((u8 *)hwDev + 1416, 0, 64);
        *(u32 *)((u8 *)hwDev + 1484) = 0;
        *(u16 *)((u8 *)hwDev + 1480) = 0;
        *(u16 *)((u8 *)hwDev + 1482) = 0;
        *(u32 *)((u8 *)hwDev + 1500) = 0;
        *(u32 *)((u8 *)hwDev + 1488) =
            *(u8 *)((u8 *)(*(void **)((u8 *)hwDev + 252)) + 178);
        *(u32 *)((u8 *)hwDev + 1496) = 0;
        g_wlanScanResultPosted = 0;
        return r;
    case 771:
        if (sceKernelPollEventFlag(*(SceUID *)(cfg + 56), 1024, 1, NULL) != 0)
            return -1;
        return sub_e510(hwDev, 2, 0);
    case 772:
        return sub_10e64(hwDev, 1, *(u32 *)arg);
    case 773:
        return sub_e510(hwDev, 3, arg);
    case 774:
        return sub_e510(hwDev, 4, arg);
    case 775:
        return sub_e510(hwDev, 5, arg);
    case 776:
        return sub_e510(hwDev, 6, arg);
    case 1027:
    case 1028:
        sub_10f54(hwDev, (cmd == 1027), (*(u32 *)arg == 1));
        return 0;
    case 1029:
    case 1030:
        sub_ecec(hwDev, (cmd == 1029), arg);
        return 0;
    case 1033:
    case 1034: {
        u32 w0 = *(u32 *)arg;
        u32 w4 = *(u32 *)((u8 *)arg + 4);
        s32 p2 = (w0 == 1) ? 1 : (w0 == 2) ? 2 : 0;
        sub_f0a0(hwDev, (cmd == 1033), p2, (w4 == 1));
        return 0;
    }
    case 1035:
        return 0;
    case 1036: {
        u8 m[32];
        s32 p = (*(u8 *)arg != 1) ? 3 : 1;
        memcpy(m, (u8 *)arg + 1, 16);
        memcpy(m + 16, (u8 *)arg + 25, 8);
        memcpy(m + 24, (u8 *)arg + 17, 8);
        sub_11064(hwDev, p, m);
        return 0;
    }
    /*
     * Command 1037 reuses the command-1036 staging buffer on the stack
     * without refilling it (the firmware clear-key variant ignores the key
     * payload), so the buffer is passed deliberately uninitialized, as in
     * the retail module.
     */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
    case 1037: {
        u8 m[32];
        u8 v = *(u8 *)arg;
        s32 p = (v == 1) ? 0 : (v == 2) ? 2 : 1;
        sub_11064(hwDev, p, m);
        return 0;
    }
#pragma GCC diagnostic pop
    case 1038: {
        u8 m[32];
        u8 v = *(u8 *)arg;
        s32 p = (v == 2) ? 3 : (v == 1) ? 1 : (v == 0) ? 5 : (v == 3) ? 7 : 5;
        memcpy(m, (u8 *)arg + 1, 16);
        memcpy(m + 16, (u8 *)arg + 25, 8);
        memcpy(m + 24, (u8 *)arg + 17, 8);
        sub_111f4(hwDev, p, m);
        return 0;
    }
    /* Command 1039 reuses the command-1038 staging buffer uninitialized, as
     * in the retail module (see command 1037). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
    case 1039: {
        u8 m[32];
        u8 v = *(u8 *)arg;
        s32 p = (v == 2) ? 2 : (v == 1) ? 0 : (v == 0) ? 4 : (v == 3) ? 6 : 4;
        sub_111f4(hwDev, p, m);
        return 0;
    }
#pragma GCC diagnostic pop
    case 1281:
        return 1;
    case 1283:
        sub_109ec(hwDev);
        return 0;
    case 1537: {
        u8 m[29];
        memcpy(m, arg, 29);
        sub_1139c(hwDev, 1, m);
        return 0;
    }
    case 1538: {
        u16 m[3];
        m[0] = *(u16 *)arg;
        m[1] = *(u16 *)((u8 *)arg + 2);
        m[2] = *(u16 *)((u8 *)arg + 4);
        sub_114d8(hwDev, 1, (const u8 *)m);
        return 0;
    }
    case 1539:
        sub_1160c(hwDev, 1, *(u32 *)arg);
        return 0;
    case 1540:
        sub_11720(hwDev, 1, *(u32 *)arg);
        return 0;
    case 1541:
        sub_11830(hwDev, 1, *(u32 *)arg);
        return 0;
    default:
        return 0;
    }

errmap:
    return (r >= 0) ? r : -2000;
}
/*
 * Worker command dispatch / mailbox-pump (retail 0x16df4). Pumps the device
 * mailbox for up to a timeout budget (g_gpChipTimeoutUs, plus a per-channel
 * term for a scan command cmd==2), receiving in <=1 s slices. Each received
 * message is dispatched by its type word (msg+8): a matching command (or a 514
 * message when the command is 8/0xB, retagged) goes to sub_171d0; an
 * 0x80000001 marker and a zero remaining budget fall through to the post
 * handler sub_170ec; types 2/257/258 free their payload buffers and the pump
 * continues. Each pass frees the message packet. Returns the dispatch result.
 */
static s32 sub_16df4(void *hwDev, s32 cmd, void *arg)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    s32 result = 0;
    s32 flag8 = (cmd == 8 || cmd == 0xB);

    for (;;) {
        void *freebuf = NULL;
        u32 budget = g_gpChipTimeoutUs;
        s32 again = 0;

        if (cmd == 2) {
            u32 bits = *(u32 *)((u8 *)arg + 0x30);
            s32 n = 0;
            s32 i;

            for (i = 0; i < 14; i++) {
                if ((bits & (1u << i)) != 0)
                    n++;
            }
            budget += (u32)(n * (*(s32 *)((u8 *)arg + 0x2C)
                                 + *(s32 *)((u8 *)arg + 0x34)
                                 + *(s32 *)((u8 *)arg + 0x38)) * 1000);
        }

        for (;;) {
            s32 chunk;
            s32 remaining;
            void *msg;
            s32 mtype;

            if (budget == 0)
                goto dispatch;

            chunk = (budget <= 1000000u) ? (s32)budget : 1000000;
            budget -= (u32)chunk;
            remaining = chunk;
            sceKernelReceiveMbx(*(SceUID *)((u8 *)hwDev + 0xF8), &msg,
                                (SceUInt *)&remaining);
            if (remaining == 0) {
                if ((*(u32 *)ctx & 0x3000) != 0)
                    goto dispatch;
                continue;
            }
            if (budget + (u32)remaining == 0)
                goto dispatch;

            freebuf = msg;
            mtype = *(s32 *)((u8 *)msg + 8);
            if (cmd == mtype) {
                result = sub_171d0(hwDev, msg, arg);
                break;
            }
            if (flag8 && mtype == 514) {
                *(s32 *)((u8 *)msg + 8) = cmd;
                result = sub_171d0(hwDev, msg, arg);
                break;
            }
            if ((u32)mtype == 0x80000001)
                goto dispatch;
            if (mtype == 2 && *(void **)((u8 *)msg + 0x14) != NULL)
                wlanFreeBuffer(ctx, *(void **)((u8 *)msg + 0x14));
            if (mtype == 257 || mtype == 258)
                wlanFreeBuffer(ctx, *(void **)((u8 *)msg + 0x18));
            again = 1;
            break;
        }

        goto free_chk;
    dispatch:
        result = sub_170ec(hwDev, cmd, arg);
    free_chk:
        if (freebuf != NULL)
            wlanFreeBuffer(ctx, freebuf);
        if (!again)
            return result;
    }
}
/*
 * 0xe510: build a chip command packet and hand it to the transmit helper.
 * chip = *(hwDev+0xB8); the command buffer is *(chip+0x40) and the packet
 * body starts at buf+4. A 16-bit sequence number (g_wlanTxSeqNo) is stamped
 * into the header; the body layout is selected by cmd (0..6). Command 0 is a
 * full association/connect request serialized field-by-field from payload;
 * 1..6 are short control commands. The finished body is padded to a multiple
 * of four, byte-swapped (sub_b398) and transmitted (sub_f228). Returns the
 * per-command status (0, 1 for cmd 2, or -1 for an out-of-range command).
 * Called from sub_171d0 case 769.
 */
__attribute__((noipa)) static s32 sub_e510(void *hwDev, s32 cmd, const u8 *payload)
{
    void *chip = *(void **)((u8 *)hwDev + 0xB8);
    u8 *buf = *(u8 **)((u8 *)chip + 0x40);
    u8 *b = buf + 4;
    const u8 *p = payload;
    s32 ret = 0;
    s32 len = 0;
    u32 seq;
    u32 plen;

    memset(b, 0, 100);
    b[0] = 42;
    b[1] = 0;

    seq = g_wlanTxSeqNo;
    if ((seq & 0xffff) == 0xffff) {
        g_wlanTxSeqNo = 0;
        seq = 0;
    } else {
        g_wlanTxSeqNo = (u16)(seq + 1);
    }
    b[5] = (u8)((seq & 0xffff) >> 8);
    b[4] = (u8)seq;

    if ((u32)cmd >= 7) {
        ret = -1;
        goto send;
    }

    switch (cmd) {
    case 0: {
        u32 w;
        u16 h;

        len = 100;
        b[8] = 1; b[9] = 0; b[10] = 0; b[11] = 0;
        if (p[0] == 0)
            b[16] = 1;
        b[17] = p[1]; b[18] = p[2]; b[19] = p[3];
        b[20] = (p[4] == 0) ? 1 : 0;
        b[21] = p[5]; b[22] = p[6]; b[23] = p[7];
        w = *(const u32 *)(p + 8);
        b[24] = (u8)w; b[25] = (u8)(w >> 8); b[26] = (u8)(w >> 16); b[27] = (u8)(w >> 24);
        w = *(const u32 *)(p + 12);
        b[28] = (u8)w; b[29] = (u8)(w >> 8); b[30] = (u8)(w >> 16); b[31] = (u8)(w >> 24);
        h = *(const u16 *)(p + 16);
        b[32] = (u8)h; b[33] = (u8)(h >> 8);
        __builtin_memcpy(b + 34, p + 18, 16);
        __builtin_memcpy(b + 50, p + 34, 16);
        __builtin_memcpy(b + 66, p + 50, 4);
        b[70] = p[54]; b[71] = p[55];
        if (*(const u16 *)(p + 56) == 16) {
            b[72] = 16;
            b[73] = 0;
            __builtin_memcpy(b + 74, *(const void *const *)(p + 60), 16);
        }
        b[90] = (*(const u16 *)(p + 64) != 0) ? 1 : 0;
        b[91] = 0;
        h = *(const u16 *)(p + 66);
        b[92] = (u8)h; b[93] = (u8)(h >> 8);
        __builtin_memcpy(b + 94, p + 68, 4);
        b[98] = p[72]; b[99] = p[73];
        break;
    }
    case 1:
        len = 100;
        b[8] = 0; b[9] = 0; b[10] = 0; b[11] = 0;
        break;
    case 2:
        b[8] = 4;
        len = 100;
        ret = 1;
        b[9] = 0; b[10] = 0; b[11] = 0;
        break;
    case 3:
        b[8] = 7;
        goto cmd36;
    case 4:
        b[8] = 9;
        goto cmd36;
    case 5:
        b[8] = 10;
        goto cmd36;
    case 6:
        b[8] = 11;
    cmd36:
        len = 100;
        b[16] = 1;
        b[9] = 0; b[10] = 0; b[11] = 0;
        b[17] = 0;
        b[18] = p[0];
        b[19] = p[1];
        break;
    }

send:
    b[2] = (u8)len;
    b[3] = (u8)((len & 0xffff) >> 8);
    plen = (u32)len + ((0u - ((u32)len & 3)) & 3);
    sub_b398(b, (s32)plen);
    sub_f228(hwDev, b, (s32)plen);
    return ret;
}

/*
 * 0x15c14: force the current chip operation to completion and wake its waiter.
 *
 * The per-chip state lives at *(hwDev+0xB8). If the "done" latch (+0x74) is
 * already set this is a no-op. Otherwise it clears the pending bit (0x200) of
 * the request event flag (+0x38), marks the slot busy (+0x30 = 1) with a
 * sentinel result (+0x6c = -1), and -- as long as the operation is still
 * within its timeout window (now - g_wlanChipOpStart is below
 * *(hwDev+0x564) * 1000 microseconds) -- polls the completion event flag
 * (+0x34) for bit 0x400. If the chip has not signalled completion yet it
 * kicks a control command (sub_e510 cmd 2) to prod it. Either way it finally
 * raises the completion bit 0x400 on the request flag (+0x38) and sets the
 * done latch (+0x74). Called from the reset/reinit path (0x168ec).
 */
void wlanForceOpComplete(void *hwDev)
{
    void *dev = *(void **)((u8 *)hwDev + 0xB8);

    if (*(u32 *)((u8 *)dev + 0x74) != 0)
        return;

    sceKernelClearEventFlag(*(SceUID *)((u8 *)dev + 0x38), ~0x200u);
    *(u32 *)((u8 *)dev + 0x30) = 1;
    *(s32 *)((u8 *)dev + 0x6c) = -1;

    if (sceKernelGetSystemTimeLow() - g_wlanChipOpStart
            < *(u32 *)((u8 *)hwDev + 0x564) * 1000) {
        if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x34), 0x400, 1, NULL) != 0)
            sub_e510(hwDev, 2, 0);
    }

    sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x400);
    *(u32 *)((u8 *)dev + 0x74) = 1;
}

/*
 * 0x16288: upload the Wi-Fi firmware image to the chip and wait for it to boot.
 *
 * Runs under the command-buffer semaphore (*(buf), buf = *(dev+0x40),
 * dev = *(hwDev+0xB8)). Verifies the chip-ID register 0x22 reads 0x24 and that
 * the ready byte *(hwDev+0x5ed) has come up (polled up to 50 times, 100 ms
 * apart). The image is two blocks: A at g_wlanFwBlockA/..Len, B at
 * g_wlanFwBlockB/..Len. If board-config byte *(hwDev+8) bit 0x20 is set the
 * GPIO rail is powered up first.
 *
 * Block A is pushed in <=1536-byte chunks via a pool bounce buffer
 * (ctx = *(hwDev+0xFC)): copy, byte-swap (sub_b398), hand to the chip
 * (sub_f228), free, wait 20 ms. Then the chip is put in mode 1, register 0x44
 * cleared, a 10 ms command issued (sub_138c0), a 16-byte command written
 * (wlanHwCmdWrite 0x100), registers 0x54/0x56 primed and the chip put in mode
 * 3. Register 0x4C is polled (up to 10000 times, 20 ms apart) for a non-zero
 * chunk size and block B uploaded likewise, handshaking on event-flag bit 4
 * (*(dev+0x34)) and registers 0x54/0x56 between chunks and taking each chunk
 * size from register 0x4C. Finally register 0x4A is polled (up to 256 times,
 * 20 ms apart) for the boot signature 0x46554755 ("FUGU").
 *
 * Returns 0 on success, -1 on failure. NOTE: the register-0x22 mismatch and
 * the ready-byte timeout return -1 WITHOUT releasing the semaphore, matching
 * retail.
 */
__attribute__((noipa)) static s32 sub_16288(void *hwDev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    void *buf = *(void **)((u8 *)dev + 0x40);
    s32 err = 0;
    s32 ret;
    s32 offset;
    s32 retry;
    s32 pollN;
    s32 hs;
    s32 chunk = 1536;
    const u8 *srcA;
    s32 lenA;
    const u8 *srcB;
    s32 lenB;
    void *bb;
    u16 reg4C;
    u8 r22;
    u16 statusWord;
    u32 cmdbuf[4];
    u8 cfg;
    u8 cfg54;
    u32 sig;
    u32 evOut;
    u32 evTimeout;

    sceKernelWaitSema(*(SceUID *)buf, 1, NULL);

    wlanHwRegRead(hwDev, 0x22, &r22);
    if (r22 != 0x24) {
        ret = -1;
        goto out;
    }

    retry = 0;
    if (*(u8 *)((u8 *)hwDev + 0x5ed) == 0) {
        do {
            sceKernelDelayThread(100000);
            retry++;
        } while (*(u8 *)((u8 *)hwDev + 0x5ed) == 0 && retry < 50);
    }
    if (retry == 50) {
        ret = -1;
        goto out;
    }

    srcA = g_wlanFwBlockA;
    lenA = g_wlanFwBlockALen;
    srcB = g_wlanFwBlockB;
    lenB = g_wlanFwBlockBLen;

    if (*(u32 *)((u8 *)hwDev + 8) & 0x20)
        wlanGpioPowerUp(hwDev);

    if (srcA == NULL) {
        pollN = 10000;
        goto poll_4c;
    }
    if (lenA <= 0)
        goto config;

    offset = 0;
    do {
        s32 rem = lenA - offset;

        if (rem < chunk)
            chunk = rem;
        bb = wlanAllocateBuf(ctx, chunk);
        *(void **)((u8 *)dev + 0x7C) = bb;
        memcpy(bb, srcA + offset, chunk);
        sub_b398(bb, chunk);
        offset += chunk;
        if (sub_f228(hwDev, bb, chunk) != 0)
            goto err_free;
        wlanFreeBuffer(ctx, bb);
        *(void **)((u8 *)dev + 0x7C) = NULL;
        sceKernelDelayThread(20000);
    } while (offset < lenA);

    if (err < 0)
        goto unlock;

config:
    statusWord = 0;
    cmdbuf[0] = cmdbuf[1] = cmdbuf[2] = cmdbuf[3] = 0;
    sub_8f80(hwDev, 1);
    wlanHwReg16Write(hwDev, 0x44, &statusWord);
    if (sub_138c0(hwDev, 10) < 0)
        goto config_done;
    if (wlanHwCmdWrite(hwDev, 0x100, 16, cmdbuf) < 0)
        goto config_done;
    cfg = 0xfb;
    wlanHwRegWrite(hwDev, 0x54, &cfg);
    cfg = 8;
    wlanHwRegWrite(hwDev, 0x56, &cfg);
    sub_8f80(hwDev, 3);

config_done:
    if (err < 0)
        goto unlock;
    pollN = 10000;

poll_4c:
    for (;;) {
        if (wlanHwReg16Read(hwDev, 0x4C, &reg4C) < 0) {
            err = -1;
            goto unlock;
        }
        sceKernelDelayThread(20000);
        if (reg4C != 0)
            break;
        if (--pollN == 0) {
            err = -1;
            goto unlock;
        }
    }
    if (pollN == 0) {
        err = -1;
        goto unlock;
    }
    reg4C &= ~1u;
    if (lenB == 0)
        goto finalize;

    offset = 0;
    do {
        s32 rem = lenB - offset;
        s32 chunkB;
        s32 adv;
        u32 rr;

        chunkB = reg4C;
        if ((u32)rem < (u32)chunkB)
            chunkB = rem;
        bb = wlanAllocateBuf(ctx, chunkB);
        *(void **)((u8 *)dev + 0x7C) = bb;
        memset(bb, 0, chunkB);
        memcpy(bb, srcB + offset, chunkB);
        sub_b398(bb, chunkB);
        if (sub_f228(hwDev, bb, chunkB) != 0)
            goto err_free;
        wlanFreeBuffer(ctx, bb);
        *(void **)((u8 *)dev + 0x7C) = NULL;

        hs = 0;
        for (;;) {
            evTimeout = 1000;
            if (sceKernelWaitEventFlag(*(SceUID *)((u8 *)dev + 0x34), 4,
                                       SCE_KERNEL_EW_OR, &evOut, &evTimeout) == 0)
                break;
            wlanHwRegRead(hwDev, 0x54, &cfg54);
            if (cfg54 & 4)
                break;
            cfg54 = 4;
            wlanHwRegWrite(hwDev, 0x56, &cfg54);
            evTimeout = 1000;
            if (sceKernelWaitEventFlag(*(SceUID *)((u8 *)dev + 0x34), 4,
                                       SCE_KERNEL_EW_OR, &evOut, &evTimeout) == 0)
                break;
            if (++hs >= 50)
                break;
        }
        if (hs == 50)
            goto finalize;

        if (wlanHwReg16Read(hwDev, 0x4C, &reg4C) < 0) {
            err = -1;
            goto unlock;
        }
        rr = reg4C & 0xffff;
        if (rr == 0)
            goto finalize;
        if (rr & 1) {
            reg4C = (u16)(rr & ~1u);
            adv = 0;
        } else {
            adv = chunkB;
        }
        offset += adv;
    } while ((u32)offset < (u32)lenB);

finalize:
    if (err < 0)
        goto unlock;
    pollN = 0;
    for (;;) {
        if (wlanHwReg32Read(hwDev, 0x4A, &sig) < 0) {
            err = -1;
            goto unlock;
        }
        if (sig == 0x46554755)
            break;
        sceKernelDelayThread(20000);
        if (++pollN >= 256) {
            err = -1;
            goto unlock;
        }
    }
    err = 0;

unlock:
    sceKernelSignalSema(*(SceUID *)buf, 1);
    ret = err;

out:
    return ret;

err_free:
    err = -1;
    wlanFreeBuffer(ctx, bb);
    *(void **)((u8 *)dev + 0x7C) = NULL;
    goto unlock;
}

/*
 * 0x168ec: WLAN chip state-change handler.
 *
 * Reads the chip state register (0x4E) and derives a state code
 *   code = (u32)(raw + 0xF0000000) >> 16
 * then drives the host side of the state machine for that code: posting
 * events to the GameMode/driver context, toggling the chip event flags
 * (*(dev+0x34) / *(dev+0x38)) and, for the association states, re-running the
 * channel-quality bookkeeping over the per-channel table at *(hwDev+0x588).
 * Always returns 0.
 */
__attribute__((noipa)) static s32 sub_168ec(void *hwDev)
{
    WlanContext *ctx = *(WlanContext **)((u8 *)hwDev + 0xFC);
    void *dev = *(void **)((u8 *)hwDev + 0xB8);
    u32 raw;
    u32 code;

    wlanHwReg32Read(hwDev, 0x4E, &raw);
    code = (raw + 0xF0000000) >> 16;

    switch (code) {
    case 8:
        *(u32 *)((u8 *)hwDev + 0x5e8) = 0;
        *(u32 *)((u8 *)dev + 0x30) = 2;
        if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200,
                                   SCE_KERNEL_EW_OR, NULL) != 0)
            sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200);
        wlanPostEvent(ctx, 2);
        break;

    case 9:
        *(u32 *)((u8 *)hwDev + 0x5e8) = 0;
        *(u32 *)((u8 *)dev + 0x30) = 2;
        if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200,
                                   SCE_KERNEL_EW_OR, NULL) != 0)
            sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200);
        wlanPostEvent(ctx, 3);
        break;

    case 13:
        wlanPostEvent(ctx, 0x202);
        break;

    case 14:
        wlanPostEvent(ctx, 0x201);
        break;

    case 15:
        wlanPostEvent(ctx, 0x301);
        break;

    case 64:
    case 192:
        if (*(u32 *)dev & 4) {
            s32 t3 = 0;
            s32 count = 0;

            sceKernelClearEventFlag(*(SceUID *)((u8 *)dev + 0x38), ~0x400u);
            if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x34), 0x100,
                                       SCE_KERNEL_EW_OR, NULL) == 0) {
                sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x34), 0x400);
                sceKernelClearEventFlag(*(SceUID *)((u8 *)dev + 0x34), ~0x100u);
                *(u32 *)((u8 *)dev + 0x60) =
                    sub_13c1c(hwDev, *(s32 *)((u8 *)dev + 0x58),
                              *(void **)((u8 *)dev + 0x5c));
                sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x34), 0x200);
            }
            g_wlanChipOpStart = sceKernelGetSystemTimeLow();
            *(s32 *)((u8 *)dev + 0x74) = -1;
            *(u32 *)((u8 *)dev + 0x6c) = 0;
            *(u32 *)((u8 *)dev + 0x70) = 0;
            *(u32 *)((u8 *)dev + 0x30) = 2;
            if (*(u32 *)((u8 *)hwDev + 0x570) != 0) {
                s32 n = *(s32 *)((u8 *)hwDev + 0x584) + 1;

                *(s32 *)((u8 *)hwDev + 0x584) = n;
                if (n >= *(s32 *)((u8 *)hwDev + 0x574)) {
                    count = *(s16 *)((u8 *)hwDev + 0x54a);
                    if (count > 0) {
                        s16 skip = *(s16 *)((u8 *)hwDev + 0x54e);
                        u8 *e = (u8 *)hwDev + 0x588;
                        s32 i;

                        for (i = 0; i < count; i++, e += 4) {
                            if (i == skip)
                                continue;
                            if ((*(u16 *)((u8 *)hwDev + 0x5c8) >> i) & 1) {
                                s32 denom = *(s32 *)((u8 *)hwDev + 0x584);
                                s32 pct = (denom - *(s32 *)e) * 100 / denom;

                                if (pct < 0)
                                    pct = 0;
                                if (pct >= *(s32 *)((u8 *)hwDev + 0x578))
                                    *(u16 *)((u8 *)hwDev + 0x5ca) |= (u16)(1u << i);
                                *(s32 *)e = 0;
                                if (*(s32 *)((u8 *)hwDev + 0x57c) >= pct)
                                    t3++;
                            } else if (*(s32 *)e > 0) {
                                *(u16 *)((u8 *)hwDev + 0x5c8) |= (u16)(1u << i);
                                *(s32 *)e = 0;
                            }
                        }
                    }
                    if (t3 == count - 1) {
                        *(s32 *)((u8 *)hwDev + 0x5d8) += 1;
                        if (*(s32 *)((u8 *)hwDev + 0x5d8) >= *(s32 *)((u8 *)hwDev + 0x580)) {
                            if (*(s32 *)((u8 *)hwDev + 0x5cc) > 0)
                                *(s32 *)((u8 *)hwDev + 0x5cc) -= 1;
                            *(s32 *)((u8 *)hwDev + 0x5d8) = 0;
                        }
                    } else {
                        *(s32 *)((u8 *)hwDev + 0x5d8) = 0;
                    }
                    *(s32 *)((u8 *)hwDev + 0x584) = 0;
                }
            }
            sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200);
            if (*(s32 *)((u8 *)ctx + 0x1CC) > 0)
                sceKernelNotifyCallback(*(s32 *)((u8 *)ctx + 0x1CC), 1);
        } else {
            *(u32 *)((u8 *)hwDev + 0x5e8) = 0;
            *(u32 *)((u8 *)dev + 0x30) = 2;
            if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200,
                                       SCE_KERNEL_EW_OR, NULL) != 0) {
                wlanPostEvent(ctx, 0x102);
                sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200);
            }
        }
        break;

    case 32:
    case 160:
        if (*(u32 *)dev & 4) {
            if (*(s32 *)((u8 *)ctx + 0x1CC) > 0)
                sceKernelNotifyCallback(*(s32 *)((u8 *)ctx + 0x1CC), 3);
            wlanPostEvent(ctx, 1);
        } else {
            *(u32 *)((u8 *)hwDev + 0x5e8) = 0;
            *(u32 *)((u8 *)dev + 0x30) = 2;
            if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200,
                                       SCE_KERNEL_EW_OR, NULL) != 0)
                sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200);
            wlanPostEvent(ctx, 1);
        }
        if (code == 32)
            break;
        /* code == 160 falls through into the 128 handler */
        /* FALLTHROUGH */
    case 128:
        if (*(u32 *)dev & 4) {
            sub_156d0(hwDev);
            *(s32 *)((u8 *)dev + 0x74) = 0;
            if (*(u32 *)((u8 *)dev + 0x70) == 0) {
                u16 ver = *(u16 *)((u8 *)hwDev + 0x7c);

                if (ver == 6929 || ver == 1 || ver == 6936) {
                    if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x34), 2,
                                               SCE_KERNEL_EW_OR, NULL) == 0)
                        sub_1582c(hwDev);
                }
            }
            wlanForceOpComplete(hwDev);
        } else {
            if (*(u32 *)((u8 *)dev + 0x30) != 1)
                *(u32 *)((u8 *)dev + 0x30) = 3;
            *(u32 *)((u8 *)hwDev + 0x5e8) = 1;
            if (sceKernelPollEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x400,
                                       SCE_KERNEL_EW_OR, NULL) != 0) {
                wlanPostEvent(ctx, 0x101);
                sceKernelSetEventFlag(*(SceUID *)((u8 *)dev + 0x38), 0x200);
            }
        }
        break;

    default:
        break;
    }

    return 0;
}
/*
 * 0x171d0: worker message handler. Dispatched from sub_16df4 for each queued
 * command message; formats the per-command reply into the caller's output
 * record (arg) by message type (*(msg+8)) and returns a status word.
 */
__attribute__((noipa)) static s32 sub_171d0(void *hwDevp, void *msgp, void *argp)
{
    u8 *hwDev = (u8 *)hwDevp;
    u8 *msg = (u8 *)msgp;
    u8 *arg = (u8 *)argp;
    s32 f = *(s32 *)(msg + 0xC);

    switch (*(s32 *)(msg + 8)) {
    case 2:
        *(s32 *)(arg + 0x3C) = *(s32 *)(msg + 0x10);
        *(s32 *)(arg + 0x40) = *(s32 *)(msg + 0x14);
        return 0;
    case 3:
        switch (f) {
        case 1: return -1;
        case 2: return -2;
        case 3: return -1;
        default: return 0;
        }
    case 6:
        if (f != 0) {
            sceKernelDelayThread(500000);
            return -1;
        }
        return 0;
    case 7:
        if (f == 0) {
            *(s32 *)(arg + 0) = *(s32 *)(msg + 0x10);
            *(u16 *)(arg + 4) = *(u16 *)(msg + 0x14);
            return 0;
        }
        sceKernelDelayThread(1000000);
        return -1;
    case 8:
        sceKernelDelayThread(100000);
        return (f != 0) ? -1 : 0;
    case 4: case 9: case 11: case 12: case 14:
    case 263: case 770:
    case 1036: case 1037: case 1038: case 1039:
    case 1537: case 1538: case 1539: case 1540: case 1541:
        return (f != 0) ? -1 : 0;
    case 257: {
        WlanContext *ctx = *(WlanContext **)(hwDev + 0xFC);
        wlanFreeBuffer(ctx, *(void **)(msg + 0x18));
        return (f != 0) ? -1 : 0;
    }
    case 258: {
        WlanContext *ctx = *(WlanContext **)(hwDev + 0xFC);
        s32 r = 0;
        if (f == 0) {
            *(s32 *)(arg + 4) = *(s32 *)(msg + 0x14);
            *(s32 *)(arg + 0) = *(s32 *)(msg + 0x10);
            memcpy(*(void **)(arg + 8), *(void **)(msg + 0x18), *(u32 *)(msg + 0x14));
        } else {
            r = -1;
        }
        wlanFreeBuffer(ctx, *(void **)(msg + 0x18));
        return r;
    }
    case 260: case 266:
        if (f != 0)
            return -1;
        *(s32 *)(arg + 0) = *(s32 *)(msg + 0x10);
        return 0;
    case 261: case 262:
        *(u16 *)(arg + 2) = *(u16 *)(msg + 0x12);
        arg[0] = 8;
        arg[1] = msg[0x11];
        return 0;
    case 264:
        if (f != 0)
            return -1;
        *(s32 *)(arg + 4) = *(s32 *)(msg + 0x14);
        return 0;
    case 267: case 268:
        *(s32 *)(arg + 0) = *(s32 *)(msg + 0x10);
        return 0;
    case 518: case 519: case 520: case 521:
        *(s32 *)(arg + 0) = *(s32 *)(msg + 0x10);
        *(s32 *)(arg + 4) = *(s32 *)(msg + 0x14);
        return (f != 0) ? -1 : 0;
    case 522: case 524: case 526:
        if (f != 0)
            return -1;
        *(s32 *)(arg + 4) = *(s32 *)(msg + 0x14);
        *(u16 *)(arg + 0) = *(u16 *)(msg + 0x10);
        return 0;
    case 769: {
        s32 r1, r2;
        u8 cmdbuf[8];
        if (f != 0)
            return -1;
        if (*(u16 *)(hwDev + 0x7C) != 1)
            return 0;
        *(u16 *)cmdbuf = 44;
        *(s32 *)(cmdbuf + 4) = 56;
        r1 = wlanChipMethodD0(hwDev, 525, cmdbuf);
        if (r1 >= 0) {
            *(u16 *)cmdbuf = 45;
            *(s32 *)(cmdbuf + 4) = 4;
            r2 = wlanChipMethodD0(hwDev, 525, cmdbuf);
            if (r2 >= 0)
                return 0;
        }
        sub_e510(hwDev, 1, 0);
        return -1;
    }
    case 1283:
        if (f != 0)
            return -1;
        *(s32 *)(arg + 4) = *(s32 *)(msg + 0x14);
        *(s32 *)(arg + 0) = *(s32 *)(msg + 0x10);
        return 0;
    default:
        return 0;
    }
}
/*
 * Submit a queued transmit frame to the chip (retail 0x13770), called from the
 * GP send path. Rejects oversized frames (len > 0xFFFF) and bails when the
 * controller is busy (hwDev+8 bit 0x20), both returning 0. Otherwise it rounds
 * the length up to a multiple of four, programs it into register 66 and writes
 * the frame (wlanHwCmdWrite, cmd 258), returning that transfer's status.
 */
static s32 sub_13770(void *hwDev, void *buf, s32 len)
{
    u16 rounded16;
    u32 rounded;

    if ((u32)len > 0xFFFF)
        return 0;

    rounded = ((u32)len + 3) & ~3u;
    if ((*(u32 *)((u8 *)hwDev + 8) & 0x20) != 0)
        return 0;

    rounded16 = (u16)rounded;
    wlanHwReg16Write(hwDev, 66, &rounded16);
    return wlanHwCmdWrite(hwDev, 258, rounded16, buf);
}
/*
 * Chip worker behind sceWlanSetFirm (retail 0x1625c): latches the request's
 * four words - firmware image block A (base + length) and block B
 * (base + length) - into the firmware-descriptor globals at retail .data
 * 0x134/0x138/0x13C/0x140, which the firmware-upload path (retail 0x16288)
 * reads back, and marks the device object as configured (hwDev+0x5ED). The
 * return value is unused by callers.
 */
static s32 sub_1625c(void *hwDev, s32 a, s32 b, s32 c, s32 d)
{
    g_wlanFwBlockA = (const u8 *)a;
    g_wlanFwBlockALen = b;
    g_wlanFwBlockB = (const u8 *)c;
    g_wlanFwBlockBLen = d;
    *((u8 *)hwDev + 0x5ED) = 1;
    return 0;
}
/* netif operation handlers installed by sceWlanDevAttach at ctx+0x190..0x19C. */
/*
 * Interface "up"/link-notify operation handler (installed at ctx+0x190).
 *
 * Fetches the device context bound to the interface. When the link-busy flag
 * (flags bit 0x80) is clear, a 36-byte "link up" message (command 0x8000000a)
 * is queued to the worker mailbox; if no buffer is available the interface is
 * flagged (F94BAF52, code 0x80410d12) under interrupts-disabled instead. When
 * the busy flag is set, the interface slot is poked (F94BAF52, selector 1) and
 * the message is skipped. Either non-failure path then kicks a debug hook
 * (FD8585E1) when developer switch 20 is set.
 */
/* 0x09fc */ static void sub_9fc(void *iface)
{
    WlanContext *ctx = sceNetIfhandle_driver_D5AD6DEA(iface);

    if ((ctx->flags & 0x80) == 0) {
        u32 *msg = wlanTryAllocateBuf(ctx, 36);

        if (msg == NULL) {
            s32 intr = sceKernelCpuSuspendIntr();
            if (*(u32 *)((u8 *)ctx + 0x188) != 0)
                sceNetIfhandle_driver_F94BAF52(iface, 4, 0x80410d12);
            sceKernelCpuResumeIntr(intr);
            return;
        }

        msg[2] = 0x8000000au;
        msg[6] = 0;
        sceKernelSendMbx(ctx->mbx, msg);
    } else {
        s32 intr = sceKernelCpuSuspendIntr();
        if (*(u32 *)((u8 *)ctx + 0x188) != 0)
            sceNetIfhandle_driver_F94BAF52((u8 *)ctx + 0x188, 1, 0);
        sceKernelCpuResumeIntr(intr);
    }

    if (sceKernelDipsw(20) != 0)
        sceNetIfhandle_driver_FD8585E1(10, 5);
}

/*
 * Interface "down"/link-lost operation handler (installed at ctx+0x194).
 *
 * Mirror of sub_9fc: when the link-busy flag (flags bit 0x80) is set a 36-byte
 * "link down" message (command 0x8000000b) is queued to the worker mailbox, or
 * the interface is flagged (F94BAF52, code 0x80410d12) on allocation failure.
 * When the busy flag is clear the interface slot is poked (F94BAF52,
 * selector 2). No debug hook is invoked.
 */
/* 0x0b08 */ static void sub_b08(void *iface)
{
    WlanContext *ctx = sceNetIfhandle_driver_D5AD6DEA(iface);

    if ((ctx->flags & 0x80) != 0) {
        u32 *msg = wlanTryAllocateBuf(ctx, 36);

        if (msg != NULL) {
            msg[2] = 0x8000000bu;
            msg[6] = 0;
            sceKernelSendMbx(ctx->mbx, msg);
        } else {
            s32 intr = sceKernelCpuSuspendIntr();
            if (*(u32 *)((u8 *)ctx + 0x188) != 0)
                sceNetIfhandle_driver_F94BAF52(iface, 4, 0x80410d12);
            sceKernelCpuResumeIntr(intr);
        }
    } else {
        s32 intr = sceKernelCpuSuspendIntr();
        if (*(u32 *)((u8 *)ctx + 0x188) != 0)
            sceNetIfhandle_driver_F94BAF52((u8 *)ctx + 0x188, 2, 0);
        sceKernelCpuResumeIntr(intr);
    }
}
/*
 * Interface poll/keep-alive operation handler (installed at ctx+0x198).
 *
 * Under interrupts-disabled, stamps the shared fault/reset mailbox message
 * (g_wlanFaultMsg) with command 0x8000000d and, the first time (state word
 * bit0 clear), marks it posted and queues it to the worker mailbox. Mirrors
 * the chip-fault reset path in wlanHwDispatch's -5 case.
 */
/* 0x3fb4 */ static void sub_3fb4(void *iface)
{
    WlanContext *ctx = sceNetIfhandle_driver_D5AD6DEA(iface);
    s32 intr = sceKernelCpuSuspendIntr();
    u32 state = g_wlanFaultMsg[6];

    g_wlanFaultMsg[2] = 0x8000000du;
    if ((state & 1) == 0) {
        g_wlanFaultMsg[6] = 3;
        sceKernelSendMbx(ctx->mbx, g_wlanFaultMsg);
    }
    sceKernelCpuResumeIntr(intr);
}
/*
 * SEG1 (.data/.bss) module flag at segment-relative offset 0xB0.  The 6.60
 * image references this global from exactly one instruction - the read below
 * in sub_be4 - and never writes it or takes its address anywhere in wlan.prx,
 * so it is cleared by the loader (.bss) and only ever set from outside this
 * module.  When set, it arms the "activity overrun" error path of the ioctl
 * dispatcher.
 */
u32 g_wlanIoctlErrorArm;

/* Signal-quality lookup copied to the stack by the RSSI ioctl (cmd 57). */
static const u8 g_wlanSignalTbl[5] = { 5, 0, 8, 0, 0xC0 };

/* 0x8bd4: release the worker waiting on the context's packet-pool VPL. */
/* 0x8bd4 */ __attribute__((noipa)) static s32 sub_8bd4(void *ctx)
{
    return ThreadManForKernel_B736E9FF(*(SceUID *)((u8 *)ctx + 0x17C));
}

/*
 * 0x0be4: ioctl dispatcher installed as the interface's control handler
 * (ctx+0x19C).  Maps an ioctl command - together with the status bits cached
 * in the device-context flag word - into a worker-mailbox message, or reports
 * the failure through the interface error callback.  Several commands decode a
 * status value back into the caller's argument block before replying, and the
 * RSSI command (57) averages the per-station signal list in place.
 */
/* 0x0be4 */ static s32 sub_be4(void *iface, s32 cmd, void *arg, void *arg4)
{
    WlanContext *ctx = (WlanContext *)sceNetIfhandle_driver_D5AD6DEA(iface);
    s32 *msg;
    u32 stat;
    s32 type = cmd;
    s32 err = 0;
    s32 saved;
    s32 cbMode;
    u32 cbArg;
    void *msgArg = arg;

    if (*(u32 *)((u8 *)ctx + 0x1D4) > 0x1FFFF && (g_wlanIoctlErrorArm & 1))
        goto err_suspend;

    msg = (s32 *)wlanAllocateBuf(ctx, 36);
    stat = *(u32 *)ctx;
    if ((stat & 0x200) == 0) {
        err = 0x80410D0E;
        goto err_check;
    }

    switch (cmd) {
    case 2:  type = 7;    goto build;
    case 3:  type = 8;    goto build;
    case 6:  type = 11;   goto build;
    case 7:  type = 12;   goto build;
    case 51: type = 259;  goto build;
    case 66: type = 269;  goto build;
    case 67: type = 270;  goto build;
    case 69: type = 1280; goto build;
    case 70: type = 1281; goto build;

    case 50:
        err = 0x80410D02;
        if (stat & 4) goto err_report;
        err = 0x80410D01;
        if (stat & 1) goto err_report;
        err = 0x80410D01;
        type = 258;
        if ((stat & 8) == 0) { *(s32 *)((u8 *)msg + 8) = type; goto build_notype; }
        goto err_report;

    case 52:
        type = 2;
        if ((stat & 2) == 0) goto build;
        *(s32 *)((u8 *)arg + 28) = -2;
        err = 0x80410D03;
        goto err_report;

    case 54:
        type = 3;
        goto c53;
    case 53:
        type = 5;
    c53:
        {
            s32 *sub;
            s32 v;

            if (stat & 2) { err = 0x80410D03; v = -2; goto c53_store; }
            err = 0x80410D02;
            if (stat & 4) { v = -3; goto c53_store; }
            err = 0x80410D01;
            if (stat & 1) { v = -4; goto c53_store; }
            err = 0x80410D01;
            if (stat & 8) { v = -5; goto c53_store; }
            sub = *(s32 **)((u8 *)arg + 16);
            if (*(s32 *)((u8 *)sub + 40) == 1) {
                err = 0x80410D04;
                v = -101;
                if ((*(u16 *)((u8 *)sub + 62) & 3) != (u32)*(s32 *)((u8 *)sub + 40))
                    goto c53_store;
                *(s32 *)((u8 *)msg + 8) = type;
                goto build_notype;
            }
            v = -201;
            err = 0x80410D04;
            if ((*(u16 *)((u8 *)sub + 62) & 3) == 2) goto build;
        c53_store:
            *(s32 *)((u8 *)arg + 20) = v;
            goto err_report;
        }

    case 55:
        type = 268;
        err = ((*(u32 *)ctx & 9) == 0) ? 0x80410D06 : 0;
        goto err_check;

    case 56:
        {
            u32 cs = *(u32 *)ctx;

            type = (stat & 0x800) ? 769 : 4;
            err = 0x80410D06;
            if ((cs & 9) == 0) goto err_report;
            if (cs & 2) {
                err = 0x80410D03;
                *(s32 *)((u8 *)arg + 16) = -2;
                goto err_report;
            }
            if ((cs & 4) == 0) { *(s32 *)((u8 *)msg + 8) = type; goto build_notype; }
            err = 0x80410D02;
            *(s32 *)((u8 *)arg + 16) = -3;
            goto err_report;
        }

    case 57:
        {
            u8 tbl[5];
            s32 count, sum, avg;
            void *head, *node;

            __builtin_memcpy(tbl, g_wlanSignalTbl, sizeof(tbl));
            *(u8 *)((u8 *)arg + 16) = *(u8 *)((u8 *)ctx + 179);
            *(u8 *)((u8 *)arg + 17) = tbl[*(u32 *)((u8 *)ctx + 172)];

            head = *(void **)((u8 *)ctx + 344);
            count = 0;
            sum = 0;
            for (node = *(void **)((u8 *)head + 4); node != head;
                 node = *(void **)((u8 *)node + 4)) {
                if (*(u16 *)((u8 *)node + 0) & 1) {
                    count = (s16)(count + 1);
                    sum = (s16)(sum + *(u16 *)((u8 *)node + 2));
                }
            }
            avg = (count > 0) ? (s16)(sum / count) : 0;
            *(u16 *)((u8 *)arg + 18) = (u16)avg;
            *(u16 *)((u8 *)arg + 20) = *(u16 *)((u8 *)ctx + 350);
            if (avg > 0 && avg < 40)
                *(u8 *)((u8 *)arg + 22) = (u8)(avg * 100 / 40);
            goto report3;
        }

    case 58:
        {
            s32 v;

            if (stat & 2) v = 2;
            else if (stat & 4) v = 3;
            else if (stat & 9) v = 5;
            else if (stat & 0x400) v = 4;
            else v = 1;
            *(s32 *)((u8 *)arg + 16) = v;
            goto report3;
        }

    case 62:
        {
            u32 sub = *(u32 *)((u8 *)arg + 16);

            if (sub >= 13) goto inval;
            msgArg = *(void **)arg4;
            switch (sub) {
            case 1:  type = 257;  break;
            case 2:  type = 272;  break;
            case 3:  type = 514;  break;
            case 5:  type = 533;  break;
            case 6:  type = 531;  break;
            case 7:  type = 529;  break;
            case 8:  type = 516;  break;
            case 10: type = 1024; break;
            case 11: type = 561;  break;
            case 12: type = 563;  break;
            default: goto inval;
            }
            goto build;
        }

    case 63:
        {
            u32 sub = *(u32 *)((u8 *)arg + 16);

            if (sub >= 13) goto inval;
            msgArg = *(void **)arg4;
            switch (sub) {
            case 2:  type = 273; break;
            case 3:  type = 513; break;
            case 5:  type = 532; break;
            case 6:  type = 530; break;
            case 7:  type = 528; break;
            case 8:  type = 515; break;
            case 9:  type = 544; break;
            case 11: type = 560; break;
            case 12: type = 562; break;
            default: goto inval;
            }
            goto build;
        }

    case 64:
        err = 0x80410D01;
        if (stat & 1) goto err_report;
        err = 0x80410D01;
        type = 266;
        if ((stat & 8) == 0) { *(s32 *)((u8 *)msg + 8) = type; goto build_notype; }
        goto err_report;

    case 68:
        err = 0x80410D01;
        if (stat & 1) goto err_report;
        if (stat & 8) { type = 768; goto build; }
        *(s32 *)((u8 *)msg + 8) = type;
        goto build_notype;

    case 71:
        err = 0x80410D01;
        if (stat & 1) goto err_report;
        err = 0x80410D01;
        type = 271;
        if ((stat & 8) == 0) goto build;
        goto err_report;

    case 0:
    case 1:
    default:
    inval:
        err = 0x80410D05;
        goto err_report;
    }

build:
    *(s32 *)((u8 *)msg + 8) = type;
build_notype:
    *(void **)((u8 *)msg + 16) = msgArg;
    *(s32 *)((u8 *)msg + 24) = 0;
    *(s32 *)((u8 *)msg + 28) = ((s32 *)arg4)[0];
    *(s32 *)((u8 *)msg + 32) = ((s32 *)arg4)[1];
    return sceKernelSendMbx(ctx->mbx, msg);

err_check:
    if (err == 0) {
        *(s32 *)((u8 *)msg + 8) = type;
        goto build_notype;
    }
err_report:
    sub_8bd4(ctx);
    saved = sceKernelCpuSuspendIntr();
    cbMode = 4;
    cbArg = (u32)err;
    goto do_resume;

report3:
    sub_8bd4(ctx);
    saved = sceKernelCpuSuspendIntr();
    cbMode = 3;
    cbArg = 0;
    goto do_resume;

err_suspend:
    saved = sceKernelCpuSuspendIntr();
    cbMode = 4;
    cbArg = 0x80410D0C;

do_resume:
    if (*(u32 *)((u8 *)ctx + 392) != 0)
        sceNetIfhandle_driver_F94BAF52(iface, cbMode, cbArg);
    sceKernelCpuResumeIntr(saved);
    return err;
}

/*
 * Low-level WLAN HAL device-object constructor (retail 0x8bf0). Allocates and
 * zeroes a 1520-byte device object, fills in its table of hardware MMIO
 * register addresses (0xBD3000xx), creates the HAL event flag, the MS host
 * lock semaphore and event flag, the command mailbox and a DMA operation, and
 * records the owning context plus the 512-byte aligned scratch region. Returns
 * the object, or NULL when the allocation fails. Result is stored at ctx->hwDev.
 */
static void *sub_8bf0(WlanContext *ctx)
{
    u8 *dev = (u8 *)wlanAllocateBuf(ctx, 1520);

    if (dev != NULL) {
        u8 *aligned;

        memset(dev, 0, 1520);

        /* Hardware register-address map (WLAN HAL MMIO at 0xBD300000). */
        *(u32 *)(dev + 0x14) = 0xBD300000;
        *(u32 *)(dev + 0x18) = 0xBD300030;
        *(u32 *)(dev + 0x1C) = 0xBD300034;
        *(u32 *)(dev + 0x20) = 0xBD300038;
        *(u32 *)(dev + 0x24) = 0xBD30003C;
        *(u32 *)(dev + 0x28) = 0xBD300040;
        *(u32 *)(dev + 0x2C) = 0xBD300002;
        *(u32 *)(dev + 0x30) = 0xBD300000;
        *(u32 *)(dev + 0x34) = 0xBD300004;
        *(u32 *)(dev + 0x38) = 0xBD300008;
        *(u32 *)(dev + 0x3C) = 0xBD30000C;
        *(u32 *)(dev + 0x40) = 0xBD300010;
        *(u32 *)(dev + 0x44) = 0xBD300012;
        *(u32 *)(dev + 0x48) = 0xBD300014;
        *(u32 *)(dev + 0x4C) = 0xBD300016;
        *(u32 *)(dev + 0x50) = 0xBD300018;
        *(u32 *)(dev + 0x54) = 0xBD30001A;
        *(u32 *)(dev + 0x58) = 0xBD30001C;
        *(u32 *)(dev + 0x5C) = 0xBD300020;
        *(u32 *)(dev + 0x60) = 0xBD300024;
        *(u32 *)(dev + 0x64) = 0xBD300028;

        *(SceUID *)(dev + 0x10)  = sceKernelCreateEventFlag("SceWlanHal", 0x201, 0, NULL);
        *(SceUID *)(dev + 0x0C)  = sceKernelCreateSema("SceWlanHalMsHostLock", 1, 1, 1, NULL);
        *(void **)(dev + 0xE8)   = sceKernelDmaOpAlloc();
        *(SceUID *)(dev + 0xF4)  = sceKernelCreateEventFlag("SceWlanHalMsHostLock", 1, 0, NULL);
        *(SceUID *)(dev + 0xF8)  = sceKernelCreateMbx("SceWlanHal", 1, NULL);
        *(WlanContext **)(dev + 0xFC) = ctx;

        aligned = (u8 *)(((uintptr_t)(dev + 0x13F)) & ~0x3Fu);
        *(void **)(dev + 0x540) = aligned;
        *(void **)(dev + 0x544) = aligned + 0x200;
        *(s32 *)(dev + 0x5E8)   = 0;
    }
    return dev;
}
/* ------------------------------------------------------------------------- */
/* "SceWlanMac" worker-thread (sub_157c) subtree, reversed bottom-up.         */
/* ------------------------------------------------------------------------- */

/* 0x33dc: notify the context's secondary event callback (ctx+0x1F4) with the
 * caller-supplied argument, if one is registered (UID > 0). */
static __attribute__((noipa)) void sub_33dc(WlanContext *ctx, s32 arg)
{
    SceUID cb = *(SceUID *)((u8 *)ctx + 0x1F4);

    if (cb > 0)
        sceKernelNotifyCallback(cb, arg);
}

/* 0x3514: scale a 0..40 signal metric to a 0..100 percentage. Values <=0 clamp
 * to 1, values >=40 clamp to 100, otherwise (x*100)/40 truncated to a byte. */
static __attribute__((noipa)) s32 sub_3514(s16 x)
{
    if (x <= 0)
        return 1;
    if (x >= 40)
        return 100;
    return (u8)((s32)x * 100 / 40);
}

/*
 * 0x45c0: re-apply the retained GameMode host network after the WLAN hardware
 * switch is toggled. When the switch reads off (syscon), the adapter holds no
 * cached MAC (flags bit 0x200 clear), or this is a plain client / an explicit
 * teardown (arg != 0), it powers the interface back down (wlanHwPowerDown + sub_3e8).
 * Otherwise it rebuilds the 328-byte host descriptor from the saved entry
 * (g_wakeUpParams @ 0x192a8, populated by sceWlanSetWakeUp), tears down any
 * active state (command 8), re-hosts the
 * BSS (command 7) and reports the new status (command 516), driving the
 * GPIO / power / LED lines across the transition. Always returns 0.
 */
static __attribute__((noipa)) s32 sub_45c0(void *ctxp, s32 arg)
{
    u8 *ctx = (u8 *)ctxp;
    void *dev = *(void **)(ctx + 0x184);
    u32 flags;

    if (*(s32 *)(ctx + 0x1D0) != 1)
        goto down;
    if (sceSysconGetWlanSwitch() == 0)
        goto down;
    flags = *(u32 *)ctx;
    if ((flags & 0x200) == 0)
        goto down;
    if ((flags & 0x80) == 0)
        wlanGpioPowerUp(dev);
    if ((flags & 0x4000) == 0 || arg != 0) {
        if (arg == 0 && (flags & 0x80))
            wlanGpioPowerDown(dev, 0);
        goto reset;
    }

    {
        u8 local[68];
        u8 *buf;
        s32 i, match42, ret;
        const u8 *saved = (const u8 *)g_wakeUpParams;

        *(s32 *)(local + 0)  = *(s32 *)(ctx + 0x1D0);
        *(s32 *)(local + 4)  = (saved[4] != 0);
        *(s32 *)(local + 48) = 110;
        *(s32 *)(local + 52) = 120;
        *(s32 *)(local + 56) = 3000;
        *(s32 *)(local + 60) = 10;
        *(s32 *)(local + 8)  = saved[5];
        __builtin_memcpy(local + 16, saved + 6, 32);
        match42 = 0;
        for (i = 0; i < 32; i++)
            if (saved[6 + i] == 42)
                match42 = 1;
        *(s32 *)(local + 12) = match42;
        *(s32 *)(local + 64) = 0;

        if ((flags & 1) == 0) {
            *(u32 *)ctx &= ~1u;
            sub_33dc((WlanContext *)ctx, 0);
            flags = *(u32 *)ctx;
        }
        if (flags & 0x20000) {
            if (flags & 0x80) {
                scePower_driver_8C6BEFD9();
                *(u32 *)ctx &= ~0x80u;
            }
            sceLed_driver_EA24BE03(1, 0, 0);
            sub_40b0(ctx);
            *(u32 *)ctx &= ~0x20000u;
        }
        if (flags & 8) {
            wlanHwDispatch(dev, 8, 0);
            *(u32 *)ctx &= ~8u;
        }

        buf = (u8 *)sub_8b70(ctx, 328);
        memset(buf, 0, 328);
        __builtin_memcpy(buf + 6, saved + 6, 32);
        *(s32 *)(buf + 44) = 100;
        *(s32 *)(buf + 48) = 0;
        *(u32 *)(buf + 80) = 2;
        buf[64] = *(u8 *)(local + 8);
        *(s32 *)(buf + 76) = 0;
        *(s32 *)(buf + 60) = 1;
        *(u32 *)ctx |= 4;
        *(s32 *)(buf + 40) = 0;
        *(u16 *)(buf + 72) = 0;

        ret = wlanHwDispatch(dev, 7, buf);
        if (ret != 0)
            goto cleanup;
        *(u32 *)ctx |= 8;
        sub_33dc((WlanContext *)ctx, *(s32 *)(local + 8));
cleanup:
        sub_8bd4(ctx);
        *(u32 *)ctx &= ~4u;
        if (ret == 0)
            wlanHwDispatch(dev, 516, local);
        return 0;
    }

down:
    if (sceSysconGetWlanSwitch() == 0)
        goto do_3e8;
reset:
    wlanHwPowerDown(dev);
do_3e8:
    sub_3e8(ctx);
    return 0;
}

/*
 * 0x73a0: convert the driver's internal 152-byte connection record ("src")
 * into a compact scan-result entry ("dst"). Zeroes the entry (92 bytes when
 * "size" exceeds 0x1FFFF, otherwise 80), copies the fixed fields (BSSID word,
 * beacon interval, SSID with its length clamped to 32), maps the BSS type
 * (dst+40 = src+92 ? 1 : 2), re-packs the eight supported-rate pairs back into
 * single bytes (bit7 = rate-not-basic), copies the capability/ERP bytes, and
 * converts the raw RSSI (src+44) to a signal level via sub_3514. When "size"
 * exceeds 0x1FFFF the WPA (src+136) and RSN (src+142) cipher/AKM flag bytes are
 * expanded bit by bit into dst+80.. and dst+86... Inverse of the builder
 * sub_77b8; returns the signal level. */
/* 0x73a0 */ static __attribute__((noipa)) s32 sub_73a0(void *dstp, const void *srcp,
                                                 u32 size)
{
    u8 *dst = (u8 *)dstp;
    const u8 *src = (const u8 *)srcp;
    u32 len;
    s32 sig;
    s32 k;

    memset(dst, 0, (size > 0x1FFFF) ? 92 : 80);

    *(u32 *)(dst + 0) = *(const u32 *)(src + 4);
    *(u16 *)(dst + 4) = *(const u16 *)(src + 8);

    len = src[10];
    dst[7] = (u8)len;
    if (len != 0) {
        if (len >= 33)
            len = 32;
        dst[7] = (u8)len;
        memcpy(dst + 8, src + 12, len & 0xFF);
    }

    *(u32 *)(dst + 40) = (*(const u32 *)(src + 92) == 0) ? 2 : 1;
    *(u16 *)(dst + 62) = src[48];
    *(u32 *)(dst + 44) = *(const u32 *)(src + 60);
    *(u32 *)(dst + 48) = src[50];

    dst[6] = (u8)sub_3dc8(*(const u32 *)(src + 76));
    *(u16 *)(dst + 60) = *(const u16 *)(src + 64);

    for (k = 0; k < 8; k++) {
        u8 v = src[97 + 2 * k];
        dst[64 + k] = v;
        dst[64 + k] = (u8)(v | ((src[96 + 2 * k] == 0) ? 0x80 : 0));
    }

    dst[74] = src[128] & 0x7;
    dst[75] = src[129];
    dst[76] = src[130];
    dst[77] = src[131];
    dst[78] = src[132];

    *(s16 *)(dst + 72) = (s16)(s8)src[44];
    sig = sub_3514(*(s16 *)(dst + 72));
    *(s16 *)(dst + 72) = (s16)sig;

    if (size > 0x1FFFF) {
        if (src[136] != 0) {
            dst[80] = 1;
            if (src[137] & 0x1)   dst[81] |= 0x1;
            if (src[137] & 0x2)   dst[81] |= 0x2;
            if (src[137] & 0x4)   dst[81] |= 0x4;
            if (src[137] & 0x8)   dst[81] |= 0x8;
            if ((s8)src[137] < 0) dst[81] |= 0x80;
            if (src[138] & 0x4)   dst[82] |= 0x4;
            if (src[138] & 0x8)   dst[82] |= 0x8;
            if ((s8)src[138] < 0) dst[82] |= 0x80;
            if (src[139] & 0x1)   dst[83] |= 0x1;
            if (src[139] & 0x2)   dst[83] |= 0x2;
            if ((s8)src[139] < 0) dst[83] |= 0x80;
        }
        if (src[142] != 0) {
            dst[86] = 1;
            if (src[143] & 0x1)   dst[87] |= 0x1;
            if (src[143] & 0x2)   dst[87] |= 0x2;
            if (src[143] & 0x4)   dst[87] |= 0x4;
            if (src[143] & 0x8)   dst[87] |= 0x8;
            if ((s8)src[143] < 0) dst[87] |= 0x80;
            if (src[144] & 0x4)   dst[88] |= 0x4;
            if (src[144] & 0x8)   dst[88] |= 0x8;
            if ((s8)src[144] < 0) dst[88] |= 0x80;
            if (src[145] & 0x1)   dst[89] |= 0x1;
            if (src[145] & 0x2)   dst[89] |= 0x2;
            if ((s8)src[145] < 0) dst[89] |= 0x80;
        }
    }

    return sig;
}

/*
 * 0x77b8: build a public 152-byte BSS/capability descriptor ("dst") from the
 * driver's internal connection record ("src"). Copies the fixed header block,
 * clamps the channel to 32, unpacks the low eight capability bits into the
 * descriptor status word (dst+48), translates the DS channel (sub_3db0) and
 * splits the eight supported-rate bytes into a present-flag / value pair each.
 * The signal metric (dst+44) is always carried over; when "size" exceeds
 * 0x1FFFF and the WPA (src+80) / RSN (src+86) markers are set, their cipher and
 * AKM bitmaps are folded into the descriptor's security flag bytes (dst+136..
 * and dst+142..). Companion builder to the scan parser sub_12e24. */
static __attribute__((noipa)) void sub_77b8(void *dstp, const void *srcp, u32 size)
{
    u8 *dst = (u8 *)dstp;
    const u8 *src = (const u8 *)srcp;
    u32 ch;
    s32 k;

    *(u32 *)(dst + 4)  = *(const u32 *)(src + 0);
    *(u16 *)(dst + 8)  = *(const u16 *)(src + 4);
    *(u32 *)(dst + 12) = *(const u32 *)(src + 8);
    *(u32 *)(dst + 16) = *(const u32 *)(src + 12);
    *(u32 *)(dst + 20) = *(const u32 *)(src + 16);
    *(u32 *)(dst + 24) = *(const u32 *)(src + 20);
    *(u32 *)(dst + 28) = *(const u32 *)(src + 24);
    *(u32 *)(dst + 32) = *(const u32 *)(src + 28);
    *(u32 *)(dst + 36) = *(const u32 *)(src + 32);
    *(u32 *)(dst + 40) = *(const u32 *)(src + 36);

    ch = (src[7] < 33) ? src[7] : 32;
    *(u16 *)(dst + 10) = (u16)ch;
    *(u32 *)(dst + 92) = (*(const u32 *)(src + 40) == 2) ? 0 : 1;

    /* capability: low eight bits of src+62 -> low eight bits of dst+48 */
    *(u32 *)(dst + 48) = (*(u32 *)(dst + 48) & ~0xFFu)
                       | ((u32)*(const u16 *)(src + 62) & 0xFF);

    *(u32 *)(dst + 60) = *(const u32 *)(src + 44);
    dst[50] = src[48];
    *(u32 *)(dst + 76) = (u32)sub_3db0(src[6]);
    *(u32 *)(dst + 64) = *(const u16 *)(src + 60);

    for (k = 0; k < 8; k++) {
        u8 r = src[64 + k];
        dst[96 + 2 * k] = (r & 0x80) ? 0 : 1;
        dst[97 + 2 * k] = r & 0x7F;
    }

    *(s32 *)(dst + 44) = *(const s16 *)(src + 72);

    if (size > 0x1FFFF) {
        if (src[80] == 1) {
            dst[136] = 1;
            dst[137] |= src[81] & 0x8F;
            dst[138] |= src[82] & 0x8C;
            dst[139] |= src[83] & 0x83;
        }
        if (src[86] == 1) {
            dst[142] = 1;
            dst[143] |= src[87] & 0x8F;
            dst[144] |= src[88] & 0x8C;
            dst[145] |= src[89] & 0x83;
        }
    }
}

/*
 * 0x87e8: build the 296-byte association descriptor from a scan entry and hand
 * it to the controller to join the BSS. Re-arms the per-request slot
 * (sub_4f7c), clears context word-0xC0 bit 0x8 (sub_4f50), allocates and
 * zeroes the 296-byte record, fills its capability half via sub_77b8, then
 * copies five scan-entry words (src +92/+96/+108/+100/+104 -> +152/+156/+160/
 * +164/+168). Raises the busy flag (ctx flags bit 0x4), programs the channel
 * select (command 267, whose seed picks entry 1 or 2 of a {0,1,2} mode table
 * stored at ctx+0xA8) and, on the 0x1b11/0x1b18 silicon revisions, a follow-up
 * command 1540, then issues the join (command 6). On success it re-arms the
 * request path (sub_33dc/sub_4f50), optionally resets the rate set (command 16
 * when src+108 is non-zero), and returns 0. On failure it records a per-entry
 * detail in out+20 (-201 for HW status 0x80410D04, -202 for 0x80410D11, else
 * -1) and returns 0x80410D0B. Either way it drops the busy flag and notifies
 * the worker (sub_8bd4) on the way out.
 */
/* 0x87e8 */ static __attribute__((noipa)) s32 sub_87e8(void *ctxp, void *outp,
                                                 const void *srcp)
{
    WlanContext *ctx = (WlanContext *)ctxp;
    u8 *out = (u8 *)outp;
    const u8 *src = (const u8 *)srcp;
    u8 req[160];
    u32 modeTable[3] = { 0, 1, 2 };
    u32 seed;
    u32 one;
    u8 *buf;
    u32 rev;
    s32 ret;
    s32 rv;

    *(u32 *)(req + 4) = 0;
    sub_4f7c(ctx, req);

    *(u32 *)((u8 *)ctx + 0xC0) &= ~0x8u;
    sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));

    buf = (u8 *)sub_8b70(ctx, 296);
    memset(buf, 0, 296);
    sub_77b8(buf, src, *(u32 *)((u8 *)ctx + 0x1D4));

    *(u32 *)(buf + 152) = *(const u32 *)(src + 92);
    *(u32 *)(buf + 156) = *(const u32 *)(src + 96);
    *(u32 *)(buf + 160) = *(const u32 *)(src + 108);
    *(u32 *)(buf + 164) = *(const u32 *)(src + 100);
    *(u32 *)(buf + 168) = *(const u32 *)(src + 104);

    ctx->flags |= 4;

    seed = (*(u32 *)(buf + 48) & 0x20) ? 1 : 2;
    if (wlanHwDispatch(ctx->hwDev, 267, &seed) == 0)
        *(u32 *)((u8 *)ctx + 0xA8) = modeTable[seed];

    rev = *(u16 *)((u8 *)ctx->hwDev + 0x7C);
    if (rev == 0x1B11 || rev == 0x1B18) {
        one = 1;
        wlanHwDispatch(ctx->hwDev, 1540, &one);
    }

    ret = wlanHwDispatch(ctx->hwDev, 6, buf);
    if (ret == 0) {
        ctx->flags |= 8;
        sub_33dc(ctx, src[6]);
        sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
        if (*(const u32 *)(src + 108) != 0)
            wlanHwDispatch(ctx->hwDev, 16, 0);
        rv = 0;
    } else {
        s32 detail;
        if (ret == (s32)0x80410D04)          /* HW join status -2 */
            detail = -201;
        else if (ret == (s32)0x80410D11)     /* HW join status -3 */
            detail = -202;
        else
            detail = -1;
        *(s32 *)(out + 20) = detail;
        rv = (s32)0x80410D0B;                /* no published SCE name */
    }

    ctx->flags &= ~0x4u;
    sub_8bd4(ctx);
    return rv;
}

/*
 * 0x8484: create/host a BSS (GameMode / ad-hoc group owner).
 *
 * Sibling of sub_87e8 (join): re-arms the per-request slot (sub_4f7c), clears
 * context word-0xC0 bit 0x8 (sub_4f50) and allocates a zeroed 328-byte host
 * descriptor. Copies the 32-byte network name (src+8 -> buf+6) and, when the
 * name is the stored "PSP" wildcard and a group id is cached (ctx+0x178),
 * substitutes the cached two-byte group id (ctx+0x178/0x17A). Fills the fixed
 * fields (src +44/+48/+6/+60/+96 and a constant 1 at +60), folds the eight
 * capability bits of src+62 into buf+80, and copies the two 8-byte WPA/RSN
 * blocks (src+64 -> buf+82, src+100 -> buf+209). Raises the busy flag (ctx
 * flags bit 0x4), programs the channel select (command 267, seed from buf+80
 * bit 0x20 picking entry 1 or 2 of a {0,1,2} mode table stored at ctx+0xA8)
 * and, on the 0x1b11/0x1b18 silicon revisions, a follow-up command 1540, then
 * starts the network (command 7). On success it writes the assigned BSSID back
 * to the caller's entry (src +0/+4), re-arms the request path
 * (sub_4f50/sub_33dc) and sets the hosting flag (bit 0x8). Either way it drops
 * the busy flag, wakes the pool waiter (sub_8bd4) and returns the dispatch
 * result.
 */
/* 0x8484 */ static __attribute__((noipa)) s32 sub_8484(void *ctxp, void *outp,
                                                 void *srcp)
{
    WlanContext *ctx = (WlanContext *)ctxp;
    u8 *src = (u8 *)srcp;
    u8 req[160];
    u32 modeTable[3] = { 0, 1, 2 };
    u32 seed;
    u32 one;
    u8 *buf;
    u32 rev;
    s32 ret;

    (void)outp;

    *(u32 *)(req + 4) = 0;
    sub_4f7c(ctx, req);

    *(u32 *)((u8 *)ctx + 0xC0) &= ~0x8u;
    sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));

    buf = (u8 *)sub_8b70(ctx, 328);
    memset(buf, 0, 328);

    __builtin_memcpy(buf + 6, src + 8, 32);

    if (*(s8 *)((u8 *)ctx + 0x178) != 0) {
        if (memcmp((char *)(buf + 6), "PSP", 3) == 0) {
            *(u16 *)(buf + 6) = *(s16 *)((u8 *)ctx + 0x178);
            buf[8] = *(s8 *)((u8 *)ctx + 0x17A);
        }
    }

    *(u32 *)(buf + 40) = 0;
    *(u32 *)(buf + 44) = *(const u32 *)(src + 44);
    *(u32 *)(buf + 60) = 1;
    *(u32 *)(buf + 48) = *(const u32 *)(src + 48);
    buf[64] = src[6];
    *(u16 *)(buf + 72) = *(const u16 *)(src + 60);
    *(u32 *)(buf + 76) = *(const u32 *)(src + 96);

    /* fold src[62] bits 0..7 into buf[80] bits 0..7 (one bit at a time) */
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 0))
                       | ((((u32)*(const u16 *)(src + 62) >> 0) & 1) << 0);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 1))
                       | ((((u32)*(const u16 *)(src + 62) >> 1) & 1) << 1);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 2))
                       | ((((u32)*(const u16 *)(src + 62) >> 2) & 1) << 2);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 3))
                       | ((((u32)*(const u16 *)(src + 62) >> 3) & 1) << 3);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 4))
                       | ((((u32)*(const u16 *)(src + 62) >> 4) & 1) << 4);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 5))
                       | ((((u32)*(const u16 *)(src + 62) >> 5) & 1) << 5);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 6))
                       | ((((u32)*(const u16 *)(src + 62) >> 6) & 1) << 6);
    *(u32 *)(buf + 80) = (*(u32 *)(buf + 80) & ~(1u << 7))
                       | ((((u32)*(const u16 *)(src + 62) >> 7) & 1) << 7);

    __builtin_memcpy(buf + 82, src + 64, 8);
    __builtin_memcpy(buf + 209, src + 100, 8);

    ctx->flags |= 4;

    seed = (*(u32 *)(buf + 80) & 0x20) ? 1 : 2;
    if (wlanHwDispatch(ctx->hwDev, 267, &seed) == 0)
        *(u32 *)((u8 *)ctx + 0xA8) = modeTable[seed];

    rev = *(u16 *)((u8 *)ctx->hwDev + 0x7C);
    if (rev == 0x1B11 || rev == 0x1B18) {
        one = 1;
        wlanHwDispatch(ctx->hwDev, 1540, &one);
    }

    ret = wlanHwDispatch(ctx->hwDev, 7, buf);
    if (ret == 0) {
        *(u32 *)(src + 0) = *(const u32 *)(buf + 0);
        *(u16 *)(src + 4) = *(const u16 *)(buf + 4);
        sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
        ctx->flags |= 8;
        sub_33dc(ctx, src[6]);
    }

    ctx->flags &= ~0x4u;
    sub_8bd4(ctx);
    return ret;
}

/*
 * 0x7c14: run a WLAN scan and copy the results into the caller's buffer.
 *
 * Builds a 68-byte scan command: maps the request mode (1->1, 2->0, else 2),
 * sets a broadcast BSSID, copies the SSID (length clamped to 32) and, when
 * scanning with a stored "PSP" wildcard SSID, substitutes the cached two-byte
 * group id (ctx+0x178/0x17A). Folds the channel list (req+10..23) into a
 * bitmask at +48, copies the dwell/limits (req+64/+68/+72, the latter two
 * clamped to >= 0) and a band flag at +42, then issues hardware command 2 with
 * the busy flag (ctx flags bit 0x2) raised.
 *
 * On success the chip fills the command's entry count (+60) and entry array
 * pointer (+64); each 152-byte entry whose +52 word equals 1 is a match. The
 * matches are expanded through sub_73a0 into a singly-linked list of output
 * records in the caller's buffer: 96-byte records on the large-descriptor path
 * (ctx+0x1D4 > 0x1FFFF, 92-byte payload) and 84-byte records otherwise
 * (80-byte payload), matching sub_73a0's own size split. The large path is
 * bounded by hdr[20]/96; the small path caps at min(hdr[20]/84, 14) records and
 * may additionally filter entries by the ctx+0x178 group id. hdr[20] is
 * overwritten with the total bytes written and the final record's link is
 * zeroed. Drops the busy flag, wakes the pool waiter (sub_8bd4) and returns the
 * hardware dispatch result.
 */
/* 0x7c14 */ static __attribute__((noipa)) s32 sub_7c14(void *ctxp, void *hdrp,
                                                 const void *reqp, void *outbasep)
{
    WlanContext *ctx = (WlanContext *)ctxp;
    u8 *hdr = (u8 *)hdrp;
    const u8 *req = (const u8 *)reqp;
    u8 *outBase = (u8 *)outbasep;
    u8 *buf;
    u8 *outp;
    u8 *entries;
    const u8 *entry;
    s32 ret;
    s32 count = 0;
    s32 i;
    s32 eoff;
    s32 clen;
    s32 sp8 = 0;
    s32 mode;
    s32 band;
    s32 numEntries;

    buf = (u8 *)sub_8b70(ctx, 68);
    memset(buf, 0, 68);

    mode = *(const s32 *)(req + 0);
    if (mode == 1)
        *(u32 *)(buf + 0) = 1;
    else if (mode == 2)
        *(u32 *)(buf + 0) = 0;
    else
        *(u32 *)(buf + 0) = 2;

    memset(buf + 4, 0xFF, 6);                    /* broadcast BSSID */

    clen = req[24];
    if (clen >= 33)
        clen = 32;
    memcpy(buf + 10, req + 28, clen);            /* SSID */

    if (*(u32 *)(buf + 0) == 0 && *(const s8 *)((const u8 *)ctx + 0x178) != 0) {
        if (clen >= 4 && memcmp((char *)(buf + 10), "PSP", 3) == 0) {
            *(u16 *)(buf + 10) = *(u16 *)((u8 *)ctx + 0x178);
            buf[12] = *(s8 *)((u8 *)ctx + 0x17A);
        }
        sp8 = (clen == 0) ? 1 : sp8;
    }

    band = *(const s32 *)(req + 60);
    buf[42] = (band != 1);
    *(u32 *)(buf + 44) = *(const u32 *)(req + 64);

    *(u32 *)(buf + 48) = 0;
    for (i = 0; i < 14; i++) {
        u32 ch = req[10 + i];
        if (ch == 0)
            break;
        *(u32 *)(buf + 48) |= 1u << (ch - 1);
    }

    {
        s32 r68 = *(const s32 *)(req + 68);
        *(u32 *)(buf + 52) = (r68 > 0) ? r68 : 0;
    }
    {
        s32 r72 = *(const s32 *)(req + 72);
        *(u32 *)(buf + 56) = (r72 > 0) ? r72 : 0;
    }

    ctx->flags |= 2;
    ret = wlanHwDispatch(ctx->hwDev, 2, buf);
    ctx->flags &= ~2u;

    if (ret == 0) {
        if (*(u32 *)((u8 *)ctx + 0x1D4) > 0x1FFFF) {
            /* large-descriptor path: 96-byte output records */
            numEntries = *(s32 *)(buf + 60);
            if (ret < numEntries
                && ret < (s32)(*(u32 *)(hdr + 20)) / 96) {
                entries = *(u8 **)(buf + 64);
                outp = outBase;
                i = 0;
                eoff = 0;
                do {
                    entry = entries + eoff;
                    i++;
                    eoff += 152;
                    if (*(const s32 *)(entry + 52) == 1) {
                        sub_73a0(outp + 4, entry,
                                 *(u32 *)((u8 *)ctx + 0x1D4));
                        count++;
                        *(u32 *)outp = (u32)(outp + 96);
                        outp += 96;
                        numEntries = *(s32 *)(buf + 60);
                        entries = *(u8 **)(buf + 64);
                    }
                } while (i < numEntries
                         && count < (s32)(*(u32 *)(hdr + 20)) / 96);
            }
        } else {
            /* small-descriptor path: 84-byte output records, max 14 */
            u32 d = *(u32 *)(hdr + 20) / 84;
            s32 cap = ((s32)d < 14) ? (s32)d : 14;

            numEntries = *(s32 *)(buf + 60);
            if (numEntries > 0 && cap > 0) {
                entries = *(u8 **)(buf + 64);
                outp = outBase + 84 * count;
                i = 0;
                eoff = 0;
                for (;;) {
                    entry = entries + eoff;
                    if (*(const s32 *)(entry + 52) == 1) {
                        if (sp8 == 0
                            || memcmp((char *)(entry + 12),
                                      (char *)((u8 *)ctx + 0x178), 3) == 0) {
                            sub_73a0(outp + 4, entry,
                                     *(u32 *)((u8 *)ctx + 0x1D4));
                            count++;
                            *(u32 *)outp = (u32)(outp + 84);
                            if (count >= 15)
                                break;
                            outp += 84;
                        }
                        numEntries = *(s32 *)(buf + 60);
                        entries = *(u8 **)(buf + 64);
                    }
                    i++;
                    eoff += 152;
                    if (!(i < numEntries && count < cap))
                        break;
                }
            }
        }
    }

    if (count != 0) {
        if (*(u32 *)((u8 *)ctx + 0x1D4) > 0x1FFFF) {
            *(u32 *)(hdr + 20) = 96 * count;
            *(u32 *)(outBase + 96 * count - 96) = 0;
        } else {
            *(u32 *)(hdr + 20) = 84 * count;
            *(u32 *)(outBase + 84 * count - 84) = 0;
        }
    } else {
        *(u32 *)(hdr + 20) = 0;
    }

    if (*(u32 *)(buf + 64) != 0)
        sub_8bd4(ctx);
    sub_8bd4(ctx);
    return ret;
}

/*
 * 0x8058: associate/join an infrastructure BSS and drive the connect handshake.
 *
 * Builds a 16-byte association request from the candidate entry (BSSID word at
 * src+0, type/flags from src+4 and the eight capability bits of src+62 folded
 * into buf[4] bits 16..23, src+92, and the cached group id at ctx+0xCE), raises
 * the busy flag (bit 0x4) and programs the channel select (command 267, seed
 * from buf[4] bit 21 picking entry 1 or 2 of the {0,1,2} mode table stored at
 * ctx+0xA8). Depending on the security mode (ctx+0xD4): mode 3 first builds a
 * 152-byte join descriptor via sub_77b8, masks its WPA/RSN cipher bits
 * (ctx+0xD8 == 2 -> 0x4, == 4 -> 0x8) and issues command 1029; all modes then
 * issue the association command 10, the connect timeout (command 1281, 10 s),
 * the join (command 3) and the blocking wait (command 1281). On success it sets
 * the connected flag (bit 0x1), re-arms the request path (sub_33dc/sub_4f50),
 * and for an active scan (flags bit 0x40) either marks hidden (bit 0x8000 in
 * mode 3) or waits and enables the rate set (command 12); sub_3448 notifies the
 * worker. On the handshake errors 0x80410D11/0x80410D04 it records a detail
 * (-102/-101) in out+20 and returns 0x80410D07/0x80410D09; any other failure
 * records -1, fires a disconnect notification (command 11) and returns -1.
 * Drops the busy flag and wakes the pool waiter (sub_8bd4) on the way out.
 */
/* 0x8058 */ static __attribute__((noipa)) s32 sub_8058(void *ctxp, void *outp,
                                                 const void *srcp)
{
    WlanContext *ctx = (WlanContext *)ctxp;
    u8 *out = (u8 *)outp;
    const u8 *src = (const u8 *)srcp;
    u8 *buf;
    u32 seed;
    u32 modeArg;
    u8 c10[12];
    u32 timeout;
    u8 rec[152];
    s32 s2;
    s32 mode;

    buf = (u8 *)sub_8b70(ctx, 16);
    *(u32 *)(buf + 0) = 0;
    *(u32 *)(buf + 4) = 0;
    *(u32 *)(buf + 8) = 0;
    *(u32 *)(buf + 12) = 0;

    *(u32 *)(buf + 0) = *(const u32 *)(src + 0);
    *(u16 *)(buf + 4) = *(const u16 *)(src + 4);
    /* fold src[62] bits 0..7 into buf[4] bits 16..23 (one bit at a time) */
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 16))
                      | ((((u32)*(const u16 *)(src + 62) >> 0) & 1) << 16);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 17))
                      | ((((u32)*(const u16 *)(src + 62) >> 1) & 1) << 17);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 18))
                      | ((((u32)*(const u16 *)(src + 62) >> 2) & 1) << 18);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 19))
                      | ((((u32)*(const u16 *)(src + 62) >> 3) & 1) << 19);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 20))
                      | ((((u32)*(const u16 *)(src + 62) >> 4) & 1) << 20);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 21))
                      | ((((u32)*(const u16 *)(src + 62) >> 5) & 1) << 21);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 22))
                      | ((((u32)*(const u16 *)(src + 62) >> 6) & 1) << 22);
    *(u32 *)(buf + 4) = (*(u32 *)(buf + 4) & ~(1u << 23))
                      | ((((u32)*(const u16 *)(src + 62) >> 7) & 1) << 23);
    *(u32 *)(buf + 8) = *(const u32 *)(src + 92);
    *(u16 *)(buf + 12) = *(u16 *)((u8 *)ctx + 0xCE);

    ctx->flags |= 4;

    seed = ((*(u32 *)(buf + 4) >> 21) & 1) ? 1 : 2;
    modeArg = seed;
    if (wlanHwDispatch(ctx->hwDev, 267, &modeArg) == 0) {
        u32 modeTable[3] = { 0, 1, 2 };
        *(u32 *)((u8 *)ctx + 0xA8) = modeTable[seed];
    }

    *(u32 *)(c10 + 0) = 0;
    *(u32 *)(c10 + 4) = *(u32 *)(buf + 0);
    *(u16 *)(c10 + 8) = *(u16 *)(buf + 4);

    mode = *(s32 *)((u8 *)ctx + 0xD4);
    if (mode == 1) {
        *(u32 *)(c10 + 0) = (*(u32 *)((u8 *)ctx + 0xDC) != 0);
    } else if (mode == 3) {
        memset(rec, 0, 152);
        sub_77b8(rec, src, *(u32 *)((u8 *)ctx + 0x1D4));

        {
            s32 d8 = *(s32 *)((u8 *)ctx + 0xD8);
            if (d8 == 2 || d8 == 4) {
                u8 mask = (d8 == 4) ? 0x8 : 0x4;
                rec[138] &= mask;
                rec[144] &= mask;
                if (rec[136] != 0 && rec[142] != 0) {
                    if (rec[138] != 0) {
                        rec[142] = 0;
                        rec[144] = 0;
                    } else if (rec[144] != 0) {
                        rec[136] = 0;
                    }
                }
            }
        }
        wlanHwDispatch(ctx->hwDev, 1029, rec);
    }

    s2 = wlanHwDispatch(ctx->hwDev, 10, c10);
    if (s2 < 0)
        return s2;

    timeout = 10000000;
    wlanHwDispatch(ctx->hwDev, 1281, &timeout);
    wlanHwDispatch(ctx->hwDev, 3, buf);
    s2 = wlanHwDispatch(ctx->hwDev, 1281, 0);

    if (s2 == (s32)0x80410D11) {
        *(s32 *)(out + 20) = -102;
        s2 = (s32)0x80410D07;
        goto cleanup;
    }
    ctx->flags &= ~4u;
    if ((s32)0x80410D11 < s2) {
        if (s2 == 0) {
            ctx->flags |= 1;
            sub_33dc(ctx, src[6]);
            *(s32 *)(out + 20) = 0;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            if (ctx->flags & 0x40) {
                if (*(s32 *)((u8 *)ctx + 0xD4) == 3) {
                    ctx->flags |= 0x8000u;
                    goto cleanup;
                }
                sceKernelDelayThread((u32)*(u16 *)((u8 *)ctx + 0xCE) * 1000);
                {
                    u16 one = 1;
                    wlanHwDispatch(ctx->hwDev, 12, &one);
                }
            }
            sub_3448(ctx);
            goto cleanup;
        }
        /* s2 != 0: fall through to the generic-failure notification */
    } else if (s2 == (s32)0x80410D04) {
        *(s32 *)(out + 20) = -101;
        s2 = (s32)0x80410D09;
        goto cleanup;
    }

    /* generic failure: record -1 and fire a disconnect notification */
    s2 = -1;
    *(s32 *)(out + 20) = -1;
    {
        u8 *nb = (u8 *)sub_8b70(ctx, 8);
        if (nb == 0) {
            s2 = (s32)0x80410D09;
        } else {
            *(u16 *)(nb + 0) = 0;
            *(u16 *)(nb + 2) = 0;
            *(u16 *)(nb + 4) = 0;
            *(u16 *)(nb + 6) = 0;
            *(u32 *)(nb + 0) = *(const u32 *)(buf + 0);
            *(u16 *)(nb + 4) = *(u16 *)(buf + 4);
            *(u16 *)(nb + 6) = 1;
            wlanHwDispatch(ctx->hwDev, 11, nb);
            sub_8bd4(ctx);
        }
    }

cleanup:
    sub_8bd4(ctx);
    return s2;
}

/* 0x18b64: channel-code group table, indexed by the context's mode field
 * (ctx+0xA8). For 6.60 the three entries are the identity mapping. */
static const u32 g_wlanChanCodeTbl[3] = { 0u, 1u, 2u };

/*
 * 0x1284: loads the WLAN chip's radio defaults right after power-up. Reads a
 * region byte from ID storage (key 0x45) for its side effect, then programs
 * the sequencer with a fixed run of hardware-dispatch commands: bring the
 * radio sequencer down then up (263), select the channel-code group for the
 * current mode (267), push the default TX power / preamble (261) and the
 * antenna word (259), and write three RF registers through the set-parameter
 * channel (257, codes 0x2010101 / 0x2010104 / 0x2010102). On the "0x1000"
 * hardware variant it derives a capability pair from the Baryon version and
 * pushes it via command 1538. Any failing dispatch aborts with -1; the final
 * channel poke (command 9) runs on every path and its result is ignored.
 *
 * Called by sub_724c and sub_4ebc.
 */
/* 0x1284 */ static __attribute__((noipa)) s32 sub_1284(void *ctxp)
{
    u8 *ctx = (u8 *)ctxp;
    s8 regionByte;                                   /* ID-storage read, then discarded */
    u32 cmd263[2];
    u32 cmd267;
    u8  cmd261[4];
    u32 cmd259;
    struct { u32 code; u32 len; void *data; } setParam;
    u16 paramVal;
    u32 cmd9;

    if (sceIdStorageLookup(0x45, 2, &regionByte, 1) < 0)
        regionByte = 0;
    (void)regionByte;

    /* command 263: stop then start the radio sequencer */
    cmd263[0] = 0;
    cmd263[1] = 0;
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 263, cmd263) < 0)
        return -1;
    cmd263[0] = 1;
    cmd263[1] = 0;
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 263, cmd263) < 0)
        return -1;

    /* command 267: select the channel-code group for the current mode */
    cmd267 = g_wlanChanCodeTbl[*(u32 *)(ctx + 0xA8)];
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 267, &cmd267) < 0)
        return -1;

    /* command 261: default TX power / preamble */
    *(u32 *)(ctx + 0xB4) = 10;
    *(s8 *)(ctx + 0xB3)  = -32;
    *(u8 *)(ctx + 0xB2)  = 7;
    cmd261[1] = 7;
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 261, cmd261) < 0)
        return -1;

    /* command 259: antenna / diversity word */
    cmd259 = *(u32 *)(ctx + 0xAC);
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 259, &cmd259) < 0)
        return -1;

    /* command 257: three RF registers via the set-parameter channel */
    paramVal = *(u16 *)(ctx + 0xCA);
    setParam.code = 0x2010101;
    setParam.len  = 2;
    setParam.data = &paramVal;
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 257, &setParam) < 0)
        return -1;

    paramVal = *(u16 *)(ctx + 0xC8);
    setParam.code = 0x2010104;
    setParam.len  = 2;
    setParam.data = &paramVal;
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 257, &setParam) < 0)
        return -1;

    paramVal = *(u8 *)(ctx + 0xCC);
    setParam.code = 0x2010102;
    setParam.len  = 2;
    setParam.data = &paramVal;
    if (wlanHwDispatch(*(void **)(ctx + 0x184), 257, &setParam) < 0)
        return -1;

    /* command 1538: Baryon-version capability pair, only on the 0x1000 variant */
    if (*(u16 *)(ctx + 0x1D8) == 0x1000) {
        u32 ver = (u32)_sceSysconGetBaryonVersion();
        u32 hb  = (ver >> 16) & 0xff;
        s32 capA, capB;

        if ((hb & 0xf0) == 0x20) {
            if (hb < 38)      { capA = 8;  capB = 5; }
            else if (hb < 41) { capA = 10; capB = 8; }
            else if (hb < 44) { capA = 8;  capB = 5; }
            else              { capA = 10; capB = 8; }
        } else if ((hb - 0x30) < 16) {
            capA = 10; capB = 8;
        } else {
            capA = 8;  capB = 5;
        }

        {
            u16 cap[3];
            cap[0] = 1;
            cap[1] = (u16)capA;
            cap[2] = (u16)capB;
            wlanHwDispatch(*(void **)(ctx + 0x184), 1538, cap);
        }
    }

    /* command 9: final channel poke (result ignored) */
    cmd9 = *(u32 *)(ctx + 0xC0) & 0x1ff;
    wlanHwDispatch(*(void **)(ctx + 0x184), 9, &cmd9);
    return 0;
}

/*
 * 0x50f0: the WLAN driver's internal command dispatcher. Runs a per-command
 * handler under the driver lock. "cmd" selects the handler; a2p/a3p carry the
 * command's in/out payload. Returns 0 on success or a negative sce error.
 * Unhandled commands fall to the shared tail, which (under an interrupt guard)
 * tears down the bound network interface if one is pending, then unlocks.
 *
 * reg map: a0->s2 (ctx), a1->s0 (cmd), a2->s3 (a2p), a3->s1 (a3p), s4 = ret.
 * The handlers converge on two shared exits: l533c (ret>=0 -> clean leave,
 * else error leave) and l5344 (immediate error leave); both run "leave".
 */
/* Descriptor-slot tables for cmd 266/271 (0x18F0C / 0x18F1C), indexed by the
 * per-slot type code: the value written to ctx+0xE4+i*20, and the number of
 * payload bytes copied into ctx+0xE8+i*20. */
static const u32 g_wlanDescCode[4] = { 0, 1, 2, 3 };
static const u32 g_wlanDescSize[4] = { 0, 5, 13, 16 };

/* Rate-index lookup for cmd 515/516 (0x18F64) and the value map it feeds
 * (0x18B80). cmd 516 maps a0 through the hardware and caches it at ctx+0xA8;
 * cmd 515 reports the table index matching that cached value. */
static const u32 g_wlanRateLut[6] = { 0, 1, 2, 0x2C, 0, 0 };
static const u32 g_wlanRateMap[4] = { 0, 1, 2, 0x00505350 };

/* Channel/rate table at 0x18F3C for cmd 258/259: maps a rate code to its index.
 * The retail scan bounds 40 entries but only the first 13 hold rate codes (the
 * bytes beyond belong to adjacent rodata and never match a valid code). */
typedef struct { u8 code; u32 val; } WlanChanCfg;   /* 8 bytes: code@0, val@4 */
static const WlanChanCfg g_wlanChanCfg[13] = {
    { 0x00, 0 }, { 0x02, 1 }, { 0x04, 2 }, { 0x0B, 3 }, { 0x16, 4 },
    { 0x00, 1 }, { 0x02, 0x2C }, { 0x00, 0 }, { 0x00, 0 }, { 0x00, 0 },
    { 0x00, 0 }, { 0x00, 0 }, { 0x0C, 2 }
};

/* 0x50f0 */ __attribute__((noipa))
static s32 sub_50f0(void *a0p, s32 cmd, void *a2p, void *a3p)
{
    WlanContext *ctx = (WlanContext *)a0p;
    s32 ret = 0;                    /* s4 */
    s32 dcmd = 3, darg = 0;         /* netif-teardown variant chosen at exit */
    s32 intr;
    void *req;                      /* *a3p, shared by the connect paths (l5638) */

    wlanLock(ctx);

    if (cmd == 1) {                 /* 0x5204: read 3 device-info words (hw 513) */
        u16 *b = (u16 *)sub_8b70(ctx, 20);
        wlanHwDispatch(ctx->hwDev, 513, b);
        *(u16 *)((u8 *)a2p + 0) = b[0];
        *(u16 *)((u8 *)a2p + 2) = b[2];
        *(u16 *)((u8 *)a2p + 4) = b[4];
        sub_8bd4(ctx);
        goto leave;
    }

    if (cmd == 4) {                 /* 0x525c: disconnect / tear down association */
        u32 fl = ctx->flags;
        u32 bss;
        if ((fl & 9) == 0)
            goto l5300;
        fl |= 0x400;
        bss = *(u32 *)((u8 *)ctx + 0xC4);
        ctx->flags = fl;
        if (bss == 1)
            goto l5398;
        {
            void *hw = ctx->hwDev;
            u32 zero32 = 0;
            u16 sil = *(u16 *)((u8 *)hw + 0x7C);
            s32 r8;
            if (sil == 0x1b11 || sil == 0x1b18)
                wlanHwDispatch(hw, 1540, &zero32);   /* l5388 */
            r8 = wlanHwDispatch(hw, 8, 0);
            if (r8 == 0) {                            /* l5368 */
                u32 f = ctx->flags;
                f &= ~8u;
                sub_33dc(ctx, 0);
                ctx->flags = f;
                ret = 0;
                goto l52e4;
            }
            *(s32 *)((u8 *)a2p + 16) =
                (r8 == (s32)0x80410d11) ? -301 : -1;
            ret = (s32)0x80410d15;
            goto l52e4;
        }
    }

    if (cmd == 3) {                 /* 0x5590: connect / start association */
        u32 fl = ctx->flags;
        u16 ri;
        u32 mode;
        req = *(void **)a3p;
        if (fl & 2) { ret = (s32)0x80410d03; goto l5344; }
        if (fl & 4) { ret = (s32)0x80410d02; goto l5344; }
        ri = (u16)(*(u16 *)((u8 *)ctx + 0xB0) >> 8);
        ret = (s32)0x80410d04;
        if (sub_3d34(&ri, *(u8 *)((u8 *)req + 6)) == 0)
            goto l5344;
        if (*(u8 *)((u8 *)req + 7) >= 33) { ret = (s32)0x80410d04; goto l5344; }
        mode = *(u32 *)((u8 *)req + 0x28);
        if (mode == 1) {                              /* 0x5688 */
            u32 bss = *(u32 *)((u8 *)ctx + 0xC4);
            if (bss != 0)
                goto l56ac;
            if (sub_7164(ctx, 1) != 0) { ret = (s32)0x80410002; goto l5344; }
            goto l56ac;
        }
        if (*(u32 *)((u8 *)ctx + 0xC4) == 1) {        /* l566c */
            if (sub_7164(ctx, 0) != 0) { ret = (s32)0x80410002; goto l5344; }
        }
        /* l5610: program channel then build the association via sub_87e8 */
        {
            u32 cw = *(u8 *)((u8 *)req + 6);
            wlanHwDispatch(ctx->hwDev, 265, &cw);
            ret = sub_87e8(ctx, a2p, req);
        }
        goto l5638;

    l56ac:
        ret = sub_8058(ctx, a2p, req);
        if (ret < 0)
            goto l5738;
    l56c0:
        if (ret != 0)
            goto l533c;
        {
            void *hw = ctx->hwDev;
            u16 sil = *(u16 *)((u8 *)hw + 0x7C);
            if (sil == 1) {                           /* l570c */
                u8 buf[8];
                *(u16 *)(buf + 0) = (u16)0xa468;
                *(u32 *)(buf + 4) = *(u8 *)((u8 *)ctx + 0x1F0);
                ((s32 (*)(void *, s32, void *))
                    (*(void **)((u8 *)hw + 0xD0)))(hw, 523, buf);
                goto l5638;
            }
            if (sil == 0x1b11 || sil == 0x1b18) {
                u32 w = *(u8 *)((u8 *)ctx + 0x1F0);
                wlanHwDispatch(hw, 1541, &w);
            }
        }
    l5638:
        if (ret != 0)
            goto l533c;
        __builtin_memset((u8 *)ctx + 8, 0, 152);
        sub_77b8((u8 *)ctx + 8, req, *(u32 *)((u8 *)ctx + 0x1D4));
        goto l533c;

    l5738:  /* sub_8058 rejected: reset the descriptor state, retry at l56c0 */
        {
            u32 st = *(u32 *)((u8 *)ctx + 0xD4);
            if (st == 1) {
                u8 tmp[160];
                u8 *p;
                s32 i;
                __builtin_memset(tmp, 0, 160);
                sub_4f7c(ctx, tmp);
                *(u32 *)((u8 *)ctx + 0xE0) = 0;
                *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
                p = (u8 *)ctx + 0xE4;
                for (i = 3; i >= 0; i--) {
                    *(u32 *)(p + 0) = 0; *(u32 *)(p + 4) = 0;
                    *(u32 *)(p + 8) = 0; *(u32 *)(p + 12) = 0;
                    *(u32 *)(p + 16) = 0;
                    p += 20;
                }
                *(u32 *)((u8 *)ctx + 0xD4) = 0;
            } else if (st == 3) {
                u32 z = 0;
                wlanHwDispatch(ctx->hwDev, 1027, &z);
                *(u32 *)((u8 *)ctx + 0xD4) = 0;
            } else {
                *(u32 *)((u8 *)ctx + 0xD4) = 0;
            }
            goto l56c0;
        }
    }

    if (cmd == 2) {                 /* 0x57d4: re-key / update association material */
        ret = sub_7c14(ctx, a2p,
                       *(void **)((u8 *)a3p + 0),
                       *(void **)((u8 *)a3p + 4));
        if (ret != 0) {
            sub_724c(ctx, 0);
            sub_3e8(ctx);
        } else {
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
        }
        goto l533c;
    }

    if (cmd == 6) {                 /* 0x5834: set power-save state */
        u32 v = *(u32 *)a2p;
        ret = sub_4f50(ctx, v);
        if (ret != 0)
            goto l533c;
        *(u32 *)((u8 *)ctx + 0xC0) = v;
        if ((v & 3) == 3)
            ctx->flags |= 0x80;
        else
            ctx->flags &= ~0x80u;
        goto l533c;
    }

    if (cmd == 7 || cmd == 8 || cmd == 11 || cmd == 12) {  /* 0x5874 */
        u8 *req = (u8 *)a2p;
        u8 frame[6];
        if (*(u32 *)((u8 *)ctx + 0x1D4) <= 0x1ffff) {
            ret = 0;
            goto leave;
        }
        if (cmd == 7 || cmd == 8) {             /* build from req[21..23] */
            frame[0] = 1;
            frame[1] = 0;
            frame[2] = 94;
            frame[3] = req[21] & 0x7f;
            frame[4] = req[22];
            frame[5] = req[23];
        } else {                                /* cmd 11/12: build from req[16..21] */
            frame[0] = req[16];
            frame[1] = req[17];
            frame[2] = req[18];
            frame[3] = req[19];
            frame[4] = req[20];
            frame[5] = req[21];
        }
        if (cmd == 7 || cmd == 11) {            /* 0x58dc: hw 17 (add) */
            ret = wlanHwDispatch(ctx->hwDev, 17, frame);
            if (ret != (s32)0x80410d84)
                goto l533c;
            {
                u32 a = *(u32 *)((u8 *)ctx + 0xC0) | 0x100;
                sub_4f50(ctx, a);
                *(u32 *)((u8 *)ctx + 0xC0) = a;
            }
            ret = 0;
            goto leave;
        }
        /* 0x591c: hw 18 (remove) */
        ret = wlanHwDispatch(ctx->hwDev, 18, frame);
        if (ret == 0) {
            u32 a = *(u32 *)((u8 *)ctx + 0xC0) & ~0x100u;
            *(u32 *)((u8 *)ctx + 0xC0) = a;
            sub_4f50(ctx, a);
            ret = 0;
            goto l533c;
        }
        if (ret == (s32)0x80410d85) {
            ret = 0;
            goto leave;
        }
        goto l533c;
    }

    if (cmd == 9) {                 /* 0x599c: no-op acknowledge */
        ret = 0;
        goto leave;
    }

    if (cmd == 10) {                /* 0x59ac: poke current MAC (hw 11), wake pool */
        u8 *buf = (u8 *)sub_8b70(ctx, 8);
        *(u16 *)(buf + 0) = 0;
        *(u16 *)(buf + 2) = 0;
        *(u16 *)(buf + 4) = 0;
        *(u16 *)(buf + 6) = 0;
        __builtin_memcpy(buf + 0, (u8 *)ctx + 12, 4);
        buf[4] = *((u8 *)ctx + 16);
        buf[5] = *((u8 *)ctx + 17);
        *(u16 *)(buf + 6) = 0;
        wlanHwDispatch(ctx->hwDev, 11, buf);
        sub_8bd4(ctx);
        goto leave;
    }

    if (cmd == 5) {                 /* 0x5a18: connect, mode 2 only (via sub_8484) */
        u16 ri;
        if (ctx->flags & 2) { ret = (s32)0x80410d03; goto l5344; }
        if (ctx->flags & 4) { ret = (s32)0x80410d02; goto l5344; }
        req = *(void **)a3p;
        ri = (u16)(*(u16 *)((u8 *)ctx + 0xB0) >> 8);
        ret = (s32)0x80410d04;
        if (sub_3d34(&ri, *(u8 *)((u8 *)req + 6)) == 0)
            goto l5344;
        if (*(u8 *)((u8 *)req + 7) >= 33) { ret = (s32)0x80410d04; goto l5344; }
        if (*(u32 *)((u8 *)req + 0x28) != 2) { ret = (s32)0x80410d04; goto l5344; }
        if (*(u32 *)((u8 *)ctx + 0xC4) == 1) {
            if (sub_7164(ctx, 0) != 0) { ret = (s32)0x80410002; goto l5344; }
        }
        {
            u32 cw = *(u8 *)((u8 *)req + 6);
            wlanHwDispatch(ctx->hwDev, 265, &cw);
        }
        ret = sub_8484(ctx, a2p, req);
        if (ret == 0)
            goto l5638;
        ret = (s32)0x80410d04;
        goto l5344;
    }

    if (cmd == 257) {               /* 0x5b24: set operating mode (remapped) */
        u32 m = *(u32 *)a2p;
        s32 mv;
        if (m == 0)      mv = 0;
        else if (m == 1) mv = 2;
        else if (m == 2) mv = 1;
        else if (m == 3) mv = 3;
        else { ret = (s32)0x80410d04; goto l533c; }
        ret = sub_724c(ctx, mv);
        goto l533c;
    }

    if (cmd == 262 || cmd == 263) { /* 0x609c / 0x5e44: read 2 cfg bytes via hw 258 */
        u8 out2[4];
        u32 *b = (u32 *)sub_8b70(ctx, 12);
        b[0] = (cmd == 262) ? 0x02010101u : 0x02010104u;
        b[1] = 2;
        *(void **)(b + 2) = out2;               /* descriptor's out pointer */
        ret = wlanHwDispatch(ctx->hwDev, 258, b);
        ((u8 *)a2p)[0] = out2[0];
        ((u8 *)a2p)[1] = out2[1];
        sub_8bd4(ctx);
        goto l533c;
    }

    if (cmd == 264) {               /* 0x5e08: read one cfg word via hw 259 */
        u32 tmp = *(u32 *)a2p;
        ret = wlanHwDispatch(ctx->hwDev, 259, &tmp);
        if (ret != 0) { *(u32 *)a2p = 6; goto l533c; }
        *(u32 *)a2p = tmp;
        *(u32 *)((u8 *)ctx + 0xAC) = tmp;
        goto l533c;
    }

    if (cmd == 268) {               /* 0x5ec0: copy association info out */
        sub_73a0(*(void **)a3p, (u8 *)ctx + 8, *(u32 *)((u8 *)ctx + 0x1D4));
        goto leave;
    }

    if (cmd == 544) {               /* 0x66a0: read extended device-info word (hw 513) */
        u32 *b = (u32 *)sub_8b70(ctx, 20);
        wlanHwDispatch(ctx->hwDev, 513, b);
        *(u32 *)a2p = *(u32 *)((u8 *)b + 16);
        sub_8bd4(ctx);
        goto leave;
    }

    if (cmd == 560) {               /* 0x6704: get stored pair */
        *(u32 *)((u8 *)a2p + 0) = *(u32 *)((u8 *)ctx + 0x1E8);
        *(u32 *)((u8 *)a2p + 4) = *(u32 *)((u8 *)ctx + 0x1EC);
        goto leave;
    }
    if (cmd == 561) {               /* 0x66f0: set stored pair */
        *(u32 *)((u8 *)ctx + 0x1E8) = *(u32 *)((u8 *)a2p + 0);
        *(u32 *)((u8 *)ctx + 0x1EC) = *(u32 *)((u8 *)a2p + 4);
        goto leave;
    }
    if (cmd == 562) {               /* 0x66e4: get stored byte */
        ((u8 *)a2p)[0] = *((u8 *)ctx + 0x1F0);
        goto leave;
    }
    if (cmd == 563) {               /* 0x7158: set stored byte */
        *((u8 *)ctx + 0x1F0) = ((u8 *)a2p)[0];
        goto leave;
    }

    if (cmd == 270) {               /* 0x60d8: read "power-save active" flag (bit 6) */
        *(s32 *)((u8 *)a2p + 16) = (s32)((ctx->flags >> 6) & 1);
        goto leave;
    }

    if (cmd == 269) {               /* 0x60e8: set power-save state, optionally idle */
        if (*(s32 *)((u8 *)a2p + 16) == 1)
            ctx->flags |= 0x40;
        else
            ctx->flags &= ~0x40u;
        if ((ctx->flags & 1) == 0)
            goto leave;
        {
            u16 mode = (*(s32 *)((u8 *)a2p + 16) == 1) ? 1 : 2;
            wlanHwDispatch(ctx->hwDev, 12, &mode);
        }
        if (*(s32 *)((u8 *)a2p + 16) != 0)
            goto leave;
        *(u32 *)((u8 *)ctx->hwDev + 0x5E8) = 0;
        *(u32 *)((u8 *)ctx + 4) = 2;
        if (sub_8b18((u8 *)ctx + 0x1B4) == 0)
            goto leave;
        {
            u32 *b = (u32 *)sub_8b70(ctx, 36);
            b[0] = 0; b[1] = 0; b[2] = 0x80000002u; b[3] = 0; b[4] = 0;
            b[5] = 0; b[6] = 0; b[7] = 0; b[8] = 0;
            sceKernelSendMbx(ctx->mbx, b);
        }
        goto leave;
    }

    if (cmd == 266) {               /* 0x5ed8: program security descriptors */
        u32 *cs = *(u32 **)a3p;
        s32 state = *(s32 *)((u8 *)ctx + 0xD4);
        s32 op, i;
        *(u32 *)((u8 *)ctx + 0xDC) = 0;
        if (state == 1) {
            u8 tmp[160];
            memset(tmp, 0, 160);
            ret = sub_4f7c(ctx, tmp);
        }
        op = (s32)cs[1];                                /* cmdStruct[4] */
        if ((u32)op > 2) {                              /* invalid op code */
            *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
            ret = (s32)0x80410d04;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            goto l533c;
        }
        if (op == 1) {
            ret = sub_4f7c(ctx, cs);
            if (ret != 0) goto l533c;
            *(u32 *)((u8 *)ctx + 0xC0) |= 8u;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
        } else if (op == 2) {
            ret = sub_4f7c(ctx, cs);
            *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            if (ret != 0) goto l533c;
        } else {                                        /* op == 0 */
            *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            if (ret != 0) goto l533c;
        }
        if (op == 1) {
            *(u32 *)((u8 *)ctx + 0xD4) = 1;
        } else if (op == 2) {
            u32 sub = cs[0x27];                          /* cmdStruct[0x9c] */
            *(u32 *)((u8 *)ctx + 0xD4) = 3;
            *(u32 *)((u8 *)ctx + 0xD8) = (sub == 4) ? 2u : (sub == 8) ? 4u : 0u;
        } else {
            *(u32 *)((u8 *)ctx + 0xD4) = 0;
        }
        *(u32 *)((u8 *)ctx + 0xE0) = cs[2];              /* cmdStruct[8] */
        for (i = 0; i < 4; i++) {
            u32 type = *(u32 *)((u8 *)cs + i * 20 + 12);
            if (type < 4) {
                *(u32 *)((u8 *)ctx + 0xE4 + i * 20) = g_wlanDescCode[type];
                memcpy((u8 *)ctx + 0xE8 + i * 20, (u8 *)cs + i * 20 + 16,
                       g_wlanDescSize[type]);
            }
        }
        goto l533c;
    }

    if (cmd == 271) {               /* 0x6200: program descriptors (variant) */
        u32 *cs = *(u32 **)a3p;
        s32 state = *(s32 *)((u8 *)ctx + 0xD4);
        s32 op, i;
        *(u32 *)((u8 *)ctx + 0xDC) = (cs[0] == 1) ? 1u : 0u;
        if (state == 1) {
            u8 tmp[160];
            memset(tmp, 0, 160);
            ret = sub_4f7c(ctx, tmp);
        }
        op = (s32)cs[1];
        if ((u32)op > 2) {
            *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
            ret = (s32)0x80410d04;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            goto l533c;
        }
        if (op == 1) {
            ret = sub_4f7c(ctx, cs);
            if (ret != 0) goto l533c;
            *(u32 *)((u8 *)ctx + 0xC0) |= 8u;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
        } else if (op == 2) {
            ret = sub_4f7c(ctx, cs);
            *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            if (ret != 0) goto l533c;
        } else {
            *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
            sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
            if (ret != 0) goto l533c;
        }
        if (op == 1) {
            *(u32 *)((u8 *)ctx + 0xD4) = 1;
        } else if (op == 2) {
            u32 sub = cs[0x27];
            *(u32 *)((u8 *)ctx + 0xD4) = 3;
            *(u32 *)((u8 *)ctx + 0xD8) = (sub == 4) ? 2u : (sub == 8) ? 4u : 0u;
        } else {
            *(u32 *)((u8 *)ctx + 0xD4) = 0;
        }
        *(u32 *)((u8 *)ctx + 0xE0) = cs[2];
        for (i = 0; i < 4; i++) {
            u32 type = *(u32 *)((u8 *)cs + i * 20 + 12);
            if (type < 4) {
                *(u32 *)((u8 *)ctx + 0xE4 + i * 20) = g_wlanDescCode[type];
                memcpy((u8 *)ctx + 0xE8 + i * 20, (u8 *)cs + i * 20 + 16,
                       g_wlanDescSize[type]);
            }
        }
        goto l533c;
    }

    if (cmd == 272 || cmd == 273) { /* 0x63b4: read signal/rate, derive ctx rate */
        u8 sp[4];                   /* [0]=value, [1]=rate, [2..3]=aux half */
        if (cmd == 272)
            sp[1] = ((u8 *)a2p)[0];
        ret = wlanHwDispatch(ctx->hwDev, (cmd == 272) ? 261 : 262, sp);
        if (ret != 0) goto l533c;
        {
            u8  rate  = sp[1];
            u8  value = sp[0];
            u16 aux   = *(u16 *)(sp + 2);
            *(u32 *)((u8 *)a2p + 0) = (u32)rate;
            *(u32 *)((u8 *)a2p + 8) = aux;
            *(u32 *)((u8 *)a2p + 4) = value;
            *((u8 *)ctx + 0xB2) = rate;
            if (value != 0) {
                *(u32 *)((u8 *)ctx + 0xB4) = aux;
                *((u8 *)ctx + 0xB3) = (u8)(((u32)rate << 8) / value);
            } else {
                *(u32 *)((u8 *)ctx + 0xB4) = 7;
                *((u8 *)ctx + 0xB3) = (u8)-128;
            }
        }
        goto l533c;
    }

    if (cmd == 513 || cmd == 514) { /* 0x643c: query/apply a tri-state hw flag */
        u32 sp[2];                  /* [0]=sp336, [1]=sp340 */
        u32 in = *(u32 *)((u8 *)a2p + 4);
        sp[0] = (*(u32 *)((u8 *)a2p + 0) != 0) ? 1u : 0u;
        sp[1] = (in == 0) ? 0u : (in == 1) ? 1u : 0xffffu;
        ret = wlanHwDispatch(ctx->hwDev, (cmd == 514) ? 263 : 264, sp);
        if (ret != 0) goto l533c;
        if (cmd != 513) goto l533c;
        {
            u32 o = sp[1];
            *(u32 *)((u8 *)a2p + 4) = (o == 0) ? 0u : (o == 1) ? 1u : 255u;
        }
        goto l533c;
    }

    if (cmd == 516) {               /* 0x64c8: program rate, cache its readback */
        u32 hwv = g_wlanRateLut[*(u32 *)a2p];
        ret = wlanHwDispatch(ctx->hwDev, 267, &hwv);
        if (ret != 0) goto leave;
        *(u32 *)((u8 *)ctx + 0xA8) = g_wlanRateMap[hwv];
        {
            u32 want = g_wlanRateLut[*(u32 *)a2p];
            u32 i;
            for (i = 0; i < 3; i++)
                if (g_wlanRateLut[i] == want) break;
            *(u32 *)a2p = i;
        }
        goto leave;
    }
    if (cmd == 515) {               /* 0x6578: report cached rate's table index */
        u32 want = g_wlanRateLut[*(u32 *)((u8 *)ctx + 0xA8)];
        u32 i;
        for (i = 0; i < 3; i++)
            if (g_wlanRateLut[i] == want) break;
        *(u32 *)a2p = i;
        goto leave;
    }

    if (cmd >= 528 && cmd <= 533) { /* 0x6590 / 0x6638: hw register get/set pairs */
        u8 sp[8];                   /* [0..1] half in, [4..7] word in/out */
        *(u16 *)sp = (u16)*(u32 *)a2p;
        *(u32 *)(sp + 4) = *(u32 *)((u8 *)a2p + 4);
        if ((cmd & 1) == 0) {       /* even command: read the value back */
            wlanHwDispatch(ctx->hwDev, (u32)cmd - 6, sp);
            *(u32 *)((u8 *)a2p + 4) = *(u32 *)(sp + 4);
        } else {                    /* odd command: write only */
            wlanHwDispatch(ctx->hwDev, (u32)cmd - 6, sp);
        }
        goto leave;
    }

    if (cmd == 258) {               /* 0x5b78: push changed config fields to hw */
        u8 *req = *(u8 **)a3p;
        /* channel: if the code changed, look it up and program it */
        if (req[17] != g_wlanChanCfg[*(u32 *)((u8 *)ctx + 0xAC)].code) {
            u32 i;
            for (i = 0; i < 13; i++) {
                if (g_wlanChanCfg[i].code == req[17]) {
                    u32 v = g_wlanChanCfg[i].val;
                    ret = wlanHwDispatch(ctx->hwDev, 259, &v);
                    if (ret == 0)
                        *(u32 *)((u8 *)ctx + 0xAC) = v;
                    break;
                }
            }
        }
        /* rate: scale the requested rate by the hw's divisor and program it */
        if (req[16] != *((u8 *)ctx + 0xB3)) {
            u8 sp[4];
            u32 div;
            sp[0] = 0;
            wlanHwDispatch(ctx->hwDev, 262, sp);
            div = 256u / sp[0];
            sp[1] = (u8)(req[16] / div);
            ret = wlanHwDispatch(ctx->hwDev, 261, sp);
            if (ret == 0) {
                *((u8 *)ctx + 0xB2) = sp[1];
                *((u8 *)ctx + 0xB3) = req[16];
            }
        }
        /* three scalar config fields, each via a type-257 descriptor write */
        if (*(u32 *)(req + 4) != (u32)*(u16 *)((u8 *)ctx + 0xCA)) {
            u8 vbuf[4];
            struct { u32 tag; u32 len; void *buf; } d;
            d.tag = 0x02010101; d.len = 2; d.buf = vbuf;
            vbuf[0] = req[4];
            ret = wlanHwDispatch(ctx->hwDev, 257, &d);
            if (ret == 0)
                *(u16 *)((u8 *)ctx + 0xCA) = *(u16 *)(req + 4);
        }
        if (*(u32 *)(req + 8) != (u32)*(u16 *)((u8 *)ctx + 0xC8)) {
            u8 vbuf[4];
            struct { u32 tag; u32 len; void *buf; } d;
            d.tag = 0x02010104; d.len = 2; d.buf = vbuf;
            vbuf[0] = req[8];
            ret = wlanHwDispatch(ctx->hwDev, 257, &d);
            if (ret == 0)
                *(u16 *)((u8 *)ctx + 0xC8) = *(u16 *)(req + 8);
        }
        if (*(u32 *)(req + 12) != (u32)*((u8 *)ctx + 0xCC)) {
            u8 vbuf[4];
            struct { u32 tag; u32 len; void *buf; } d;
            d.tag = 0x02010102; d.len = 1; d.buf = vbuf;
            vbuf[0] = req[12];
            ret = wlanHwDispatch(ctx->hwDev, 257, &d);
            if (ret == 0)
                *((u8 *)ctx + 0xCC) = req[12];
        }
        *(u16 *)((u8 *)ctx + 0xCE) = *(u16 *)(req + 18);
        *(u16 *)((u8 *)ctx + 0xD0) = *(u16 *)(req + 20);
        *(u16 *)((u8 *)ctx + 0xD2) = *(u16 *)(req + 22);
        goto l533c;
    }

    if (cmd == 259) {               /* 0x5d7c: report current config into the struct */
        u8 *req = *(u8 **)a3p;
        *(u32 *)(req + 16) = 0;
        *(u32 *)(req + 20) = 0;
        *(u32 *)(req + 12) = 0;
        *(u32 *)(req + 0)  = 1500;
        *(u32 *)(req + 4)  = *(u16 *)((u8 *)ctx + 0xCA);
        *(u32 *)(req + 8)  = *(u16 *)((u8 *)ctx + 0xC8);
        *(u32 *)(req + 12) = *((u8 *)ctx + 0xCC);
        req[16] = *((u8 *)ctx + 0xB3);
        req[17] = g_wlanChanCfg[*(u32 *)((u8 *)ctx + 0xAC)].code;
        *(u16 *)(req + 18) = *(u16 *)((u8 *)ctx + 0xCE);
        *(u16 *)(req + 20) = *(u16 *)((u8 *)ctx + 0xD0);
        *(u16 *)(req + 22) = *(u16 *)((u8 *)ctx + 0xD2);
        goto leave;
    }

    if (cmd == 265) {               /* 0x607c: probe hw capability 260 */
        u32 v;
        ret = wlanHwDispatch(ctx->hwDev, 260, &v);
        if (ret == 0)
            *(u32 *)a2p = 6;
        else
            *(u32 *)a2p = v;
        goto l533c;
    }

    if (cmd == 769) {               /* 0x6734: stop the running scan/operation */
        void *hw = ctx->hwDev;
        u8  sp208[4];
        u16 sp370 = 1;
        u32 sp596 = 0;
        u16 sil;

        wlanHwDispatch(hw, 773, &sp370);
        {
            u32 d  = *(u32 *)((u8 *)hw + 0x564);
            u32 ms = (d * 10u < 500u) ? d * 10u : 500u;
            sceKernelDelayThread(ms * 1000u);
        }
        ret = wlanHwDispatch(hw, 770, 0);
        if (ret != 0) {
            sub_724c(ctx, 0);
            ret = (s32)0x80410d15;
        } else if (*(u32 *)((u8 *)hw + 0x570) != 0) {
            sp208[1] = *((u8 *)ctx + 0xB2);
            wlanHwDispatch(hw, 261, sp208);
        }
        /* drain and free the queued frame list */
        if (*(u32 *)((u8 *)hw + 0x55c) != 0) {
            s32 n = *(s16 *)((u8 *)hw + 0x54a);
            if (n > 0) {
                void **arr = *(void ***)((u8 *)hw + 0x55c);
                s32 i = 0;
                do {
                    sub_3560(ctx, arr[i]);
                    i++;
                } while (i < (s32)*(s16 *)((u8 *)hw + 0x54a));
            }
            sub_8bd4(ctx);
            *(u32 *)((u8 *)hw + 0x55c) = 0;
        }
        if (*(u32 *)((u8 *)hw + 0x560) != 0) {
            sub_3560(ctx, *(void **)((u8 *)hw + 0x560));
            *(u32 *)((u8 *)hw + 0x560) = 0;
        }
        ctx->flags &= ~0x800u;
        sil = *(u16 *)((u8 *)hw + 0x7C);
        if (sil == 0x1b11 || sil == 0x1b18)
            wlanHwDispatch((void *)*(u32 *)((u8 *)ctx + 0xC0), 1540, &sp596);
        {
            s32 r8 = wlanHwDispatch(hw, 8, 0);
            if (r8 != 0) {
                /* map the hw error; -301 for the "already stopped" code */
                (void)((r8 == (s32)0x80410d11) ? -301 : -1);
                sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
                ctx->flags &= ~8u;
                sub_33dc(ctx, 0);
            } else {
                ctx->flags &= ~8u;
                sub_33dc(ctx, 0);
                sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
                ctx->flags &= ~8u;
                sub_33dc(ctx, 0);
            }
        }
        if (*(u32 *)((u8 *)hw + 0xDC) != 0)
            ((void (*)(void *, s32))*(void **)((u8 *)hw + 0xDC))(hw, 1);
        ctx->flags &= ~0x100u;
        goto l533c;
    }

    if (cmd == 768) {               /* 0x693c: build and submit a join/associate request */
        u8   *p  = *(u8 **)a3p;
        void *ie = *(void **)((u8 *)a3p + 4);
        void *hw;
        u8   *b;
        u32   cnt = (p[0x44] < 17) ? p[0x44] : 16;
        s32   b18;
        u32   sp592;

        b  = (u8 *)sub_8b70(ctx, 0xac);
        b18 = sub_8b18((void *)((u8 *)ctx + 0x1b4));
        hw = ctx->hwDev;
        if (b18 != 0) {
            u8 *node;
            while ((node = (u8 *)sub_8ac0((void *)((u8 *)ctx + 0x1b4))) != 0) {
                s32 r = ((s32 (*)(void *, u32, u32))*(void **)((u8 *)hw + 0xc8))
                            (hw, *(u32 *)(node + 16), *(u32 *)(node + 12));
                if (r < 0) {
                    sub_8a6c((void *)((u8 *)ctx + 0x1b4), node);
                    break;
                }
                sub_3560(ctx, (void *)*(u32 *)(node + 16));
            }
        }
        memset(b, 0, 0xac);
        if (*(u32 *)((u8 *)hw + 0xdc) != 0)
            ((void (*)(void *, s32))*(void **)((u8 *)hw + 0xdc))(hw, -2);
        ctx->flags |= 0x100u;
        sub_2afc(ctx);

        /* pack the fixed header from the caller's parameter block */
        b[0] = (p[0x42] != 0) ? 1 : 0;
        b[1] = p[0x43];
        b[2] = (u8)cnt;
        b[3] = p[0x0d];
        b[4] = (p[0x45] != 0) ? 0 : 1;
        b[5] = p[0x46];
        b[6] = p[0x47];
        b[7] = p[0x48];
        *(u32 *)(b + 8)  = *(u16 *)(p + 0x4c);
        *(u32 *)(b + 12) = *(u16 *)(p + 0x4e);
        *(u16 *)(b + 16) = p[0x0c];
        __builtin_memcpy(b + 18, p + 14, 32);
        __builtin_memcpy(b + 50, p, 4);
        *(u16 *)(b + 54) = *(u16 *)(p + 4);
        *(u16 *)(b + 56) = *(u16 *)(p + 0x2e);
        *(void **)(b + 60) = (void *)(p + 0x30);
        *(u16 *)(b + 64) = *(u16 *)(p + 0x4a);
        {
            u32 lim = *(u16 *)(p + 0x40);
            if (lim >= 257) lim = 256;
            *(u16 *)(b + 66) = (u16)(lim + 24);
        }
        __builtin_memcpy(b + 68, p + 6, 4);
        *(u16 *)(b + 72) = *(u16 *)(p + 0x0a);
        memcpy(b + 74, ie, cnt * 6);

        {
            u32 tmo = cnt * 3000000u;
            if (tmo < 10000000u) tmo = 10000000u;
            sp592 = tmo;
        }
        wlanHwDispatch(hw, 1281, &sp592);
        ret = wlanHwDispatch(hw, 769, b);
        if (ret != 0)
            goto c768_error;

        ctx->flags |= 0x800u;
        if (*(u16 *)((u8 *)hw + 0x568) != 0) {
            if (wlanHwDispatch(hw, 774, (void *)((u8 *)hw + 0x568)) < 0)
                goto c768_abort;
        }
        if (*(u16 *)((u8 *)hw + 0x56a) != 0) {
            if (wlanHwDispatch(hw, 775, (void *)((u8 *)hw + 0x56a)) < 0)
                goto c768_abort;
        }
        if (*(u16 *)((u8 *)hw + 0x56c) != 0) {
            u16 bcn = (u16)(sp592 / ((u32)*(u16 *)(p + 0x4e) * 1000u));
            if (wlanHwDispatch(hw, 776, &bcn) < 0)
                goto c768_abort;
        }
        *(u32 *)((u8 *)hw + 0x564) =
            (u32)*(u16 *)(p + 0x4c) + (u32)*(u16 *)(p + 0x4e);
        goto c768_finish;

    c768_abort:
        wlanHwDispatch(hw, 770, 0);
        ret = (s32)0x80410d0d;
    c768_error:
        if (*(u32 *)((u8 *)hw + 0xdc) != 0)
            ((void (*)(void *, s32))*(void **)((u8 *)hw + 0xdc))(hw, 1);
        ctx->flags &= ~0x100u;
        if (*(u32 *)((u8 *)hw + 0x55c) != 0) {
            s32 n = *(s16 *)((u8 *)hw + 0x54a);
            if (n > 0) {
                void **arr = *(void ***)((u8 *)hw + 0x55c);
                s32 i = 0;
                do {
                    sub_3560(ctx, arr[i]);
                    i++;
                } while (i < (s32)*(s16 *)((u8 *)hw + 0x54a));
            }
            sub_8bd4(ctx);
            *(u32 *)((u8 *)hw + 0x55c) = 0;
        }
        if (*(u32 *)((u8 *)hw + 0x560) != 0) {
            sub_3560(ctx, *(void **)((u8 *)hw + 0x560));
            *(u32 *)((u8 *)hw + 0x560) = 0;
        }
    c768_finish:
        wlanHwDispatch(hw, 1281, 0);
        sub_8bd4(ctx);
        goto l533c;
    }

    if (cmd == 1024) {              /* 0x6fc8: power down the radio (unrolled 3x) */
        void *hw = ctx->hwDev;
        u16 sil;
        s32 r8;
        u32 b0 = 0, b1 = 0, b2 = 0;

        sil = *(u16 *)((u8 *)hw + 0x7C);
        if (sil == 0x1b11 || sil == 0x1b18)
            wlanHwDispatch(hw, 1540, &b0);
        r8 = wlanHwDispatch(hw, 8, 0);
        if (r8 != 0) {
            (void)((r8 == (s32)0x80410d11) ? -301 : -1);
        } else {
            ctx->flags &= ~8u;
            sub_33dc(ctx, 0);
        }

        sil = *(u16 *)((u8 *)hw + 0x7C);
        if (sil == 0x1b11 || sil == 0x1b18)
            wlanHwDispatch(hw, 1540, &b1);
        r8 = wlanHwDispatch(hw, 8, 0);
        if (r8 != 0) {
            (void)((r8 == (s32)0x80410d11) ? -301 : -1);
        } else {
            ctx->flags &= ~8u;
            sub_33dc(ctx, 0);
        }

        sil = *(u16 *)((u8 *)hw + 0x7C);
        if (sil == 0x1b11 || sil == 0x1b18)
            wlanHwDispatch(hw, 1540, &b2);
        r8 = wlanHwDispatch(hw, 8, 0);
        if (r8 != 0) {
            (void)((r8 == (s32)0x80410d11) ? -301 : -1);
        } else {
            ctx->flags &= ~8u;
            sub_33dc(ctx, 0);
        }
        goto leave;
    }

    if (cmd == 1281) {              /* 0x6d64: program the packet filter / power mode */
        void *hw = ctx->hwDev;
        u8  sp496[36];              /* [0] = mode, [1..32] = copied parameter block */
        u16 sp612;
        u8  mode;

        if (*((u8 *)ctx + 0x96) != 0) {
            u8 f = *((u8 *)ctx + 0x97);
            mode = (f & 4) ? 1 : 2;
        } else if (*((u8 *)ctx + 0x90) != 0) {
            u8 f = *((u8 *)ctx + 0x91);
            mode = (f & 4) ? 1 : 2;
        } else {
            u32 d = *(u32 *)((u8 *)ctx + 0xd8);
            if (d == 2)      mode = 1;
            else if (d == 4) mode = 2;
            else             mode = 0;
        }
        sp496[0] = mode;
        __builtin_memcpy(sp496 + 1, (u8 *)a2p + 16, 32);
        wlanHwDispatch(hw, 1038, sp496);
        if ((ctx->flags & 0x8040u) != 0x8040u)
            goto leave;
        sp612 = 1;
        wlanHwDispatch(hw, 12, &sp612);
        ctx->flags &= ~0x8000u;
        sub_3448(ctx);
        goto l533c;
    }

    if (cmd == 1280) {              /* 0x6ea8: flush the queue and program the filter */
        void *hw;
        u8  sp448[36];
        s32 b18;
        u8  mode;
        u32 d;

        b18 = sub_8b18((void *)((u8 *)ctx + 0x1b4));
        hw = ctx->hwDev;
        if (b18 != 0) {
            u8 *node;
            while ((node = (u8 *)sub_8ac0((void *)((u8 *)ctx + 0x1b4))) != 0) {
                s32 r = ((s32 (*)(void *, u32, u32))*(void **)((u8 *)hw + 0xc8))
                            (hw, *(u32 *)(node + 16), *(u32 *)(node + 12));
                if (r < 0) {
                    sub_8a6c((void *)((u8 *)ctx + 0x1b4), node);
                    break;
                }
                sub_3560(ctx, (void *)*(u32 *)(node + 16));
            }
            ctx->flags &= ~0x100u;
        }
        d = *(u32 *)((u8 *)ctx + 0xd8);
        if (d == 2)      mode = 1;
        else if (d == 4) mode = 2;
        else             mode = 0;
        sp448[0] = mode;
        __builtin_memcpy(sp448 + 1, (u8 *)a2p + 16, 32);
        wlanHwDispatch(hw, 1036, sp448);
        goto leave;
    }

    goto leave;     /* cmd 0 and every unhandled command */

    /* ===== shared cmd4 (and cmd3 via l533c) cleanup / leave tails ===== */
l5398:  /* cmd4, ctx[0xC4]==1: issue a deauth (hw 4), optional hw 12 first */
    {
        void *hw = ctx->hwDev;
        u8 *db;
        s32 r4;
        s32 deauthState;
        if (ctx->flags & 0x40) {
            u16 w = (u16)ctx->flags;
            wlanHwDispatch(hw, 12, &w);
        }
        db = (u8 *)sub_8b70(ctx, 8);
        *(u16 *)(db + 0) = 0; *(u16 *)(db + 2) = 0;
        *(u16 *)(db + 4) = 0; *(u16 *)(db + 6) = 0;
        __builtin_memcpy(db + 0, (u8 *)ctx + 12, 4);
        *(u16 *)(db + 4) = *(u16 *)((u8 *)ctx + 16);
        *(u16 *)(db + 6) = (u16)(*(u32 *)((u8 *)ctx + 0xC4));
        ctx->flags |= 4;
        r4 = wlanHwDispatch(ctx->hwDev, 4, db);
        if (r4 == 0) {
            u32 f = ctx->flags;
            f &= ~1u;
            sub_33dc(ctx, 0);
            ctx->flags = f;
            ret = (s32)(*(u32 *)((u8 *)ctx + 0xC4));
            deauthState = ret;
        } else {
            *(s32 *)((u8 *)a2p + 16) =
                (r4 == (s32)0x80410d11) ? -301 : -1;
            ret = (s32)0x80410d0a;
            deauthState = ret;
        }
        /* l5428: drop the "associated" flag, free the deauth buffer */
        {
            u32 g = ctx->flags;
            g &= ~4u;
            sub_34d4(ctx);
            ctx->flags = g;
        }
        sub_8bd4(ctx);
        if (deauthState != 0)
            goto l52f8;
        /* l5450: s0==0 path -- build and send an (re)associate frame (hw 11) */
        {
            u8 *rb = (u8 *)sub_8b70(ctx, 8);
            *(u16 *)(rb + 0) = 0; *(u16 *)(rb + 2) = 0;
            *(u16 *)(rb + 4) = 0; *(u16 *)(rb + 6) = 0;
            __builtin_memcpy(rb + 0, (u8 *)ctx + 12, 4);
            rb[4] = *((u8 *)ctx + 16);
            rb[5] = *((u8 *)ctx + 17);
            *(u16 *)(rb + 6) = 3;
            wlanHwDispatch(ctx->hwDev, 11, rb);
            ret = sub_8bd4(ctx);
            if (ret < 0)
                goto l52f8;
            /* l54bc: reset descriptor state (same shape as l5738) */
            {
                u32 st = *(u32 *)((u8 *)ctx + 0xD4);
                if (st == 1) {
                    u8 tmp[160];
                    u8 *p;
                    s32 i;
                    __builtin_memset(tmp, 0, 160);
                    sub_4f7c(ctx, tmp);
                    *(u32 *)((u8 *)ctx + 0xE0) = 0;
                    *(u32 *)((u8 *)ctx + 0xC0) &= ~8u;
                    p = (u8 *)ctx + 0xE4;
                    for (i = 3; i >= 0; i--) {
                        *(u32 *)(p + 0) = 0; *(u32 *)(p + 4) = 0;
                        *(u32 *)(p + 8) = 0; *(u32 *)(p + 12) = 0;
                        *(u32 *)(p + 16) = 0;
                        p += 20;
                    }
                    *(u32 *)((u8 *)ctx + 0xD4) = 0;
                } else if (st == 3) {
                    u32 z = 0;
                    wlanHwDispatch(ctx->hwDev, 1027, &z);
                    *(u32 *)((u8 *)ctx + 0xD4) = 0;
                } else {
                    *(u32 *)((u8 *)ctx + 0xD4) = 0;
                }
            }
        }
        /* l52f0: join after the reassoc build / descriptor reset */
        if (ret != 0)
            goto l52f8;
        goto l5300;
    }
l52f8:
    sub_724c(ctx, 0);
    goto l5300;
l52e4:
    sub_4f50(ctx, *(u32 *)((u8 *)ctx + 0xC0));
    if (ret != 0)
        sub_724c(ctx, 0);
    /* fall through */
l5300:
    sub_2afc(ctx);
    __builtin_memset((u8 *)ctx + 8, 0, 152);
    sub_36a8(ctx);
    *(u16 *)((u8 *)ctx + 0x15C) = 0;
    sub_34d4(ctx);
    *(u16 *)((u8 *)ctx + 0x15E) = 0;
    ctx->flags &= ~0x400u;
    /* fall through to l533c */
l533c:
    if (ret >= 0)
        goto leave;
l5344:
    dcmd = 4;
    darg = ret;
    goto leave;

leave:
    intr = sceKernelCpuSuspendIntr();
    if (*(u32 *)((u8 *)ctx + 0x188) != 0)
        sceNetIfhandle_driver_F94BAF52((void *)((u8 *)ctx + 0x188), dcmd, darg);
    sceKernelCpuResumeIntr(intr);
    wlanUnlock(ctx);
    return ret;
}

/* 0x724c: set the chip's operating mode. Allocates a 4-byte command buffer,
 * maps the requested mode to the chip's code (0->1, 1->3, 2->2, 3->4, other
 * ->2), and issues hardware-dispatch command 514. When the context's "power
 * notify" flag (bit 7) is set it pokes scePower and the activity LED and clears
 * the flag. For mode 0 (power down) it also trims the context flags to the
 * 0x6000 mask and, if the dispatch succeeded, runs the chip bring-up path
 * (hwDev+192 callback, then sub_3c70 and sub_1284), marking the context ready
 * (bit 9) on success. Wakes the pool waiter (sub_8bd4) and returns the dispatch
 * result. */
static __attribute__((noipa)) s32 sub_724c(void *ctxp, s32 mode)
{
    u8 *ctx = (u8 *)ctxp;
    u32 *buf = (u32 *)wlanAllocateBuf((WlanContext *)ctx, 4);
    s32 ret;
    s32 code;

    *buf = 0;
    switch (mode) {
    case 0:  code = 1; break;
    case 1:  code = 3; break;
    case 2:  code = 2; break;
    case 3:  code = 4; break;
    default: code = 2; break;
    }
    *buf = code;
    ret = wlanHwDispatch(*(void **)(ctx + 388), 514, buf);

    if (*(u32 *)ctx & 0x80) {
        scePower_driver_8C6BEFD9();
        sceLed_driver_EA24BE03(1, 0, 0);
        *(u32 *)ctx &= ~(1u << 7);
    }

    if (mode == 0) {
        *(u32 *)ctx &= 0x6000;
        if (ret == 0) {
            u8 *hw = *(u8 **)(ctx + 388);
            s32 (*bringup)(void *) = *(s32 (**)(void *))(hw + 192);
            if (bringup(hw) >= 0 && sub_3c70(ctx) >= 0 && sub_1284(ctx) >= 0)
                *(u32 *)ctx |= 0x200;
        }
    }

    sub_8bd4(ctx);
    return ret;
}

/* 0x40b0: create, run and reap the one-shot "SceWlanChipInit" worker thread.
 * After a chip reinit step (wlanHwReinit at 0x91a8) it spawns the thread (entry sub_4ebc,
 * priority 16 when the context requests fast init else 120, 3 KiB stack) with
 * interrupts masked, passes the context as the thread argument, then waits for
 * it to finish. If the wait reports the thread was terminated (0x800201ac) it
 * tells the hardware to abort (dispatch 0x80000002). The thread is always
 * deleted and its handle (ctx+364) cleared; a thread exit status of 1 retries
 * the whole sequence. Returns the thread's exit status, or -1 on setup error. */
static __attribute__((noipa)) s32 sub_40b0(void *ctxp)
{
    void *arg = ctxp;
    u8 *ctx = (u8 *)ctxp;
    u8 *hw = *(u8 **)(ctx + 388);
    s32 status;

    for (;;) {
        s32 intr, tid;

        if (wlanHwReinit(hw) < 0)
            return -1;
        intr = sceKernelCpuSuspendIntr();
        tid = sceKernelCreateThread("SceWlanChipInit", sub_4ebc,
                                    (*(u32 *)ctx & 0x2000) ? 16 : 120,
                                    3072, 0x100001, NULL);
        *(s32 *)(ctx + 364) = tid;
        sceKernelCpuResumeIntr(intr);
        if (sceKernelStartThread(tid, 4, &arg) != 0)
            return -1;
        status = sceKernelWaitThreadEnd(tid, NULL);
        if (status == (s32)0x800201ac)
            wlanHwDispatch(hw, 0x80000002, NULL);
        sceKernelDeleteThread(tid);
        *(s32 *)(ctx + 364) = 0;
        if (status != 1)
            return status;
    }
}

/* 0x4ebc: "SceWlanChipInit" thread entry. Fetches the context from its argument
 * block, runs the chip bring-up callback (hwDev+192), and on success reads the
 * chip capability block (hardware-dispatch command 513, same as sub_3c70:
 * ctx+184/+188/+176) and runs sub_1284. Exits the thread with status 1 if the
 * callback or sub_1284 failed, 0 otherwise. */
static __attribute__((noipa)) s32 sub_4ebc(SceSize args, void *argp)
{
    u8 *ctx = *(u8 **)argp;
    u8 *hw = *(u8 **)(ctx + 388);
    s32 (*bringup)(void *) = *(s32 (**)(void *))(hw + 192);
    s32 status;

    (void)args;
    if (bringup(hw) >= 0) {
        u32 buf[5] = { 0 };

        wlanHwDispatch(*(void **)(ctx + 388), 513, buf);
        __builtin_memcpy(ctx + 184, (u8 *)buf + 6, 4);
        *(s16 *)(ctx + 188) = *(s16 *)((u8 *)buf + 10);
        *(u16 *)(ctx + 176) = (u16)sub_4548();
        status = (sub_1284(ctx) < 0);
    } else {
        status = 1;
    }
    sceKernelExitThread(status);
    return 0;
}

/* 0x3d34: test whether channel "chan" is permitted in the regulatory domain
 * named by *(u16 *)regInfo. Resolves the domain to a row of the per-domain
 * channel table (same key/channel tables as sub_3cd8/sub_3d10, clamped to row
 * 5) and scans the row's 14 slots; returns 1 if the channel is listed, else 0.
 * (-fmerge-constants folds these tables onto the copies in sub_3cd8/sub_3d10,
 * matching the single shared copy in retail.) */
static __attribute__((noipa)) s32 sub_3d34(const void *regInfo, s32 chan)
{
    static const u16 keys[6] = { 16, 32, 48, 49, 50, 64 };
    static const u8 chans[6][14] = {
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11,  0,  0,  0 },
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11,  0,  0,  0 },
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13,  0 },
        { 10, 11,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0 },
        { 10, 11, 12, 13,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0 },
        {  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14 },
    };
    u16 dom = *(const u16 *)regInfo;
    s32 col;

    for (col = 0; col < 14; col++) {
        s32 k;
        for (k = 0; k < 6; k++) {
            if (keys[k] == dom)
                break;
        }
        if (chans[k < 5 ? k : 5][col] == chan)
            break;
    }
    return col < 14;
}

/* 0x3e8: reset the packet-handling state of a context. When the context is
 * still running (flags bit 0 or 3 set) it first drains the active path:
 * sub_2afc, zero the 152-byte scratch block at +8, cancel the retry alarm and
 * clear the "started" flags, then sub_33dc. When bit 11 (busy) is set it hands
 * every outstanding buffer recorded in the chip's in-flight table (hw+1372,
 * hw+1354 entries) and the single slot at hw+1376 back to the free list (by the
 * same base/stride slot lookup used elsewhere), wakes the pool waiter (sub_8bd4),
 * clears the busy/arm flags, and notifies the chip via the hw+220 callback.
 * Finally it zeroes the four 20-byte descriptor slots at +228. */
static __attribute__((noipa)) s32 sub_3e8(void *ctxp)
{
    u8 *ctx = (u8 *)ctxp;
    u8 *hw;
    u8 *a;
    s32 i;
    s32 intr;

    if (*(u32 *)ctx & 0x9) {
        SceUID alarm;
        sub_2afc(ctx);
        memset(ctx + 8, 0, 152);
        alarm = *(SceUID *)(ctx + 476);
        if (alarm != 0) {
            sceKernelCancelAlarm(alarm);
            *(u32 *)(ctx + 476) = 0;
            *(u32 *)(ctx + 480) = 0;
        }
        *(s16 *)(ctx + 348) = 0;
        *(s16 *)(ctx + 350) = 0;
        *(u32 *)ctx &= ~0x9u;
        sub_33dc((WlanContext *)ctx, 0);
    }

    if (*(u32 *)ctx & 0x800) {
        hw = *(u8 **)(ctx + 388);
        for (i = 0; i < *(s16 *)(hw + 1354); i++) {
            u8 *p = *(u8 **)(*(u8 **)(hw + 1372) + i * 4);
            intr = sceKernelCpuSuspendIntr();
            {
                u32 first = *(u32 *)(ctx + 312);
                u8 *base = *(u8 **)(ctx + 316);
                s32 stride = *(s32 *)(ctx + 308);
                s32 idx = (s32)(p - (base + first * 20)) / stride;
                u8 *slot = base + idx * 20;
                if (*(u8 **)(slot + 16) == p) {
                    *(u8 **)(ctx + 320) = slot;
                    *(u32 *)slot = 0;
                }
            }
            sceKernelCpuResumeIntr(intr);
        }
        sub_8bd4(ctx);
        {
            u8 *s0 = *(u8 **)(hw + 1376);
            if (s0 != (u8 *)0) {
                intr = sceKernelCpuSuspendIntr();
                {
                    u32 first = *(u32 *)(ctx + 312);
                    u8 *base = *(u8 **)(ctx + 316);
                    s32 stride = *(s32 *)(ctx + 308);
                    s32 idx = (s32)(s0 - (base + first * 20)) / stride;
                    u8 *slot = base + idx * 20;
                    if (*(u8 **)(slot + 16) == s0) {
                        *(u8 **)(ctx + 320) = slot;
                        *(u32 *)slot = 0;
                    }
                }
                sceKernelCpuResumeIntr(intr);
                *(u32 *)(hw + 1376) = 0;
            }
        }
        {
            void (*cb)(void *, s32) = *(void (**)(void *, s32))(hw + 220);
            *(u32 *)ctx &= ~(1u << 11);
            if (cb != 0)
                cb(hw, 1);
            *(u32 *)ctx &= ~(1u << 8);
        }
    }

    *(u32 *)(ctx + 224) = 0;
    a = ctx;
    for (i = 3; i >= 0; i--) {
        *(u32 *)(a + 228) = 0;
        *(u32 *)(a + 232) = 0;
        *(u32 *)(a + 236) = 0;
        *(u32 *)(a + 240) = 0;
        *(u32 *)(a + 244) = 0;
        a += 20;
    }
    return 0;
}

/* 0x4398: wrap a raw frame (src/len) into a sceNetIfhandle packet and hand it to
 * the interface. Skips when the context is torn down (*iface==0) or the handle
 * lacks the up+ready flags (0x200 and 0x9). Allocates a 256-byte packet header,
 * reserves a 2-byte link-layer header (0 for 802.1X frames, EtherType 0x88/0xc8),
 * and copies the payload into the packet's inline 208-byte buffer when it fits or
 * into a freshly allocated 2048-byte external buffer otherwise (the packet is
 * freed if that buffer cannot be obtained). v32/v34 tag the packet at +32/+34. */
static __attribute__((noipa)) void sub_4398(void *iface, void *src, u32 len, s16 v32, s16 v34)
{
    u8 *sb = (u8 *)src;
    u8 *ifc;
    u32 fl;
    u8 *pkt;
    u8 *dp;
    s32 hdr;

    if (*(u32 *)iface == 0)
        return;
    ifc = (u8 *)sceNetIfhandle_driver_D5AD6DEA(iface);
    fl = *(u32 *)ifc;
    if ((fl & 0x200) == 0)
        return;
    if ((fl & 0x9) == 0)
        return;
    pkt = (u8 *)sceNetIfhandle_driver_15CFE3C0(256);
    if (pkt == (u8 *)0)
        return;
    hdr = 2;
    *(void **)(pkt + 8) = pkt + 48;
    *(u16 *)(pkt + 16) = 1;
    *(u32 *)(pkt + 0) = 0;
    *(u32 *)(pkt + 4) = 0;
    *(u16 *)(pkt + 18) = 2;
    if ((s32)pkt < 0)
        return;
    *(u32 *)(pkt + 28) = 0;
    *(u32 *)(pkt + 24) = len;
    if (len >= 14 && sb[12] == 0x88 && sb[13] == 0xc8)
        hdr = 0;

    if ((u32)(208 - hdr) < len) {
        u8 *ext = (u8 *)sceNetIfhandle_driver_15CFE3C0(2048);
        if (ext == (u8 *)0)
            ext = (u8 *)sceNetIfhandle_driver_15CFE3C0(2048);
        *(void **)(pkt + 48) = ext;
        if (ext != (u8 *)0) {
            *(void **)(pkt + 8) = ext;
            *(u16 *)(pkt + 18) |= 9;
            *(u32 *)(pkt + 60) = 2048;
            *(u32 *)(pkt + 52) = 0;
            *(u32 *)(pkt + 56) = 0;
            *(void **)(pkt + 72) = pkt;
            *(void **)(pkt + 68) = pkt;
        }
        if ((*(u16 *)(pkt + 18) & 1) == 0) {
            sceNetIfhandle_driver_F8825DC4(pkt);
            return;
        }
    }

    dp = *(u8 **)(pkt + 8);
    *(u32 *)(pkt + 12) = len;
    dp += hdr;
    if ((s32)dp < 0)
        return;
    *(u8 **)(pkt + 8) = dp;
    __builtin_memcpy(dp, sb, len);
    *(u16 *)(pkt + 32) = v32;
    sceNetIfhandle_driver_C28F6FF2(iface, pkt);
    *(u16 *)(pkt + 34) = v34;
}

/* 0x3c70: read the chip's capability/MAC block via hardware-dispatch command
 * 513 into a zeroed 20-byte request buffer, then extract three fields from the
 * response: an unaligned 4-byte word at buf+6 stored to ctx+184, a halfword at
 * buf+10 stored to ctx+188, and the IdStorage-derived region code (sub_4548) to
 * ctx+176. Returns 0. */
static __attribute__((noipa)) s32 sub_3c70(void *ctxp)
{
    u8 *ctx = (u8 *)ctxp;
    u32 buf[5] = { 0 };

    wlanHwDispatch(*(void **)(ctx + 388), 513, buf);
    __builtin_memcpy(ctx + 184, (u8 *)buf + 6, 4);
    *(s16 *)(ctx + 188) = *(s16 *)((u8 *)buf + 10);
    *(u16 *)(ctx + 176) = (u16)sub_4548();
    return 0;
}

/* 0x7164: build and queue a two-part command descriptor for hardware-dispatch
 * command 257. A 12-byte header (magic 0x0101010a at +0, 1 at +4, linked body
 * at +8) carries a 1-byte body whose value encodes the mode: 1->1, 0->2, 2->3,
 * anything else->2 (and the mode is forced to 0). On a successful dispatch the
 * (possibly normalized) mode is stored at ctx+196; otherwise -1 is returned.
 * Afterwards the packet-pool worker is poked twice. The buffer arguments set
 * before each sub_8bd4 call are dead (sub_8bd4 reads only the context). */
static __attribute__((noipa)) s32 sub_7164(void *ctx, s32 mode)
{
    WlanContext *c = (WlanContext *)ctx;
    u8 *cb = (u8 *)ctx;
    s32 ret = 0;
    u8 *hdr = wlanAllocateBuf(c, 12);
    u8 *body = wlanAllocateBuf(c, 1);
    u8 type;

    *(u32 *)(hdr + 0) = 0x0101010a;
    *(u32 *)(hdr + 4) = 1;
    *(void **)(hdr + 8) = body;

    if (mode == 1)
        type = 1;
    else if (mode == 0)
        type = 2;
    else if (mode == 2)
        type = 3;
    else {
        type = 2;
        mode = 0;
    }
    body[0] = type;

    if (wlanHwDispatch(c->hwDev, 257, hdr) == 0)
        *(s32 *)(cb + 196) = mode;
    else
        ret = -1;

    sub_8bd4(c);
    sub_8bd4(c);
    return ret;
}

/* 0x4f50: dispatch hardware command 9 with a single 9-bit argument (arg & 0x1ff
 * placed in the request buffer's first word). Returns wlanHwDispatch's result. */
static __attribute__((noipa)) s32 sub_4f50(void *ctx, u32 arg)
{
    u32 buf[8];

    buf[0] = arg & 0x1ff;
    return wlanHwDispatch(*(void **)((u8 *)ctx + 388), 9, buf);
}

/* 0x34d4: cancel the pending alarm recorded at obj+476 (if any) and clear both
 * the alarm handle (obj+476) and its companion word (obj+480). */
static __attribute__((noipa)) void sub_34d4(void *obj)
{
    u8 *o = (u8 *)obj;
    SceUID alarm = *(SceUID *)(o + 476);

    if (alarm != 0) {
        sceKernelCancelAlarm(alarm);
        *(u32 *)(o + 480) = 0;
        *(u32 *)(o + 476) = 0;
    }
}

/* 0x36a8: flush the doubly-linked list whose sentinel pointer is at obj+344.
 * Walks from sentinel->next (node+4) back to the sentinel, clearing each node's
 * u16[0] and u16[2], then sets bit 1 in the sentinel's own u16[0]. */
static __attribute__((noipa)) void sub_36a8(void *obj)
{
    u8 *sentinel = *(u8 **)((u8 *)obj + 344);
    u8 *node = *(u8 **)(sentinel + 4);

    while (node != sentinel) {
        *(u16 *)(node + 0) = 0;
        *(u16 *)(node + 2) = 0;
        node = *(u8 **)(node + 4);
    }
    *(u16 *)(sentinel + 0) = (u16)(*(u16 *)(sentinel + 0) | 2);
}

/* 0x3560: locate the 20-byte array slot that the buffer pointer arg belongs to
 * and, if that slot's owner field (slot+16) matches arg, record the slot at
 * obj+320 and clear its first word. The array base is at obj+316, the count of
 * leading reserved slots at obj+312, and the element stride (divisor) at
 * obj+308. Runs under a CPU interrupt lock. */
static __attribute__((noipa)) void sub_3560(void *obj, void *arg)
{
    u8 *o = (u8 *)obj;
    s32 intr = sceKernelCpuSuspendIntr();
    u32 first = *(u32 *)(o + 312);
    u8 *base = *(u8 **)(o + 316);
    s32 stride = *(s32 *)(o + 308);
    s32 idx = (s32)((u8 *)arg - (base + first * 20)) / stride;
    u8 *slot = base + idx * 20;

    if (*(void **)(slot + 16) == arg) {
        *(u8 **)(o + 320) = slot;
        *(u32 *)slot = 0;
    }
    sceKernelCpuResumeIntr(intr);
}

/* 0x2afc: drain both of the context's buffer lists (ctx+436 and ctx+444). Each
 * node is popped (sub_8ac0, itself interrupt-locked), then under a second
 * interrupt lock recorded at ctx+320 and its first word cleared. */
static __attribute__((noipa)) void sub_2afc(void *ctx)
{
    u8 *c = (u8 *)ctx;
    void *n;

    while ((n = sub_8ac0(c + 436)) != NULL) {
        s32 intr = sceKernelCpuSuspendIntr();
        *(void **)(c + 320) = n;
        sceKernelCpuResumeIntr(intr);
        *(u32 *)n = 0;
    }
    while ((n = sub_8ac0(c + 444)) != NULL) {
        s32 intr = sceKernelCpuSuspendIntr();
        *(void **)(c + 320) = n;
        sceKernelCpuResumeIntr(intr);
        *(u32 *)n = 0;
    }
}

/* 0x4548: read the 2-byte region code from ID storage key 0x45 and map it to a
 * channel/config value shifted left by 8: code 2 -> 48, code 3 -> 64, anything
 * else (including a lookup failure) -> 16. */
static __attribute__((noipa)) s32 sub_4548(void)
{
    u16 v;
    s32 a1 = 16;

    if (sceIdStorageLookup(0x45, 0, &v, 2) == 0) {
        s32 code = v & 0xfff;
        if (code == 2)
            a1 = 48;
        else if (code == 3)
            a1 = 64;
    }
    return a1 << 8;
}

/* 0x8b18: non-zero test of the first word of an object (returns 0 or 1). */
static __attribute__((noipa)) s32 sub_8b18(void *p)
{
    return *(u32 *)p != 0;
}

/* 0x8a18: append a node to a singly-linked FIFO under an interrupt lock. The
 * list head is at list+0, the tail at list+4 and each node's link at node+8.
 * An empty list (tail == NULL) also gets its head set. Always returns 0. */
static __attribute__((noipa)) s32 sub_8a18(void *list, void *node)
{
    u8 *l = (u8 *)list;
    s32 intr = sceKernelCpuSuspendIntr();

    *(void **)((u8 *)node + 8) = NULL;
    {
        void *tail = *(void **)(l + 4);
        if (tail != NULL)
            *(void **)((u8 *)tail + 8) = node;
        else
            *(void **)(l + 0) = node;
    }
    *(void **)(l + 4) = node;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0x8a6c: push a node to the front of the singly-linked list under an interrupt
 * lock. node->link (node+8) takes the old head; if the list was empty (tail
 * at list+4 is NULL) the tail is set too; the head (list+0) becomes node. */
static __attribute__((noipa)) s32 sub_8a6c(void *list, void *node)
{
    u8 *l = (u8 *)list;
    s32 intr = sceKernelCpuSuspendIntr();

    *(void **)((u8 *)node + 8) = *(void **)(l + 0);
    if (*(void **)(l + 4) == NULL)
        *(void **)(l + 4) = node;
    *(void **)(l + 0) = node;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* 0x8ac0: pop the head node off the singly-linked list under an interrupt lock.
 * Advances the head to head->link (head+8); if that empties the list, clears the
 * tail; the popped node's link is cleared. Returns the popped node or NULL. */
static __attribute__((noipa)) void *sub_8ac0(void *list)
{
    u8 *l = (u8 *)list;
    s32 intr = sceKernelCpuSuspendIntr();
    void *head = *(void **)(l + 0);

    if (head != NULL) {
        void *next = *(void **)((u8 *)head + 8);

        *(void **)(l + 0) = next;
        if (next == NULL)
            *(void **)(l + 4) = NULL;
        *(void **)((u8 *)head + 8) = NULL;
    }
    sceKernelCpuResumeIntr(intr);
    return head;
}

/* 0xae0c: set controller enable/configuration bits. dev+36 and dev+40 hold
 * pointers to two register words; dev+8 is a flags word. Sets 0x2020 on *r1;
 * 0x10000, 0x20 then 0x400 on *r2; and 0x4 then 0x8 on the flags word. */
static __attribute__((noipa)) void sub_ae0c(void *dev)
{
    u8 *d = (u8 *)dev;
    vu32 *r1 = *(vu32 **)(d + 36);
    vu32 *r2 = *(vu32 **)(d + 40);

    *r1 |= 0x2020;
    *r2 |= 0x10000;
    *(vu32 *)(d + 8) |= 0x4;
    *r2 |= 0x20;
    *(vu32 *)(d + 8) |= 0x8;
    *r2 |= 0x400;
}

/* 0xadb8: Memory Stick interface #1 power-up register sequence (reset, clock
 * select/enable, delay select, bus clock, I/O enable, reset release). */
static __attribute__((noipa)) void sub_adb8(void)
{
    sceSysregMsifResetEnable(1);
    sceSysregMsifClkSelect(1, 0);
    sceSysregMsifDelaySelect(1, 4);
    sceSysregMsifBusClockEnable(1);
    sceSysregMsifClkEnable(1);
    sceSysregMsifIoEnable(1);
    sceSysregMsifResetDisable(1);
}

/* 0xaec8: pulse the WLAN controller reset line (syscon device 4): assert reset,
 * wait 100 us, deassert. Always returns 0. */
static __attribute__((noipa)) s32 sub_aec8(void)
{
    sceSysconResetDevice(4, 1);
    sceKernelDelayThread(100);
    sceSysconResetDevice(4, 0);
    return 0;
}

/* 0x41c8: drain the interface receive queue into the worker's completion list.
 *
 * Runs only while the context is up and associated (flags 0x200 and 0x9 set) and
 * not already draining (0x100 clear); it sets the 0x100 "draining" flag, then
 * repeatedly peeks the next received frame from the embedded interface
 * (ctx+0x188).  Frames missing the accept bit (frame+0x12 & 2) or larger than the
 * 1517-byte MTU are released straight back.  An accepted frame is copied into a
 * fresh ring node (sub_0, the free-node allocator) whose data area (node+0x10,
 * +0x18) receives the payload; the node is appended to the list at ctx+0x1B4.  On
 * the first accepted frame a 36-byte completion message (wlanTryAllocateBuf) is allocated
 * and tagged 0x80000002.  If a node or the message cannot be allocated the node is
 * returned to the free ring under an interrupt lock and the drain stops.  When at
 * least one frame was taken the message is posted to the command mailbox; when
 * none were and the list has pending work, a bare completion message is posted;
 * otherwise the draining flag is cleared.  noipa keeps the worker's call site and
 * the operand-level shape intact. */
static __attribute__((noipa)) void sub_41c8(void *ctx)
{
    void *iface = (u8 *)ctx + 0x188;            /* s4 = ctx+0x188 */
    s32 accepted = 0;                           /* s6 */
    void *msg = NULL;                           /* s5 */
    u32 flags;
    void *frame;                                /* s0 */
    void *node;                                 /* s2 */
    u32 len;                                    /* s1 */

    flags = *(u32 *)ctx;                        /* 0x41f8 */
    if (!(flags & 0x200))                       /* 0x4200 */
        return;
    if (!(flags & 0x9))                         /* 0x420c */
        return;
    if (flags & 0x100)                          /* 0x4218 */
        return;
    *(u32 *)ctx = flags | 0x100;                /* 0x4230: mark draining */

    for (;;) {
        frame = sceNetIfhandle_driver_E2F4F1C9(iface);   /* 0x4234 */
        if (frame == NULL)                               /* 0x4240 */
            goto done;                                   /* -> 0x4310 (no frame) */

        if (!(*(u16 *)((u8 *)frame + 0x12) & 2)) {       /* 0x424c: no accept bit */
            sceNetIfhandle_driver_F56FAC82(frame);       /* 0x426c */
            continue;
        }
        len = *(u32 *)((u8 *)frame + 0x18);              /* 0x4258 */
        if (len >= 1517) {                               /* 0x4260: over MTU */
            sceNetIfhandle_driver_F56FAC82(frame);       /* 0x426c */
            continue;
        }

        node = sub_0(ctx, 1);                            /* 0x427c: take free node */
        if (node == NULL)                                /* 0x428c */
            goto free_frame;                             /* -> 0x4304 */

        if (accepted == 0) {                             /* 0x4294 */
            msg = wlanTryAllocateBuf(ctx, 36);           /* 0x429c */
            if (msg == NULL) {                           /* 0x42a4: no message block */
                s32 intr = sceKernelCpuSuspendIntr();    /* 0x42ec */
                *(void **)((u8 *)ctx + 0x140) = node;    /* 0x42f4: back to free ring */
                *(u32 *)node = 0;                        /* 0x4300 */
                sceKernelCpuResumeIntr(intr);            /* 0x42fc */
                goto free_frame;                         /* -> 0x4304 */
            }
            *(u32 *)((u8 *)msg + 8) = 0x80000002;        /* 0x42ac */
            *(u32 *)((u8 *)msg + 24) = 0;                /* 0x42b0 */
        }

        *(u32 *)((u8 *)node + 12) = len;                 /* 0x42b8 */
        sceNetIfhandle_driver_9A6261EC(frame, 0, len,
                *(u8 **)((u8 *)node + 16) + 24);         /* 0x42c8: copy payload */
        sub_8a18((u8 *)ctx + 0x1b4, node);               /* 0x42d4: append node */
        sceNetIfhandle_driver_F56FAC82(frame);           /* 0x42dc: release frame */
        accepted++;                                      /* 0x42e8 */
    }

free_frame:
    sceNetIfhandle_driver_16246B99(iface, frame);        /* 0x4304: push frame back */
done:
    if (accepted != 0) {                                 /* 0x4310 */
        sceKernelSendMbx(*(SceUID *)((u8 *)ctx + 0x174), msg);   /* 0x431c */
        return;
    }
    if (sub_8b18((u8 *)ctx + 0x1b4) != 0) {              /* 0x4350/0x4358: pending work */
        void *m2 = wlanTryAllocateBuf(ctx, 36);          /* 0x4370 */
        if (m2 == NULL)                                  /* 0x4378 */
            return;
        *(u32 *)((u8 *)m2 + 8) = 0x80000002;             /* 0x4384 */
        *(u32 *)((u8 *)m2 + 24) = 0;                     /* 0x438c */
        sceKernelSendMbx(*(SceUID *)((u8 *)ctx + 0x174), m2);    /* 0x4390 -> 0x431c */
        return;
    }
    *(u32 *)ctx &= ~0x100u;                              /* 0x4360: clear draining flag */
}

/* 0x157c: "SceWlanMac" command/worker thread entry. Drains the command mailbox
 * and drives the low-level device through the flag state machine. */
__attribute__((noipa)) static s32 sub_157c(SceSize args, void *argp)
{
    WlanContext *ctx = *(WlanContext **)argp;     /* s1 */
    u8 *cb    = (u8 *)ctx;
    u8 *hwDev = (u8 *)ctx->hwDev;                  /* s5 */
    u8 *msg = NULL;                                /* s2 */
    void *rxmsg;
    int drainPending = 0;                          /* s6 */
    int intr;
    u32 mf;
    /* ALT scratch, declared at function scope so the goto graph never jumps
     * across an initializer (-Wjump-misses-init). */
    s32 i, k;
    s16 hn;
    u8 *d, *node, *nxt, *e, *base, *arr;
    u32 id, first, dv, f;
    void *rr;
    u8 *buf;
    s16 cnt, sum, avg;
    u8  cfg[72];       /* host-config scratch   (retail sp+48)  */
    u8  hcb[72];       /* GameMode-off scratch  (retail sp+128) */
    u8  io[8];         /* hw method out slots   (retail sp+0)   */
    u8  dbuf[16];      /* 0x8000000C scratch    (retail sp+16)  */
    u8  lqb[16];       /* 0x80000012 scratch    (retail sp+32)  */
    u8  calb[16];      /* 0x80000008 scratch    (retail sp+212) */
    (void)args;

    /* 0x15b0: seed the WLAN-switch callback state with the current reading. */
    sub_29dc(sceSyscon_driver_2D510164() != 0, ctx);
    *(u32 *)(cb + 0x160) = 1;                      /* worker "running" latch */

loop:                                              /* 0x15d4 */
    sceKernelReceiveMbx(ctx->mbx, &rxmsg, NULL);
    if ((ctx->flags & 0x3000) == 0)
        goto alt_dispatch;                         /* 0x15e8 -> 0x1a0c */
    msg = (u8 *)rxmsg;                             /* s2 */

    switch (*(u32 *)(msg + 8)) {                   /* v1 = command code */
    case 0x80000005:                               /* 0x1734 */
        goto h_reset;

    case 0x8000000A:                               /* 0x19e4 */
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188))
            sceNetIfhandle_driver_F94BAF52(cb + 0x188, 1, SCE_WLAN_ERROR_WRONG_STATE);
        sceKernelCpuResumeIntr(intr);
        goto join;

    case 0x8000000B:                               /* 0x1960 */
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188))
            sceNetIfhandle_driver_F94BAF52(cb + 0x188, 2, SCE_WLAN_ERROR_WRONG_STATE);
        sceKernelCpuResumeIntr(intr);
        goto join;

    case 0x8000000E:                               /* 0x19ac */
        sub_45c0(ctx, *(s32 *)(msg + 0x14));
        ctx->flags = (ctx->flags | 0x1000) & ~0x2000u;
        goto join;

    case 0x8000000F:                               /* 0x19cc */
        sub_49d8(ctx, *(s32 *)(msg + 0x14));
        ctx->flags &= ~0x1000u;
        goto join;

    case 0x80000001: case 0x80000002:              /* acknowledged, no body */
    case 0x80000003: case 0x80000004:              /* (0x162c: != 5 -> join) */
    case 0x80000006: case 0x80000007:
    case 0x80000008: case 0x80000009:
    case 0x8000000C: case 0x8000000D:              /* (0x1958: >= C -> join) */
    case 0xC0000000:                               /* (0x19a4 -> join)       */
        goto join;

    default:                                       /* 0x16e8 : cmd < 0x80000001 */
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188))
            sceNetIfhandle_driver_F94BAF52(cb + 0x188, 4, SCE_WLAN_ERROR_WRONG_STATE);
        sceKernelCpuResumeIntr(intr);
        goto join;
    }

/* ---- command 0x80000005: stop / device reset ---------------------------- */
h_reset:                                           /* 0x1734 */
    if (*(u32 *)(hwDev + 0xF0) != 0)
        goto L1778;
L1744:                                             /* a1 = flags */
    if (ctx->flags & 0x80)                         /* 0x1748 */
        goto L1758;
    *(u32 *)(cb + 0x160) = 0;                       /* 0x1754 running = 0 */
    goto join;                                      /* 0x1750 */
L1758:
    sub_aec8();
    scePower_driver_8C6BEFD9();
    ctx->flags &= ~0x80u;                           /* 0x1768 */
    *(u32 *)(cb + 0x160) = 0;
    goto join;
L1778:
    ctx->flags &= ~0x200u;                          /* 0x1778 */
    sceLed_driver_EA24BE03(1, 0, 0);
    wlanHwMsifPowerOff(hwDev);
    if (ctx->flags & 9)                             /* 0x17a0 */
        goto drain_teardown;
L17ac:
    if (!(ctx->flags & 0x800))                      /* 0x17ac -> 0x1748 body */
        goto L1744;
    {   /* 0x17b4: cancel every active receive descriptor */
        s32 i;
        s16 n = *(s16 *)(hwDev + 0x54A);
        for (i = 0; i < n; i++) {                   /* 0x17cc */
            u8 *arr   = *(u8 **)(hwDev + 0x55C);
            u8 *base  = *(u8 **)(cb + 0x13C);
            u32 div   = *(u32 *)(cb + 0x134);
            u32 first = *(u32 *)(cb + 0x138);
            u32 id;
            intr = sceKernelCpuSuspendIntr();
            id = *(u32 *)(arr + i * 4);
            {
                u32 slot = (id - (u32)(base + first * 20)) / div;
                u8 *sp20 = base + slot * 20;
                if (*(u32 *)(sp20 + 16) == id) {    /* 0x181c */
                    *(u8 **)(cb + 0x140) = sp20;
                    *(u32 *)sp20 = 0;
                }
            }
            sceKernelCpuResumeIntr(intr);
            n = *(s16 *)(hwDev + 0x54A);             /* 0x182c reload */
        }
    }
    sub_8bd4(ctx);                                  /* 0x1840 */
    if (*(u32 *)(hwDev + 0x560) == 0) {             /* 0x184c */
        ctx->flags &= ~0x800u;                      /* 0x1854 */
        goto L1744;
    }
    intr = sceKernelCpuSuspendIntr();               /* 0x1868 */
    {   /* recycle the single pending transmit descriptor */
        u32 id    = *(u32 *)(hwDev + 0x560);
        u8 *base  = *(u8 **)(cb + 0x13C);
        u32 div   = *(u32 *)(cb + 0x134);
        u32 first = *(u32 *)(cb + 0x138);
        u32 slot  = (id - (u32)(base + first * 20)) / div;
        u8 *sp20  = base + slot * 20;
        if (*(u32 *)(sp20 + 16) == id) {            /* 0x18ac */
            *(u8 **)(cb + 0x140) = sp20;
            *(u32 *)sp20 = 0;
        }
        sceKernelCpuResumeIntr(intr);
        *(u32 *)(hwDev + 0x560) = 0;                /* 0x18c0 */
    }
    ctx->flags &= ~0x800u;                          /* 0x1854 */
    goto L1744;

drain_teardown:                                    /* 0x18dc */
    sub_2afc(ctx);
    memset(cb + 8, 0, 152);                         /* 0x18e4 */
    *(s16 *)(cb + 0x15C) = 0;
    *(s16 *)(cb + 0x15E) = 0;
    if (*(s32 *)(cb + 0x1DC) != 0) {                /* 0x18f4 */
        ThreadManForKernel_7E65B999(*(SceUID *)(cb + 0x1DC));
        *(s32 *)(cb + 0x1DC) = 0;
    }
    ctx->flags &= ~(1u | 8u);                        /* 0x1910/0x1914 */
    sub_33dc(ctx, 0);
    goto L17ac;                                      /* 0x1920 -> 0x17ac */

/* ---- shared post-command epilogue --------------------------------------- */
join:                                              /* 0x1634 / 0x1638 */
    mf = *(u32 *)(msg + 0x18);
    if (mf & 2) {                                  /* 0x16c0 */
        intr = sceKernelCpuSuspendIntr();
        *(u32 *)(msg + 0x18) &= ~1u;
        sceKernelCpuResumeIntr(intr);
    }
join2:                                             /* 0x1644 (a0 = msg[0x18]) */
    if (!(*(u32 *)(msg + 0x18) & 2))               /* 0x1648 -> 0x16b0 */
        sub_8bd4(ctx);
    if (drainPending) {                            /* 0x1650 -> 0x16a0 */
        sub_41c8(ctx);
        drainPending = 0;
    }
    if (*(u32 *)(cb + 0x160))                       /* 0x1658 */
        goto loop;
    sceKernelExitDeleteThread(0);
    return 0;

/* ======================================================================== *
 * ALT dispatch: device idle/ready (flags & 0x3000 == 0).   0x1a0c
 * ======================================================================== */
alt_dispatch:
    msg = (u8 *)rxmsg;                              /* s2 */
    switch (*(u32 *)(msg + 8)) {

    /* -------- normal command codes (and 0x80000000, 3, 4) : 0x1a64 ------- */
    default:                                        /* L1a64 : ha_cmd */
        if (!(*(u32 *)hwDev & 1))                   /* device powered off */
            goto ha_cmd_off;                        /* 0x1ad4 */
        {
            int powered;
            if (ctx->flags & 0x80) {
                powered = 0;
            } else {
                wlanGpioPowerUp(hwDev);             /* 0x1ac0 */
                powered = 1;
            }
            sub_50f0(ctx, *(s32 *)(msg + 8),        /* 0x1a8c */
                     *(void **)(msg + 0x10), msg + 0x1C);
            if (powered) {
                wlanGpioPowerDown(hwDev, 1);
                sceLed_driver_EA24BE03(1, 0, 0);
            }
        }
        goto join2;
    ha_cmd_off:                                     /* 0x1ad4 */
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188))
            sceNetIfhandle_driver_F94BAF52(cb + 0x188, 4,
                                           SCE_WLAN_ERROR_DEVICE_NOT_READY);
        sceKernelCpuResumeIntr(intr);
        goto join2;

    /* -------- 0x80000001 : bring up the DMA descriptor rings : 0x2400 ---- */
    case 0x80000001:
        if (!(ctx->flags & 0x80))  goto join2;
        if (ctx->flags & 0x800)    goto join2;
        if (*(void **)(hwDev + 0xDC))           /* 0x24f0 */
            ((s32 (*)(void *, s32))(*(void **)(hwDev + 0xDC)))(hwDev, 1);
        k = 9;                                  /* 0x2428 (retry budget) */
        rr = *(void **)(hwDev + 0xCC);
        for (;;) {
            k--;
            if (rr) {                           /* 0x2494 */
                s32 got = ((s32 (*)(void *, void *, s32, void *))rr)
                            (hwDev, *(void **)(cb + 0x1C4), 2362, io);
                node = *(u8 **)(cb + 0x158);
                nxt  = *(u8 **)(node + 4);
                *(u16 *)(cb + 0x15C) = *(u16 *)io;
                *(u16 *)(cb + 0x15E) = *(u16 *)(io + 2);
                ctx->flags |= 0x40000;
                *(u16 *)node       = (u16)((*(u16 *)node & ~2u) | 1u);
                *(u16 *)(node + 2) = (u16)*(s16 *)io;
                *(u8 **)(cb + 0x158) = nxt;
                *(u16 *)nxt = (u16)(*(u16 *)nxt | 2u);
                i = got;
            } else {
                i = 0;
            }
            i -= 24;                            /* 0x244c */
            if (i <= 0) goto join2;
            d = *(u8 **)(cb + 0x1C4);
            SysclibForKernel_A48D2592(d + 24, d + 16, 12);
            sub_4398(cb + 0x188, d + 24, i,
                     *(s16 *)io, *(s16 *)(io + 2));
            if (k == -1) goto join2;            /* 0x2484 */
            rr = *(void **)(hwDev + 0xCC);
        }

    /* -------- 0x80000002 : recycle stale receive descriptors : 0x2080 ---- */
    case 0x80000002:
        if (!(ctx->flags & 0x80))  goto join2;
        if (ctx->flags & 0x800)    goto join2;
        if (ctx->flags & 0x40) {
            if (*(s32 *)(cb + 4) == 1) {        /* 0x20ac */
                ctx->flags &= ~0x100u;          /* L2150 */
                goto join2;
            }
            f = ctx->flags & ~0x100u;           /* 0x20b0 */
            if (*(u32 *)(hwDev + 0x5E8) == 1) { /* 0x20b8 */
                ctx->flags = f;
                goto join2;
            }
        }
        {   /* L20c0 -> L20c8 : drain whatever sub_8ac0 hands back */
            u32 rg = *(u32 *)(hwDev + 0x5E8);
            for (;;) {
                if (rg == 1) break;             /* 0x20c8 -> L213c */
                d = (u8 *)sub_8ac0(cb + 0x1B4);
                if (d == NULL) break;
                e = *(u8 **)(hwDev + 0xC8);
                if (e && (ctx->flags & 9)) {    /* 0x20e4 / 0x20f4 */
                    s32 rc = ((s32 (*)(void *, u32, void *))e)
                               (hwDev, *(u32 *)(d + 16), *(void **)(d + 12));
                    if (rc < 0) {               /* 0x2128 */
                        sub_8a6c(cb + 0x1B4, d);
                        break;
                    }
                }
                intr = sceKernelCpuSuspendIntr();   /* 0x20fc */
                *(u8 **)(cb + 0x140) = d;
                sceKernelCpuResumeIntr(intr);
                *(u32 *)d = 0;
                rg = *(u32 *)(hwDev + 0x5E8);
            }
        }
        ctx->flags &= ~0x100u;                  /* L213c */
        drainPending = 1;                       /* 0x2140 */
        goto join2;

    /* -------- 0x80000005 : quiesce the device : 0x21f8 ------------------- */
    case 0x80000005:
        if (*(u32 *)(hwDev + 0xF0) != 0)
            goto ha05_flush;                    /* L223c */
        goto ha05_finish;                       /* 0x2204 */
    ha05_finish:                                /* 0x2208 (a1 = flags) */
        if (ctx->flags & 0x80) {                /* L221c */
            sub_aec8();
            scePower_driver_8C6BEFD9();
            ctx->flags &= ~0x80u;
        }
        *(u32 *)(cb + 0x160) = 0;               /* running = 0 (0x2214/0x2218) */
        goto join2;
    ha05_flush:                                 /* L223c */
        ctx->flags &= ~0x200u;
        sceLed_driver_EA24BE03(1, 0, 0);
        wlanHwMsifPowerOff(hwDev);
        if (ctx->flags & 9)                     /* 0x2264 */
            goto ha05_reset;                    /* L23a0 */
    ha05_rings:                                 /* 0x226c */
        if (!(ctx->flags & 0x800))
            goto ha05_finish;                   /* 0x2274 -> 0x220c/0x2208 */
        hn = *(s16 *)(hwDev + 0x54A);           /* 0x2280 */
        for (i = 0; i < hn; i++) {              /* RINGWALK-A 0x228c */
            arr   = *(u8 **)(hwDev + 0x55C);
            intr  = sceKernelCpuSuspendIntr();
            id    = *(u32 *)(arr + i * 4);
            first = *(u32 *)(cb + 0x138);
            dv    = *(u32 *)(cb + 0x134);
            base  = *(u8 **)(cb + 0x13C);
            e     = base + ((id - (u32)(base + first * 20)) / dv) * 20;
            if (*(u32 *)(e + 16) == id) {       /* L2394 */
                *(u8 **)(cb + 0x140) = e;
                *(u32 *)e = 0;
            }
            sceKernelCpuResumeIntr(intr);
            hn = *(s16 *)(hwDev + 0x54A);        /* reload */
        }
        sub_8bd4(ctx);                          /* L2300 */
        if (*(u32 *)(hwDev + 0x560) != 0) {     /* RINGWALK-B 0x2334 */
            intr  = sceKernelCpuSuspendIntr();
            id    = *(u32 *)(hwDev + 0x560);
            first = *(u32 *)(cb + 0x138);
            dv    = *(u32 *)(cb + 0x134);
            base  = *(u8 **)(cb + 0x13C);
            e     = base + ((id - (u32)(base + first * 20)) / dv) * 20;
            if (*(u32 *)(e + 16) == id) {       /* L2388 */
                *(u8 **)(cb + 0x140) = e;
                *(u32 *)e = 0;
            }
            sceKernelCpuResumeIntr(intr);
            *(u32 *)(hwDev + 0x560) = 0;
        }
        ctx->flags &= ~0x800u;                  /* L2318 */
        goto ha05_finish;                       /* 0x2208 */
    ha05_reset:                                 /* L23a0 */
        sub_2afc(ctx);
        memset(cb + 8, 0, 152);
        *(s16 *)(cb + 0x15C) = 0;
        *(s16 *)(cb + 0x15E) = 0;
        if (*(s32 *)(cb + 0x1DC) != 0) {        /* 0x23c0 */
            ThreadManForKernel_7E65B999(*(SceUID *)(cb + 0x1DC));
            *(s32 *)(cb + 0x1DC) = 0;
        } else {
            ctx->flags &= ~(1u | 8u);           /* 0x23d4/0x23d8 */
            sub_33dc(ctx, 0);
        }
        goto ha05_rings;                        /* 0x23e4 -> 0x2270 */

    /* -------- 0x80000006 / 0x80000007 : radio off transitions : 0x2158 --- */
    case 0x80000006:
    case 0x80000007:
        intr = sceKernelCpuSuspendIntr();
        *(u32 *)(msg + 0x18) &= ~1u;
        ctx->flags &= ~0x200u;
        sceKernelCpuResumeIntr(intr);
        if (*(u32 *)(msg + 8) == 0x80000006) {  /* L21f0 -> 0x1ff0 */
            if (ctx->flags & 0x80) goto L2048;
            goto L1ff8;
        }
        if (ctx->flags & 0x80)                  /* 0x80000007 : L2194 */
            goto L21d4;
    L21a4:
        ctx->flags &= ~0x200u;
        sceLed_driver_EA24BE03(1, 0, 0);
        wlanHwPowerDown(hwDev);
        sub_3e8(ctx);
        ctx->flags &= ~0x20000u;                /* 0x21cc -> 0x2040 */
        goto join2;
    L21d4:
        scePower_driver_8C6BEFD9();
        ctx->flags &= ~0x80u;
        goto L21a4;

    /* -------- 0x80000008 : re-arm calibration : 0x29a0 ------------------- */
    case 0x80000008:
        if (ctx->flags & 0x800)    goto join2;
        if (!(ctx->flags & 0x40))  goto join2;
        *(s16 *)calb = 3;
        wlanHwDispatch(hwDev, 12, calb);
        *(s32 *)(cb + 4) = 1;
        goto join2;

    /* -------- 0x80000009 : re-post a receive-drain request : 0x25d8 ------ */
    case 0x80000009:
        if (ctx->flags & 0x800)    goto join2;
        if (!(ctx->flags & 0x40))  goto join2;
        *(s32 *)(cb + 4) = 2;
        if (sub_8b18(cb + 0x1B4) == 0)
            goto join2;
        buf = (u8 *)sub_8b70(ctx, 36);
        *(u32 *)(buf + 0)  = 0;
        *(u32 *)(buf + 4)  = 0;
        *(u32 *)(buf + 8)  = 0x80000002;
        *(u32 *)(buf + 12) = 0;
        *(u32 *)(buf + 16) = 0;
        *(u32 *)(buf + 20) = 0;
        *(u32 *)(buf + 24) = 0;
        *(u32 *)(buf + 28) = 0;
        *(u32 *)(buf + 32) = 0;
        sceKernelSendMbx(ctx->mbx, buf);
        goto join2;

    /* -------- 0x8000000A : power the device down : 0x2650 ---------------- */
    case 0x8000000A:
        if (!(ctx->flags & 0x200)) goto L271c;
        if (!(ctx->flags & 0x80))  goto L26b8;
    L2664:
        e = *(u8 **)(hwDev + 0xDC);
        ctx->flags &= ~0x100u;
        if (e)
            ((s32 (*)(void *, s32))e)(hwDev, 1);
    /* L267c */
        *(s32 *)(cb + 4) = 2;
        intr = sceKernelCpuSuspendIntr();
        *(u32 *)(hwDev + 0x5E8) = 0;
        if (*(void **)(cb + 0x188) == NULL) {
            sceKernelCpuResumeIntr(intr);
            goto join2;
        }
        sceNetIfhandle_driver_F94BAF52(cb + 0x188, 1, 0);
        sceKernelCpuResumeIntr(intr);
        goto join2;
    L26b8:
        if (scePower_driver_2638EF48() < 0)
            goto L26f4;
        wlanGpioPowerUp(hwDev);
        ctx->flags |= 0x80;
        sceLed_driver_EA24BE03(1, 1, 0);
        goto L2664;
    L26f4:
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188) == NULL) {
            sceKernelCpuResumeIntr(intr);
            goto join2;
        }
        sceNetIfhandle_driver_F94BAF52(cb + 0x188, 1, 0x80410D17);
        sceKernelCpuResumeIntr(intr);
        goto join2;
    L271c:
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188) == NULL) {
            sceKernelCpuResumeIntr(intr);
            goto join2;
        }
        sceNetIfhandle_driver_F94BAF52(cb + 0x188, 1, SCE_WLAN_ERROR_DEVICE_NOT_READY);
        sceKernelCpuResumeIntr(intr);
        goto join2;

    /* -------- 0x8000000B : disassociate / idle the radio : 0x256c -------- */
    case 0x8000000B:
        if ((ctx->flags & 0x280) == 0x280) {    /* L25b0 */
            scePower_driver_8C6BEFD9();
            ctx->flags &= ~0x80u;
            wlanGpioPowerDown(hwDev, 1);
        }
        /* L2580 */
        sceLed_driver_EA24BE03(1, 0, 0);
        intr = sceKernelCpuSuspendIntr();
        if (*(void **)(cb + 0x188) == NULL) {
            sceKernelCpuResumeIntr(intr);
            goto join2;
        }
        sceNetIfhandle_driver_F94BAF52(cb + 0x188, 2, 0);
        sceKernelCpuResumeIntr(intr);
        goto join2;

    /* -------- 0x8000000C : push the saved channel to the device : 0x2548 - */
    case 0x8000000C:
        dbuf[1] = *(u8 *)(hwDev + 0x5D0);
        wlanHwDispatch(hwDev, 261, dbuf);
        goto join2;

    /* -------- 0x8000000D : defer a teardown until the queue drains : 0x298c */
    case 0x8000000D:
        intr = sceKernelCpuSuspendIntr();
        drainPending = 1;
        *(u32 *)(msg + 0x18) &= ~1u;
        sceKernelCpuResumeIntr(intr);
        goto join2;

    /* -------- 0x80000010 : flush the firmware log : 0x2768 --------------- */
    case 0x80000010:
        wlanHwDispatch(hwDev, 776, hwDev + 0x56C);
        goto join2;

    /* -------- 0x80000012 : adapt the link-quality throttle : 0x2848 ------ */
    case 0x80000012:
        *(u32 *)(msg + 0x18) &= ~1u;
        if ((ctx->flags & 0x81) != 0x81) {      /* 0x2860 -> 0x2868 */
            ctx->flags &= ~0x40000u;
            goto join2;
        }
        if (!(ctx->flags & 0x40000)) {          /* L2918 : first sample */
            *(u32 *)(lqb + 0)  = 0;
            *(u32 *)(lqb + 4)  = 0;
            wlanHwDispatch(hwDev, 1283, lqb);
            node = *(u8 **)(cb + 0x158);
            nxt  = *(u8 **)(node + 4);
            *(u16 *)(cb + 0x15C) = *(u16 *)(msg + 0x14);
            *(u16 *)(cb + 0x15E) = 0;
            *(u16 *)node       = (u16)((*(u16 *)node & ~2u) | 1u);
            *(u16 *)(node + 2) = *(u16 *)(lqb + 0);
            ctx->flags |= 0x40000;
            *(u16 *)nxt = (u16)(*(u16 *)nxt | 2u);
            *(u8 **)(cb + 0x158) = nxt;
        }
        /* 0x2880 : average the signal strength across the active ring */
        node = *(u8 **)(cb + 0x158);
        cnt = 0; sum = 0;
        for (e = *(u8 **)(node + 4); e != node; e = *(u8 **)(e + 4)) {
            if (*(u16 *)e & 1) {
                cnt = (s16)(cnt + 1);
                sum = (s16)(sum + *(u16 *)(e + 2));
            }
        }
        avg = (cnt > 0) ? (s16)(sum / cnt) : 0;
        if ((u32)avg >= *(u32 *)(cb + 0x1E8)) { /* 0x28d8/0x28dc */
            *(u32 *)(cb + 0x1E4) = 0;
        } else {
            id = *(u32 *)(cb + 0x1E4) + 1;      /* 0x28e4/0x28ec */
            if (*(u32 *)(cb + 0x1EC) < id) {    /* 0x28f0/0x28f4 */
                *(u32 *)(cb + 0x1E4) = id;
                sub_2b9c(ctx, 1025);
                *(u32 *)(cb + 0x1E4) = 0;
            }
        }
        ctx->flags &= ~0x40000u;                /* 0x2868 tail */
        goto join2;

    /* -------- 0xC0000000 : WLAN-switch / channel change : 0x2790 --------- */
    case 0xC0000000:
        *(u32 *)(msg + 0x18) &= ~1u;
        if (*(u32 *)(cb + 0x1D0) == 0)          /* switchState */
            goto join2;
        if (wlanHwReg16Reset(hwDev) != 0)
            goto L281c;
        if (*(void **)(cb + 0x188))             /* L2808 */
            sceNetIfhandle_driver_263767F6(cb + 0x188, 4, 0);
        /* L27c8 */
        sceLed_driver_EA24BE03(1, 0, 0);
        ctx->flags &= 0x6000u;
        if (sub_40b0(ctx) < 0)
            goto join2;
        wlanGpioPowerDown(hwDev, 0);
        ctx->flags |= 0x200;                    /* 0x1e20 tail */
        goto join2;
    L281c:
        wlanHwStopRxThread(hwDev);
        if (*(void **)(cb + 0x188) == NULL)
            goto join2;
        sceNetIfhandle_driver_263767F6(cb + 0x188, 4, 0);
        goto join2;

    /* -------- 0xC0000001 : acknowledged, no body : 0x2778 ---------------- */
    case 0xC0000001:
        goto join2;

    /* -------- 1536 : create a GameMode host : 0x1c38 --------------------- */
    case 1536:
        memset(cfg, 0, 68);
        if (!(ctx->flags & 0x10000)) goto L1fdc;
        if (!(*(u32 *)hwDev & 1))    goto join2;
        if (!(ctx->flags & 0x80))    goto L1fcc;
    L1c7c:
        if (!(ctx->flags & 0x20000)) goto L1cdc;
        if (ctx->flags & 0x80)       goto L1fb4;
    L1c98:
        sceLed_driver_EA24BE03(1, 0, 0);
        ctx->flags &= 0x16000u;
        if ((s32)sub_40b0(ctx) < 0)  goto join2;
        ctx->flags = (ctx->flags | 0x200) & ~0x20000u;
    L1cdc:
        {   /* copy the 32-byte SSID out of the active-host record */
            u8 *ssid = g_wlanActiveHostEntry + 6;
            *(u32 *)(cfg + 4)   = (*(u8 *)(g_wlanActiveHostEntry + 4) != 0);
            *(u32 *)(cfg + 8)   = *(u8 *)(g_wlanActiveHostEntry + 5);
            *(u32 *)(cfg + 0)   = 1;
            *(u32 *)(cfg + 48)  = 110;
            *(u32 *)(cfg + 52)  = 120;
            *(u32 *)(cfg + 56)  = 3000;
            *(u32 *)(cfg + 60)  = 10;
            for (k = 0; k < 32; k++)
                *(u8 *)(cfg + 16 + k) = ssid[k];
            /* 0x1d88 : a wildcard '*' in the SSID forces a probe scan */
            *(u32 *)(cfg + 12) = 0;
            for (k = 0; k < 32; k++)
                if (ssid[k] == 42) { *(u32 *)(cfg + 12) = 1; break; }
            *(u32 *)(cfg + 64) = 1;
        }
        if (!(ctx->flags & 1))                  /* 0x1dcc */
            ctx->flags &= ~1u;
        if (ctx->flags & 8)                     /* 0x1de8 : host already up */
            goto L1df4;                         /* -> shared 516 + LED tail */
        /* L1e28 : build and hand over the 328-byte host descriptor */
        buf = (u8 *)sub_8b70(ctx, 328);
        memset(buf, 0, 328);
        for (k = 0; k < 32; k++)
            *(u8 *)(buf + 6 + k) = *(u8 *)(g_wlanActiveHostEntry + 6 + k);
        *(u32 *)(buf + 44) = 100;
        *(u32 *)(buf + 48) = 0;
        *(u32 *)(buf + 76) = 0;
        *(u8  *)(buf + 64) = *(u8 *)(g_wlanActiveHostEntry + 5);
        *(u32 *)(buf + 40) = 0;
        *(u32 *)(buf + 80) = ((*(u32 *)(buf + 80) & ~1u) | 2u) & ~0xFCu;
        ctx->flags |= 4;
        *(u32 *)(buf + 60) = 1;
        *(s16 *)(buf + 72) = 0;
        if (wlanHwDispatch(hwDev, 7, buf) == 0) {   /* L1f30 */
            f = ctx->flags;
            ctx->flags = f | 8;
            sub_33dc(ctx, *(u8 *)(g_wlanActiveHostEntry + 5));
        }
        /* L1f14 */
        ctx->flags &= ~4u;
        sub_8bd4(ctx);
    L1df4:
        wlanHwDispatch(hwDev, 516, cfg);
        sceLed_driver_EA24BE03(1, 2, &g_18d5c);
        ctx->flags |= 0x20000;
        goto join2;
    L1fb4:
        scePower_driver_8C6BEFD9();
        ctx->flags &= ~0x80u;
        goto L1c98;
    L1fcc:
        wlanGpioPowerUp(hwDev);
        goto L1c7c;
    L1fdc:
        if (!(ctx->flags & 0x20000)) goto join2;
        if (ctx->flags & 0x80)       goto L2048;
    L1ff8:
        sceLed_driver_EA24BE03(1, 0, 0);
        ctx->flags &= 0x16000u;
        if ((s32)sub_40b0(ctx) < 0)  goto join2;
        wlanGpioPowerDown(hwDev, 0);
        ctx->flags = (ctx->flags | 0x200) & ~0x20000u;
        goto join2;
    L2048:
        scePower_driver_8C6BEFD9();
        ctx->flags &= ~0x80u;
        goto L1ff8;

    /* -------- 1537 : tear a GameMode host back down : 0x1b10 ------------- */
    case 1537:
        memset(hcb, 0, 68);
        if (!(ctx->flags & 0x20000)) goto join2;
        wlanHwDispatch(hwDev, 516, hcb);
        if (wlanHwDispatch(hwDev, 8, 0) == 0) { /* L1c1c */
            sub_33dc(ctx, 0);
            ctx->flags &= ~8u;
        }
        /* L1b60 */
        sceLed_driver_EA24BE03(1, 0, 0);
        f = ctx->flags & ~0x20000u;
        ctx->flags = f;
        if (f & 0x10000) goto L1ba8;
    L1b88:
        if (ctx->flags & 0x80) goto join2;
        wlanGpioPowerDown(hwDev, 0);
        goto join2;
    L1ba8:
        *(u32 *)(g_wlanActiveHostEntry + 0)  = 0;
        *(u32 *)(g_wlanActiveHostEntry + 4)  = 0;
        *(u32 *)(g_wlanActiveHostEntry + 8)  = 0;
        *(u32 *)(g_wlanActiveHostEntry + 12) = 0;
        *(u32 *)(g_wlanActiveHostEntry + 16) = 0;
        *(u32 *)(g_wlanActiveHostEntry + 20) = 0;
        *(u32 *)(g_wlanActiveHostEntry + 24) = 0;
        *(u32 *)(g_wlanActiveHostEntry + 28) = 0;
        *(u32 *)(g_wlanActiveHostEntry + 32) = 0;
        *(u32 *)(g_wlanActiveHostEntry + 36) = 0;
        f = ctx->flags & ~0x10000u;
        intr = sceKernelCpuSuspendIntr();
        ctx->flags = f;
        if (*(void **)(cb + 0x188))
            sceNetIfhandle_driver_263767F6(cb + 0x188, 12, 0);
        sceKernelCpuResumeIntr(intr);
        goto L1b88;
    }

    goto loop;   /* unreachable: every case returns through join/join2 */
}
/*
 * Wi-Fi hardware-switch syscon callback (retail 0x29dc). argp is the WlanContext.
 * Ignored entirely while the context has the 0x2000 "suspended" bit set. When
 * the switch turns OFF it arms a ~1.68 s alarm (sub_4cf0) unless one is already
 * pending, clears the enabled flag and tells the network interface the link is
 * down (cmd 4). When it turns ON it cancels any pending alarm, sets the enabled
 * flag, tells the interface the link is up (cmd 3) and, under an interrupt lock,
 * queues an 0x80000006 switch message to the worker mailbox if not already queued.
 */
static void sub_29dc(s32 enable, void *argp)
{
    u8 *ctx = (u8 *)argp;

    if ((*(u32 *)ctx & 0x2000) != 0)
        return;

    if (enable == 0) {
        s32 alarm = *(s32 *)(ctx + 0x1C8);

        *(s32 *)(ctx + 0x1D0) = 0;
        if (alarm == 0) {
            s32 uid = sceKernelSetAlarm(0x186A00, sub_4cf0, ctx);
            *(s32 *)(ctx + 0x1C8) = (uid > alarm) ? uid : alarm;
        }
        if (*(void **)(ctx + 0x188) != NULL)
            sceNetIfhandle_driver_263767F6((void *)(ctx + 0x188), 4, 0);
    } else {
        s32 flags;

        *(s32 *)(ctx + 0x1D0) = 1;
        if (*(s32 *)(ctx + 0x1C8) != 0) {
            sceKernelCancelAlarm(*(SceUID *)(ctx + 0x1C8));
            *(s32 *)(ctx + 0x1C8) = 0;
        }
        if (*(void **)(ctx + 0x188) != NULL)
            sceNetIfhandle_driver_263767F6((void *)(ctx + 0x188), 3, 0);

        flags = sceKernelCpuSuspendIntr();
        g_wlanSwitchMsg[2] = 0x80000006;
        if ((g_wlanSwitchMsg[6] & 1) == 0) {
            g_wlanSwitchMsg[6] = 3;
            sceKernelSendMbx(*(SceUID *)(ctx + 0x174), g_wlanSwitchMsg);
        }
        sceKernelCpuResumeIntr(flags);
    }
}

/*
 * Switch-off re-arm alarm handler (retail 0x4cf0). Fires ~1.68 s after the
 * WLAN switch turned off (armed by sub_29dc). Clears the stored alarm UID,
 * re-stamps the switch message (0x80000007) and, if it is not already queued,
 * marks it queued and posts it to the worker mailbox, then wakes the worker
 * thread. Returns 0 so the alarm does not repeat.
 */
/*
 * 0x4d80: request a device stop / reset. Under interrupts-off it raises the
 * 0x2000 flag in the context. When the 0x4000 flag was already set it only
 * re-prioritises the worker thread; otherwise it terminates the chip-init
 * thread (ctx+0x16C). It then boosts the worker (ctx+0x168) and the device's
 * own thread (hwDev+240) to priority 16 and posts the stop message (command
 * 0x8000000E, argument "arg") to the driver mailbox.
 */
static __attribute__((noipa)) s32 sub_4d80(void *arg)
{
    u8 *ctx = (u8 *)g_wlanCtx;
    u8 *hw = *(u8 **)(ctx + 388);
    s32 intr;
    u32 flags;

    intr = sceKernelCpuSuspendIntr();
    flags = *(u32 *)ctx;
    *(u32 *)ctx = flags | 0x2000;
    if ((flags | 0x2000) & 0x4000) {
        if (*(s32 *)(ctx + 364) > 0)
            sceKernelChangeThreadPriority(*(SceUID *)(ctx + 360), 16);
    } else {
        if (*(s32 *)(ctx + 364) > 0)
            sceKernelTerminateThread(*(SceUID *)(ctx + 364));
    }
    sceKernelCpuResumeIntr(intr);

    if (*(s32 *)(ctx + 360) > 0)
        sceKernelChangeThreadPriority(*(SceUID *)(ctx + 360), 16);
    if (*(s32 *)(hw + 240) > 0)
        sceKernelChangeThreadPriority(*(SceUID *)(hw + 240), 16);

    intr = sceKernelCpuSuspendIntr();
    if ((g_wlanResetMsg[6] & 1) == 0) {
        g_wlanResetMsg[2] = 0x8000000E;
        g_wlanResetMsg[6] = 3;
        g_wlanResetMsg[5] = (u32)arg;
        sceKernelSendMbx(*(SceUID *)(ctx + 372), g_wlanResetMsg);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/*
 * 0x4e9c: thin adapter invoked as a callback; forwards the dereferenced
 * argument slot to sub_4d80.
 */
static __attribute__((noipa)) s32 sub_4e9c(void **pp)
{
    sub_4d80(pp[0]);
    return 0;
}

/*
 * 0x313c: WLAN system-event handler (registered as g_wlanSysEvent, typeMask
 * 0x514502). Steps the driver through the power-manager suspend/resume
 * sequence. Event 0x100 latches the low-battery state; 0x400/0x402 are the two
 * suspend steps; 0x100000/0x100002 the two resume steps; 0x4000 and any other
 * event are ignored. Returns 0, or SCE_ERROR_BUSY when the driver is not in the
 * state a step expects. ctx+0x184 is the HW device, ctx+0x188 the embedded
 * ifhandle, ctx+0x168 the worker thread id, ctx+0x174 the worker mailbox.
 */
__attribute__((noipa)) static s32
wlanSysEvent(s32 eventId, char *eventName, void *param, s32 *result)
{
    u8 *ctx = (u8 *)g_wlanCtx;
    u32 flags;
    s32 intr;

    (void)eventName;
    (void)result;

    switch (eventId) {
    case 0x100:
        g_wlanLowBattery = (sceSyscon_driver_1605847F() != 0);
        return 0;

    case 0x400:
        if (*(s32 *)(ctx + 0x188) != 0)
            sceNetIfhandle_driver_263767F6(ctx + 0x188, 7, 0);
        flags = *(u32 *)ctx;
        if ((flags & 9) == 0)
            return sub_4d80((void *)g_wlanLowBattery);
        sceKernelSetAlarm(1000000, (SceKernelAlarmHandler)sub_4e9c,
                          &g_wlanLowBattery);
        return 0;

    case 0x402: {
        u32 *p;
        flags = *(u32 *)ctx;
        if ((flags & 0x1000) == 0)
            return (s32)SCE_ERROR_BUSY;
        p = *(u32 **)((u8 *)param + 0x10);
        if (flags & 0x4000)
            *p |= 0x10;
        else
            *p &= ~0x10u;
        return 0;
    }

    case 0x4000:
        return 0;

    case 0x100000: {
        void *entry;
        sub_adb8();
        entry = *(void **)((u8 *)param + 4);
        sub_ae0c(*(void **)(ctx + 0x184));
        if ((*(u32 *)((u8 *)entry + 4) & 0x3f) == 2) {
            if (*(s32 *)(ctx + 0x188) != 0)
                sceNetIfhandle_driver_263767F6(ctx + 0x188, 9, 0);
            intr = sceKernelCpuSuspendIntr();
            g_wlanResetMsg[2] = 0x8000000F;
            if ((g_wlanResetMsg[6] & 1) == 0) {
                g_wlanResetMsg[6] = 3;
                g_wlanResetMsg[5] = 1;
                sceKernelSendMbx(*(SceUID *)(ctx + 0x174), g_wlanResetMsg);
            }
            sceKernelCpuResumeIntr(intr);
        } else {
            if (*(s32 *)(ctx + 0x188) != 0)
                sceNetIfhandle_driver_263767F6(ctx + 0x188, 8, 0);
            intr = sceKernelCpuSuspendIntr();
            g_wlanResetMsg[2] = 0x8000000F;
            if ((g_wlanResetMsg[6] & 1) == 0) {
                g_wlanResetMsg[6] = 3;
                g_wlanResetMsg[5] = 0;
                sceKernelSendMbx(*(SceUID *)(ctx + 0x174), g_wlanResetMsg);
            }
            sceKernelCpuResumeIntr(intr);
        }
        return 0;
    }

    case 0x100002: {
        u8 *hwDev;
        flags = *(u32 *)ctx;
        hwDev = *(u8 **)(ctx + 0x184);
        if (flags & 0x1000)
            return (s32)SCE_ERROR_BUSY;
        if (*(s32 *)(hwDev + 0xf0) > 0)
            sceKernelChangeThreadPriority(*(SceUID *)(hwDev + 0xf0), 39);
        if (*(s32 *)(ctx + 0x168) > 0)
            sceKernelChangeThreadPriority(*(SceUID *)(ctx + 0x168), 39);
        return 0;
    }

    default:
        return 0;
    }
}

/*
 * 0x4f7c: build and dispatch a command buffer (88 bytes, zero-filled) from the
 * request at "req". req[4] selects the command: 0 = plain dispatch 14; 1 = pack
 * four 20-byte sub-entries (each with a type index < 4 driving a value table and
 * a memcpy length table) then dispatch 14; 2 = dispatch 1027 when the sub-code
 * at req+156 is 4 or 8, else error 0x8041D05. Any other selector is error
 * 0x8041D04. Always finishes with sub_8bd4 and returns the dispatch/error code.
 */
/*
 * 0x2b9c: worker-thread command dispatcher. cmd selects an action; most pass a
 * sub-command on to the bound net-ifhandle interface (ctx+0x188) when it is
 * present, a few allocate a 36-byte notification message and post it to the
 * command mailbox, and 0x80000001 posts the shared fault message. Unknown
 * commands are ignored. Always returns 0.
 *
 *   1            -> ifhandle sub-command 5
 *   2, 3         -> ifhandle sub-command 6 when the 0x1D4 counter is above
 *                   0x1FFFF, otherwise sub-command 5
 *   257          -> post message 0x80000008
 *   258          -> post message 0x80000009
 *   513          -> ifhandle sub-command 10
 *   514          -> ifhandle sub-command 11
 *   769          -> post message 0x00000601
 *   1025         -> ifhandle sub-command 13
 *   0x80000001   -> post the fault message (0xC0000000)
 */
static __attribute__((noipa)) s32 sub_2b9c(void *ctxp, u32 cmd)
{
    WlanContext *ctx = (WlanContext *)ctxp;
    void *iface = (u8 *)ctx + 0x188;
    u32 *msg;

    switch (cmd) {
    case 1:
        if (*(u32 *)iface != 0)
            sceNetIfhandle_driver_263767F6(iface, 5, 0);
        break;
    case 2:
    case 3:
        if (*(u32 *)((u8 *)ctx + 0x1D4) > 0x1FFFF) {
            if (*(u32 *)iface != 0)
                sceNetIfhandle_driver_263767F6(iface, 6, 0);
        } else {
            if (*(u32 *)iface != 0)
                sceNetIfhandle_driver_263767F6(iface, 5, 0);
        }
        break;
    case 257:
        msg = (u32 *)sub_8b70(ctx, 36);
        msg[2] = 0x80000008;
        msg[6] = 0;
        sceKernelSendMbx(ctx->mbx, msg);
        break;
    case 258:
        msg = (u32 *)sub_8b70(ctx, 36);
        msg[2] = 0x80000009;
        msg[6] = 0;
        sceKernelSendMbx(ctx->mbx, msg);
        break;
    case 513:
        if (*(u32 *)iface != 0)
            sceNetIfhandle_driver_263767F6(iface, 10, 0);
        break;
    case 514:
        if (*(u32 *)iface != 0)
            sceNetIfhandle_driver_263767F6(iface, 11, 0);
        break;
    case 769:
        msg = (u32 *)sub_8b70(ctx, 36);
        msg[2] = 1537;
        msg[6] = 0;
        sceKernelSendMbx(ctx->mbx, msg);
        break;
    case 1025:
        if (*(u32 *)iface != 0)
            sceNetIfhandle_driver_263767F6(iface, 13, 0);
        break;
    case 0x80000001: {
        u32 state = g_wlanFaultMsg[6];
        g_wlanFaultMsg[2] = 0xC0000000;
        if ((state & 1) == 0) {
            g_wlanFaultMsg[6] = 3;
            sceKernelSendMbx(ctx->mbx, g_wlanFaultMsg);
        }
        break;
    }
    default:
        break;
    }
    return 0;
}

/*
 * 0x49d8: apply the physical WLAN switch position to the controller. mode != 0
 * is an "on" request, mode 0 an "off" request; the switch state is cached in
 * ctx->switchState (0x1D0) and the worker is notified through the switch
 * mailbox message (g_wlanSwitchMsg).
 *
 * Any pending re-scan alarm (ctx+0x1C8) is cancelled first. Turning on: if the
 * switch is physically off, post an "off" event (0x80000007) and clear the
 * pending bit; otherwise, when the chip still reports power, push the enable
 * command (516, carrying g_wlanHwInitFlag) and the start command (8), drop the
 * GPIO power line unless the powered bit 0x80 is set, and on any failure post
 * an "on" event (0x80000006); then clear the busy/pending flags and run
 * sub_33dc. Turning off: if the switch is off, power the rail and LED down and
 * post 0x80000007; otherwise reset the 16-bit register path -- or power the
 * controller fully down (wlanHwPowerDown) when game-mode bit 0x4000 is set -- power
 * the rail and LED down and post 0x80000006. Always returns 0.
 */
static __attribute__((noipa)) s32 sub_49d8(void *ctxp, s32 mode)
{
    WlanContext *ctx = (WlanContext *)ctxp;
    void *hwDev;
    u8   buf[68];
    s32  intr;
    s32  st;

    if (*(SceUID *)((u8 *)ctx + 0x1C8) != 0) {
        sceKernelCancelAlarm(*(SceUID *)((u8 *)ctx + 0x1C8));
        *(SceUID *)((u8 *)ctx + 0x1C8) = 0;
    }
    hwDev = ctx->hwDev;

    if (mode != 0) {
        memset(buf, 0, sizeof buf);
        if (sceSysconGetWlanSwitch() == 0) {
            ctx->switchState = 0;
            intr = sceKernelCpuSuspendIntr();
            g_wlanSwitchMsg[2] = 0x80000007;
            if ((g_wlanSwitchMsg[6] & 1) == 0) {
                g_wlanSwitchMsg[6] = 3;
                sceKernelSendMbx(ctx->mbx, g_wlanSwitchMsg);
            }
            sceKernelCpuResumeIntr(intr);
            ctx->flags &= ~0x4000u;
            return 0;
        }
        ctx->switchState = 1;
        if (sceSysconGetWlanPowerStatus() != 0) {
            wlanHwMsifClockGate(hwDev, 1);
            *(u32 *)(buf + 0)  = 0;
            *(u32 *)(buf + 4)  = (g_wlanHwInitFlag != 0);
            *(u32 *)(buf + 64) = 0;
            wlanHwDispatch(hwDev, 516, buf);
            st = wlanHwDispatch(hwDev, 8, NULL);
            if (st == 0)
                ctx->flags &= ~0x8u;
            if ((ctx->flags & 0x80) == 0)
                wlanGpioPowerDown(hwDev, 0);
        } else {
            st = -1;
        }
        if (st < 0) {
            intr = sceKernelCpuSuspendIntr();
            g_wlanSwitchMsg[2] = 0x80000006;
            if ((g_wlanSwitchMsg[6] & 1) == 0) {
                g_wlanSwitchMsg[6] = 3;
                sceKernelSendMbx(ctx->mbx, g_wlanSwitchMsg);
            }
            sceKernelCpuResumeIntr(intr);
        }
        if (ctx->flags & 0x80) {
            scePower_driver_8C6BEFD9();
            ctx->flags &= ~0x80u;
        }
        ctx->flags &= ~0x8u;
        sub_33dc(ctx, 0);
        ctx->flags &= ~0x4000u;
        return 0;
    }

    /* mode == 0: turn the controller off */
    if (sceSysconGetWlanSwitch() == 0) {
        ctx->switchState = 0;
        if (ctx->flags & 0x80) {
            scePower_driver_8C6BEFD9();
            sceLed_driver_EA24BE03(1, 0, 0);
            ctx->flags &= ~0x80u;
        }
        intr = sceKernelCpuSuspendIntr();
        g_wlanSwitchMsg[2] = 0x80000007;
        if ((g_wlanSwitchMsg[6] & 1) == 0) {
            g_wlanSwitchMsg[6] = 3;
            sceKernelSendMbx(ctx->mbx, g_wlanSwitchMsg);
        }
        sceKernelCpuResumeIntr(intr);
        ctx->flags &= ~0x4000u;
        return 0;
    }
    ctx->switchState = 1;
    if (ctx->flags & 0x4000) {
        if (wlanHwReg16Reset(hwDev) != 0)
            wlanHwPowerDown(hwDev);
        else
            ctx->flags &= ~0x8u;
    } else {
        if (wlanHwReg16Reset(hwDev) == 0)
            *(u32 *)hwDev |= 1u;
    }
    if (ctx->flags & 0x80) {
        scePower_driver_8C6BEFD9();
        sceLed_driver_EA24BE03(1, 0, 0);
        ctx->flags &= ~0x80u;
    }
    intr = sceKernelCpuSuspendIntr();
    g_wlanSwitchMsg[2] = 0x80000006;
    if ((g_wlanSwitchMsg[6] & 1) == 0) {
        g_wlanSwitchMsg[6] = 3;
        sceKernelSendMbx(ctx->mbx, g_wlanSwitchMsg);
    }
    sceKernelCpuResumeIntr(intr);
    ctx->flags &= ~0x4000u;
    return 0;
}

static __attribute__((noipa)) s32 sub_4f7c(void *ctxp, void *reqp)
{
    u8 *ctx = (u8 *)ctxp;
    u8 *req = (u8 *)reqp;
    u32 *buf = (u32 *)wlanAllocateBuf((WlanContext *)ctx, 88);
    s32 cmd = *(s32 *)(req + 4);
    s32 ret;

    memset(buf, 0, 88);

    if (cmd == 1) {
        static const u32 subValue[4] = { 0, 1, 2, 3 };
        static const u32 subLen[4] = { 0, 5, 13, 16 };
        s32 i;

        buf[0] = 1;
        buf[1] = *(u32 *)(req + 8);
        for (i = 0; i < 4; i++) {
            u8 *re = req + i * 20;
            u8 *be = (u8 *)buf + i * 20;
            u32 t = *(u32 *)(re + 12);

            if (t < 4) {
                *(u32 *)(be + 8) = subValue[t];
                memcpy(be + 12, re + 16, subLen[t]);
            }
        }
        ret = wlanHwDispatch(*(void **)(ctx + 388), 14, buf);
    } else if (cmd == 2) {
        s32 sub = *(s32 *)(req + 156);

        if (sub == 4 || sub == 8) {
            u32 arg = 1;
            ret = wlanHwDispatch(*(void **)(ctx + 388), 1027, &arg);
        } else {
            ret = 0x8041D05;
        }
    } else if (cmd == 0) {
        buf[0] = 0;
        ret = wlanHwDispatch(*(void **)(ctx + 388), 14, buf);
    } else {
        ret = 0x8041D04;
    }

    sub_8bd4(ctx);
    return ret;
}

/*
 * 0x3448: arm the 200 ms maintenance alarm. On first call (ctx+0x1DC still
 * zero) it clears the alarm message packet, registers sub_402c via
 * sceKernelSetAlarm, stores the alarm id at ctx+0x1DC and the packet pointer at
 * ctx+0x1E0. ctx+0x1E4 is always cleared.
 */
static __attribute__((noipa)) void sub_3448(void *common)
{
    u8 *ctx = (u8 *)common;
    SceUID alarm;

    if (*(SceUID *)(ctx + 0x1DC) != 0) {
        *(s32 *)(ctx + 0x1E4) = 0;
        return;
    }

    g_wlanAlarmMsg[0] = 0;
    g_wlanAlarmMsg[1] = 0;
    g_wlanAlarmMsg[2] = 0;
    g_wlanAlarmMsg[3] = 0;
    g_wlanAlarmMsg[4] = 0;
    g_wlanAlarmMsg[5] = 0;
    g_wlanAlarmMsg[6] = 0;
    g_wlanAlarmMsg[7] = 0;
    g_wlanAlarmMsg[8] = 0;

    alarm = sceKernelSetAlarm(0x30D40, sub_402c, common);
    if (alarm < 0) {
        *(SceUID *)(ctx + 0x1DC) = 0;
    } else {
        *(SceUID *)(ctx + 0x1DC) = alarm;
        *(void **)(ctx + 0x1E0) = g_wlanAlarmMsg;
    }

    *(s32 *)(ctx + 0x1E4) = 0;
}

/*
 * 0x402c: periodic alarm handler (200 ms reschedule). While a pending message
 * packet is parked at ctx+0x1E0 and not yet queued (status bit 0 clear), it
 * stamps the packet header (type 0x80000012, status 3) and posts it to the
 * driver mailbox under interrupts-off. Twin of sub_4cf0.
 */
static __attribute__((noipa)) SceUInt sub_402c(void *common)
{
    u8 *ctx = (u8 *)common;
    u32 *msg = *(u32 **)(ctx + 0x1E0);
    s32 flags;

    flags = sceKernelCpuSuspendIntr();
    if (msg != NULL && (msg[6] & 1) == 0) {
        msg[2] = 0x80000012;
        msg[6] = 3;
        sceKernelSendMbx(*(SceUID *)(ctx + 0x174), msg);
    }
    sceKernelCpuResumeIntr(flags);
    return 0x30D40;
}

static SceUInt sub_4cf0(void *common)
{
    u8 *ctx = (u8 *)common;
    s32 flags;
    SceUID thid;

    *(s32 *)(ctx + 0x1C8) = 0;
    flags = sceKernelCpuSuspendIntr();
    g_wlanSwitchMsg[2] = 0x80000007;
    if ((g_wlanSwitchMsg[6] & 1) == 0) {
        g_wlanSwitchMsg[6] = 3;
        sceKernelSendMbx(*(SceUID *)(ctx + 0x174), g_wlanSwitchMsg);
    }
    sceKernelCpuResumeIntr(flags);
    thid = *(SceUID *)(ctx + 0x16C);
    if (thid > 0)
        sceKernelTerminateThread(thid);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Aliased exports (same code address in retail, exported under a second     */
/* NID in sceWlanDrv_driver / across libs).                                  */
/* ------------------------------------------------------------------------- */

s32 sceWlanDevInit(SceSize args, void *argp) __attribute__((alias("module_start")));
s32 sceWlanDrv_driver_1C18F5FE(void) __attribute__((alias("sceWlanDevAttach")));
void sceWlanDrv_driver_8DF43D4C(void) __attribute__((alias("sceWlanDevDetach")));
s32 sceWlanDrv_driver_0CAB500F(s32, const void *) __attribute__((alias("sceWlanSetWakeUp")));
s32 sceWlanDrv_driver_58EDD140(s32, const void *) __attribute__((alias("sceWlanSetHostDiscover")));
s32 sceWlanDrv_driver_C4BCD411(s32, s32) __attribute__((alias("sceWlanDevSetGPIO")));
s32 sceWlanDrv_driver_67645D5F(s32) __attribute__((alias("sceWlanDevGetStateGPIO")));
s32 sceWlanDevEnd(SceSize, void *) __attribute__((alias("module_stop")));
s32 sceWlanDrv_driver_0387523A(void) __attribute__((alias("sceWlanDevIsPowerOn")));
s32 sceWlanDrv_driver_7C0EC2A9(void) __attribute__((alias("sceWlanDevIsGameMode")));
s32 sceWlanDrv_driver_ED79DCD4(void *) __attribute__((alias("sceWlanGPPrevEstablishActive")));
s32 sceWlanDrv_driver_60A078E9(void *, void *) __attribute__((alias("sceWlanGPGetOptData")));
s32 sceWlanDrv_driver_EEC2F8AB(s32, void *, u32) __attribute__((alias("sceWlanGPSend")));
s32 sceWlanDrv_driver_04DBA413(s32, void *, u32, void *) __attribute__((alias("sceWlanGPRecv")));
s32 sceWlanDrv_driver_02E66C38(SceUID) __attribute__((alias("sceWlanGPRegisterCallback")));
s32 sceWlanDrv_driver_54764A18(void) __attribute__((alias("sceWlanGPUnRegisterCallback")));
s32 sceWlanDrv_driver_5E3A5AD3(const void *) __attribute__((alias("sceWlanDrv_lib_81579D36")));
s32 sceWlanDrv_driver_B17481BB(s32) __attribute__((alias("sceWlanDrv_lib_5BAA1FE5")));
s32 sceWlanDrv_driver_F713143F(void *) __attribute__((alias("sceWlanDrv_lib_4C14BACA")));
s32 sceWlanDrv_driver_041810C3(const void *) __attribute__((alias("sceWlanDrv_lib_2D0FAE4E")));
s32 sceWlanDrv_driver_53F89D4E(void *) __attribute__((alias("sceWlanDrv_lib_56F467CA")));
s32 sceWlanDrv_driver_A082E6A2(void) __attribute__((alias("sceWlanDrv_lib_40B0AA4A")));
s32 sceWlanDrv_driver_561FD176(s32) __attribute__((alias("sceWlanDrv_lib_8D5F551B")));
s32 sceWlanDrv_driver_1AE1B369(s32) __attribute__((alias("sceWlanDrv_lib_1AE1B369")));
s32 sceWlanDrv_driver_4ADEA1CF(void) __attribute__((alias("sceWlanDrv_lib_4ADEA1CF")));
