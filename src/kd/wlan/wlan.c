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
 * Scaffolding stubs below are being replaced cluster by cluster with real,
 * disassembly-verified bodies; the final module carries no stubs.
 */

#include <common_imp.h>
#include <threadman_kernel.h>
#include <idstorage.h>
#include <interruptman.h>
#include <syscon.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <dmacman.h>
#include <net/psp_net_error.h>

SCE_MODULE_INFO("sceWlan_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                                          | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
                                          | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 9);
SCE_SDK_VERSION(SDK_VERSION);

/* Kernel imports not declared in the public uOFW headers. */
extern int sceKernelSendMbx(SceUID mbxId, void *msg);
extern int sceKernelTerminateThread(SceUID thid);
extern int sceKernelDeleteMbx(SceUID mbxid);

/*
 * sceNetIfhandle_driver imports (external library, no uOFW module yet; linked
 * against a local stub). Named by NID; the pair below register/unregister the
 * WLAN network interface embedded in the device context.
 */
extern s32 sceNetIfhandle_driver_54D1AEA1(void *iface);
extern s32 sceNetIfhandle_driver_C9344A59(void *iface);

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

/* Global device-context pointer (retail: single relocated global). */
static WlanContext *g_wlanCtx;

/*
 * System-event handler for suspend/resume power management. Registered by
 * module_start and torn down by module_stop.
 */
static SceSysEventHandler g_wlanSysEvent;

/*
 * Wake-up configuration parameters (40-byte module global). Filled by
 * sceWlanSetWakeUp from the caller's parameter block; consumed by the
 * suspend/resume power path.
 */
static u32 g_wakeUpParams[10];

/*
 * Host-discover configuration parameters (40-byte module global), mirror of
 * g_wakeUpParams for the host-discover feature.
 */
static u32 g_hostDiscoverParams[10];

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

/* ------------------------------------------------------------------------- */
/* Scaffolding - temporary stub bodies (replaced incrementally).             */
/* ------------------------------------------------------------------------- */

s32 module_start(SceSize args, void *argp);
s32 module_stop(SceSize args, void *argp);
s32 module_reboot_before(SceSize args, void *argp);

s32 module_start(SceSize args, void *argp)
{
    (void)args; (void)argp;
    return 0;
}

s32 sceWlanDevAttach(void)
{
    return 0;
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

    if (!pspK1StaBufOk(params, sizeof g_hostDiscoverParams)) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    for (i = 0; i < 10; i++)
        g_hostDiscoverParams[i] = 0;

    if (enable != 0) {
        if ((ctx->flags & 0x3000) != 0) {
            ctx->flags &= ~0x10000;
            pspSetK1(oldK1);
            return SCE_WLAN_ERROR_WRONG_STATE;
        }

        for (i = 0; i < 10; i++)
            g_hostDiscoverParams[i] = ((const u32 *)params)[i];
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

s32 sceWlanDevSetGPIO(s32 arg0, s32 arg1)
{
    (void)arg0; (void)arg1;
    return 0;
}

s32 sceWlanDevGetStateGPIO(void *arg0)
{
    (void)arg0;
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
 * Worker behind sceWlanDrv_lib_6D5C839E (a two-argument GameMode GP operation):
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

s32 sceWlanDrv_lib_6D5C839E(void *arg1, void *arg2)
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

s32 sceWlanDrv_driver_90E5530F(s32 arg0)
{
    (void)arg0;
    return 0;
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
 * Read back the GameMode send-throttle parameters configured by 325F7172.
 * Kernel-only (no K1 guard). Rejects null out-pointers.
 */
s32 sceWlanDrv_driver_B6A9700D(u32 *outCount, u32 *outBase)
{
    if (outCount == NULL || outBase == NULL)
        return SCE_WLAN_ERROR_INVALID_PARAM;

    *outCount = g_gpThrottleCount;
    *outBase = g_gpThrottleBase;
    return 0;
}

/*
 * Configure the GameMode send-throttle: a modulus (count, must be < 101) and a
 * window length in seconds (base). The GFSR pool is lazily seeded from the system
 * clock on the first call. The live parameter swap and the deadline reset run
 * with interrupts disabled. Kernel-only.
 */
s32 sceWlanDrv_driver_325F7172(u32 count, u32 base)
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
/* Aliased exports (same code address in retail, exported under a second     */
/* NID in sceWlanDrv_driver / across libs).                                  */
/* ------------------------------------------------------------------------- */

s32 sceWlanDrv_driver_A9E6A56D(SceSize args, void *argp) __attribute__((alias("module_start")));
s32 sceWlanDrv_driver_1C18F5FE(void) __attribute__((alias("sceWlanDevAttach")));
void sceWlanDrv_driver_8DF43D4C(void) __attribute__((alias("sceWlanDevDetach")));
s32 sceWlanDrv_driver_0CAB500F(s32, const void *) __attribute__((alias("sceWlanSetWakeUp")));
s32 sceWlanDrv_driver_58EDD140(s32, const void *) __attribute__((alias("sceWlanSetHostDiscover")));
s32 sceWlanDrv_driver_C4BCD411(s32, s32) __attribute__((alias("sceWlanDevSetGPIO")));
s32 sceWlanDrv_driver_67645D5F(void *) __attribute__((alias("sceWlanDevGetStateGPIO")));
s32 sceWlanDrv_driver_EE744B5C(SceSize, void *) __attribute__((alias("module_stop")));
s32 sceWlanDrv_driver_0387523A(void) __attribute__((alias("sceWlanDevIsPowerOn")));
s32 sceWlanDrv_driver_7C0EC2A9(void) __attribute__((alias("sceWlanDevIsGameMode")));
s32 sceWlanDrv_driver_ED79DCD4(void *) __attribute__((alias("sceWlanGPPrevEstablishActive")));
s32 sceWlanDrv_driver_60A078E9(void *, void *) __attribute__((alias("sceWlanDrv_lib_6D5C839E")));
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
