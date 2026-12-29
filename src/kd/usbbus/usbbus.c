/* Copyright (C) The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * uofw/src/kd/usbbus/usbbus.c
 *
 * sceUSB_Driver - USB bus driver (usb.prx).
 *
 * The USB bus driver manages the registered USB protocol drivers and presents
 * the PSP to the USB host as a single USB device. It exports four libraries:
 *   - sceUsb / sceUsb_driver : the USB manager API (activate/start/state/...)
 *   - sceUsbBus_driver       : the bus-driver API used by protocol drivers
 *                              (request queueing, endpoint stalls, accessory
 *                              host-power helpers)
 *   - sceUsbSer              : a single exported variable
 *
 * Reverse engineered from the retail 6.60 kd/usb.prx.
 */

#include <common_imp.h>
#include <interruptman.h>
#include <sysmem_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_utils_kernel.h>
#include <threadman_kernel.h>
#include <usbbus.h>

SCE_MODULE_INFO("sceUSB_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                                 | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
                                 | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 10);
SCE_SDK_VERSION(SDK_VERSION);

/* uOFW note: exact SCE names unknown, values verified from the usb.prx disassembly. */
#define SCE_ERROR_USB_ALREADY_DONE            0x80243001
#define SCE_ERROR_USB_INVALID_ARGUMENT        0x80243002
#define SCE_ERROR_USB_CALLBACK_IN_USE         0x80243003
#define SCE_ERROR_USB_DRIVER_NOT_FOUND        0x80243005
#define SCE_ERROR_USB_DRIVER_IS_SYSTEM        0x80243006
#define SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED  0x80243007
#define SCE_ERROR_USB_WAIT_TIMEOUT            0x80243008
#define SCE_ERROR_USB_WAIT_CANCELED           0x80243009

/*
 * A USB driver's interface selector (pspsdk UsbInterface). The public
 * usbbus.h references "struct UsbInterface *" but only defines the unrelated
 * "struct UsbInterfaces", so complete the type here. The bus driver reads the
 * interface number (-1 selects every interface) and the interface count.
 */
struct UsbInterface {
    /* 0x00 */ s32 interfaceNumber;
    /* 0x04 */ s32 alternateSetting;
    /* 0x08 */ s32 numInterfaces;
};

/*
 * Standard USB descriptors and the per-speed configuration block that a driver
 * hands over. These match the pspsdk layout; like struct UsbInterface they
 * belong in usbbus.h and are kept here until the header is completed. The bus
 * driver validates them in sceUsbStart.
 */
struct DeviceDescriptor {
    /* 0x00 */ u8  bLength;
    /* 0x01 */ u8  bDescriptorType;
    /* 0x02 */ u16 bcdUSB;
    /* 0x04 */ u8  bDeviceClass;
    /* 0x05 */ u8  bDeviceSubClass;
    /* 0x06 */ u8  bDeviceProtocol;
    /* 0x07 */ u8  bMaxPacketSize;
    /* 0x08 */ u16 idVendor;
    /* 0x0A */ u16 idProduct;
    /* 0x0C */ u16 bcdDevice;
    /* 0x0E */ u8  iManufacturer;
    /* 0x0F */ u8  iProduct;
    /* 0x10 */ u8  iSerialNumber;
    /* 0x11 */ u8  bNumConfigurations;
};

struct ConfigDescriptor {
    /* 0x00 */ u8  bLength;
    /* 0x01 */ u8  bDescriptorType;
    /* 0x02 */ u16 wTotalLength;
    /* 0x04 */ u8  bNumInterfaces;
    /* 0x05 */ u8  bConfigurationValue;
    /* 0x06 */ u8  iConfiguration;
    /* 0x07 */ u8  bmAttributes;
    /* 0x08 */ u8  bMaxPower;
};

struct EndpointDescriptor {
    /* 0x00 */ u8  bLength;
    /* 0x01 */ u8  bDescriptorType;
    /* 0x02 */ u8  bEndpointAddress;
    /* 0x03 */ u8  bmAttributes;
    /* 0x04 */ u16 wMaxPacketSize;
    /* 0x06 */ u8  bInterval;
};

/* A driver's confp / confp_hi point to one of these (pspsdk UsbConfiguration).
   The endpoint descriptors it points at are spaced 16 bytes apart. */
struct UsbConfiguration {
    /* 0x00 */ struct ConfigDescriptor *confDesc;
    /* 0x04 */ struct UsbInterfaces *interfaces;
    /* 0x08 */ struct InterfaceDescriptor *infp;
    /* 0x0C */ struct EndpointDescriptor *endp;
};

#define USB_ENDPOINT_DESC_STRIDE  16

/*
 * The USB controller's hardware register block (MMIO at 0xBD800000). Endpoints
 * have two register banks, each 0x20 bytes apart; the global registers follow.
 */
#define USB_HW_BASE          0xBD800000
#define USB_HW_GLOBAL        (USB_HW_BASE + 0x000)       /* bit6 busy, bit8 kick */
#define USB_HW_EP_A(ep)      (USB_HW_BASE + 0x000 + (ep) * 0x20)
#define USB_HW_EP_B(ep)      (USB_HW_BASE + 0x200 + (ep) * 0x20)
#define USB_HW_x404          (USB_HW_BASE + 0x404)       /* bit 0x400 forces the bus disconnect */
#define USB_HW_STATUS        (USB_HW_BASE + 0x408)       /* bit15 (0x8000) controller active */
#define USB_HW_DMA_ARM       (USB_HW_BASE + 0x40C)
#define USB_HW_DMA_FLAG      (USB_HW_BASE + 0x410)
#define USB_HW_REQ_START     (USB_HW_BASE + 0x414)
#define USB_HW_DMA_ENABLE    (USB_HW_BASE + 0x418)       /* per-endpoint enable bitmask */

/*
 * Per-endpoint software state that lives inside the control block. The bus
 * driver keeps a request queue and a hardware descriptor-ring entry for each
 * endpoint. These overlay the reserved regions of UsbBusCtrl and are reached
 * through the helpers below; their layout is pinned from the retail disassembly.
 */
typedef struct {
    /* 0x00 */ void *q0;
    /* 0x04 */ s32   active;     /* non-zero while the endpoint queue is primed */
    /* 0x08 */ s32   state;      /* endpoint state (128 configured, 255 halted) */
    /* 0x0C */ s32   q12;
    /* 0x10 */ struct UsbdDeviceReq *head;
    /* 0x14 */ struct UsbdDeviceReq *tail;
} UsbEpQueue;

typedef struct {
    /* 0x00 */ UsbEpQueue *ctx;  /* the endpoint's queue control block */
    /* 0x04 */ s32 r4;
    /* 0x08 */ s32 flags;        /* bit0 queued, bit3, bit5, bits6-7 (0xC0) busy */
    /* 0x0C */ s32 r12, r16, r20, r24, r28, r32;
} UsbEpRing;

#define USB_REQQ(ep)    (((UsbEpQueue *)((char *)&g_ctrl + 0x004))[ep])
#define USB_EPRING(ep)  (((UsbEpRing  *)((char *)&g_ctrl + 0x250))[ep])
#define USB_EP0RING     ((UsbEpRing  *)((char *)&g_ctrl + 0x394))
#define USB_PKT_READY   (*(u16 *)((char *)&g_ctrl + 0x472))
#define USB_EP0_PKT     (*(u16 *)((char *)&g_ctrl + 0x470))
#define USB_DMA_BUSY    (*(u16 *)((char *)&g_ctrl + 0x46E))  /* also: per-ep stall-pending bitmap */
/* Per-endpoint ClearFIFO-pending bitmap (one bit per endpoint). */
#define USB_CLEARFIFO_MASK (*(u16 *)((char *)&g_ctrl + 0x46C))

/* One completed-transfer descriptor the controller writes into the harvest
   ring: the DMA buffer address and the byte count it transferred. */
typedef struct {
    /* 0x00 */ void *buf;
    /* 0x04 */ s32   len;
} UsbDmaCompDesc;

/* Per-endpoint harvest cursor, laid out immediately after the epRing array.
   produced is the controller's write index, consumed the driver's read index,
   both into the descBase array of completion descriptors. */
typedef struct {
    /* 0x00 */ void          *d0;
    /* 0x04 */ s32            d4;
    /* 0x08 */ s32            produced;
    /* 0x0C */ s32            consumed;
    /* 0x10 */ UsbDmaCompDesc *descBase;
} UsbEpDma;

#define USB_DMACUR(ep)  (((UsbEpDma *)((char *)&g_ctrl + 0x3B8))[ep])

/* Ring memory pool, controller restart alarm and a hardware tag word, laid out
   after the per-endpoint harvest cursors; reached by absolute offset like the
   arrays above. */
#define USB_RING_FPL  (*(SceUID *)((char *)&g_ctrl + 0x474))
#define USB_ALARM_ID  (*(SceUID *)((char *)&g_ctrl + 0x478))
#define USB_HW_TAG    (*(u32 *)((char *)&g_ctrl + 0x47C))

/* Tachyon system-register block (distinct from the USB controller at 0xBD80xxxx). */
#define USB_TACHYON_CTRL  0xBC1000B8
#define USB_TACHYON_x240  0xBC100240

/* Pack a data buffer address into the hardware DMA descriptor word: bit30 is
   set for a cached (< 0x80000000) address, bits 0..28 hold the low address. */
#define USB_DESCWORD(d) \
    (((((u32)(d) >> 31) ^ 1u) << 30) | ((u32)(d) & 0x1FFFFFFF))

/*
 * The USB bus driver's global control block. A single instance lives in the
 * module's .data/.bss. Fields are named as they are identified; offsets that
 * are not yet understood are kept as reserved padding so that every known
 * field keeps the exact offset it has in the retail module.
 */
typedef struct {
    /* 0x000 */ struct UsbDriver *sysDriverList; /* head of the started-driver list: a driver
                                                    moves here from driverList while it is
                                                    started, and sceUsbbdUnregister rejects a
                                                    driver found here with DRIVER_IS_SYSTEM */
    u8  reserved_4[0xDC - 0x4];
    /* 0x0DC */ s32 started;                 /* non-zero once the bus driver is started */
    u8  reserved_e0[0xE4 - 0xE0];
    /* 0x0E4 */ s32 unkE4;                    /* connection state, checked by sub_3304 */
    /* 0x0E8 */ s32 unkE8;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0EC */ s32 unkEC;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0F0 */ s32 unkF0;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0F4 */ s32 totalInterfaces;         /* sum of the started drivers' interface counts */
    /* 0x0F8 */ s32 totalEndpoints;          /* sum of the started drivers' (endpoints - 1) */
    u8  reserved_fc[0x100 - 0xFC];
    /* 0x100 */ s32 unk100;                  /* non-zero once the 4th descriptor pool exists */
    u8  reserved_104[0x120 - 0x104];
    /* 0x120 */ s32 unk120;                  /* cleared on deactivate */
    u8  reserved_124[0x130 - 0x124];
    /* 0x130 */ s32 unk130;                  /* cleared on deactivate */
    u8  reserved_134[0x170 - 0x134];
    /* 0x170 */ SceUID sema;                 /* "SceUsb" semaphore */
    /* 0x174 */ SceUID evFlag;               /* USB state event flag */
    /* 0x178 */ SceUID fpl178;               /* descriptor memory pools, created on activate */
    /* 0x17C */ SceUID fpl17C;               /* and deleted on deactivate */
    /* 0x180 */ SceUID fpl180;
    /* 0x184 */ SceUID fpl184;
    /* 0x188 */ int (*busStartFunc)(int size, void *args); /* the bus driver's own start/stop */
    /* 0x18C */ int (*busStopFunc)(int size, void *args);  /* routines, installed by the HW engine */
    /* 0x190 */ s32 unk190;                  /* set to 1 at module start */
    /* 0x194 */ s32 chargingEnabled;         /* charging flag from sceUsbActivateWithCharging */
    /* 0x198 */ SceUID notifyCbId;           /* state-change callback UID, -1 when none */
    u8  reserved_19c[0x244 - 0x19c];
    /* 0x244 */ const char *gpsDebugName;    /* "USBGpsDebug_Driver" (init data) */
    u8  reserved_248[0x640 - 0x248];
    /* 0x640 */ struct UsbDriver *driverList; /* head of the registered driver list */
    /* 0x644 */ s32 accUseHostPower;         /* accessory host-power request flag */
    /* 0x648 */ void *acc648;
    /* 0x64c */ s32 accHostPowerStat;
    /* 0x650 */ s32 accAuthStat;             /* accessory authentication status */
    u8  reserved_654[0x6bc - 0x654];
    /* 0x6bc */ s32 gpsDebugFlag;            /* bit0 tracks the GPS-debug driver */
    u8  reserved_6c0[0x6c4 - 0x6c0];
} UsbBusCtrl;

static UsbBusCtrl g_ctrl = { .gpsDebugName = "USBGpsDebug_Driver" };

/* Empty reserved hook invoked at module start (retail: returns 0, no side effects).
   noipa keeps the (otherwise side-effect-free) call from being optimised away so the
   built code keeps the jal that retail emits. */
static s32 sub_5eb0(void) __attribute__((noipa));
/* Clears the accessory control word (retail sub_873c). */
static s32 sub_873c(void) __attribute__((noinline));
/* Another empty reserved hook, invoked (result ignored) from module_stop. */
static s32 sub_5eb8(void) __attribute__((noipa));
/* Reports whether the registered-driver list is empty; its result is ignored
   by the only caller (module_stop), so noipa keeps retail's jal. */
static s32 sub_874c(void) __attribute__((noipa));

// Subroutine module_start - Address 0x00002D48
s32 module_start(SceSize args __attribute__((unused)), void *argp __attribute__((unused)))
{
    SceUID sema = sceKernelCreateSema("SceUsb", 1, 1, 1, NULL);
    if (sema < 0)
        return 1;
    g_ctrl.sema = sema;
    g_ctrl.notifyCbId = -1;
    g_ctrl.unk190 = 1;
    sub_5eb0();
    sub_873c();
    return 0;
}

// Subroutine sub_5eb0 - Address 0x00005EB0
static s32 sub_5eb0(void)
{
    return 0;
}

// Subroutine sub_873c - Address 0x0000873C
static s32 sub_873c(void)
{
    g_ctrl.driverList = NULL;
    return 0;
}

// Subroutine sub_5EB8 - Address 0x00005EB8
static s32 sub_5eb8(void)
{
    return 0;
}

// Subroutine sub_874C - Address 0x0000874C
static s32 sub_874c(void)
{
    return (g_ctrl.driverList == NULL) ? 0 : -1;
}

// Subroutine module_stop - Address 0x00002DB0
s32 module_stop(SceSize args __attribute__((unused)), void *argp __attribute__((unused)))
{
    if (sceKernelWaitSema(g_ctrl.sema, 1, NULL) < 0)
        return SCE_KERNEL_STOP_FAIL;
    if (g_ctrl.started == 1) {
        sceKernelSignalSema(g_ctrl.sema, 1);
        return SCE_KERNEL_STOP_FAIL;
    }
    sub_874c();
    sub_5eb8();
    sceKernelDeleteSema(g_ctrl.sema);
    g_ctrl.sema = 0;
    return SCE_KERNEL_STOP_SUCCESS;
}

// Subroutine module_reboot_phase - Address 0x00002E30
s32 module_reboot_phase(s32 argc, void *argp __attribute__((unused)))
{
    if (argc == 1)
        sceKernelSignalSema(g_ctrl.sema, 1);
    else if (argc == 2)
        sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    return 0;
}

// Subroutine sceUsbGetState - Address 0x00002F40 - Export 0xC21645A4
s32 sceUsbGetState(void)
{
    return g_ctrl.unkE8 | g_ctrl.unkEC | g_ctrl.unkF0;
}

/*
 * Worker shared by sceUsbWaitState and sceUsbWaitStateCB. Waits on the USB
 * state event flag until the requested state bits are reached (or the timeout
 * elapses / the wait is cancelled) and returns the current USB state.
 *
 * In SCE_EVENT_WAITAND mode (waitMode == 0) the requested bit pattern is
 * validated: at most one bit may be set in each of the low four nibbles, and
 * bit 0x100 is mutually exclusive with bits 0x6.
 */
// Subroutine sub_3150 - Address 0x00003150
static s32 usbWaitState(u32 waitState, u32 waitMode, SceUInt *timeout, s32 isCb)
    __attribute__((noinline));
static s32 usbWaitState(u32 waitState, u32 waitMode, SceUInt *timeout, s32 isCb)
{
    s32 oldK1;
    s32 ret;

    if (g_ctrl.started == 0)
        return SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;

    oldK1 = pspShiftK1();

    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT;
    }
    if (!pspK1StaBufOk(timeout, sizeof(SceUInt))) {
        pspSetK1(oldK1);
        return SCE_ERROR_KERNEL_ILLEGAL_ADDR;
    }

    if (waitMode == 0) {
        u32 bits = waitState;
        s32 grp;

        for (grp = 0; grp < 4; grp++) {
            s32 cnt = 0;
            s32 i;

            for (i = 0; i < 4; i++) {
                cnt += (s32)(bits & 1);
                bits >>= 1;
            }
            if (cnt >= 2) {
                pspSetK1(oldK1);
                return SCE_ERROR_USB_INVALID_ARGUMENT;
            }
        }
        if ((waitState & 0x100) && (waitState & 0x6)) {
            pspSetK1(oldK1);
            return SCE_ERROR_USB_INVALID_ARGUMENT;
        }
    }

    if (isCb)
        ret = sceKernelWaitEventFlagCB(g_ctrl.evFlag, waitState, waitMode, NULL, timeout);
    else
        ret = sceKernelWaitEventFlag(g_ctrl.evFlag, waitState, waitMode, NULL, timeout);

    if (ret < 0) {
        pspSetK1(oldK1);
        if ((u32)ret == SCE_ERROR_KERNEL_WAIT_TIMEOUT)
            return SCE_ERROR_USB_WAIT_TIMEOUT;
        if ((u32)ret == SCE_ERROR_KERNEL_WAIT_CANCELLED)
            return SCE_ERROR_USB_WAIT_CANCELED;
        return ret;
    }

    pspSetK1(oldK1);
    return g_ctrl.unkE8 | g_ctrl.unkEC | g_ctrl.unkF0;
}

// Subroutine sceUsbWaitState - Address 0x00002F90 - Export 0x5BE0E002
s32 sceUsbWaitState(u32 waitState, u32 waitMode, SceUInt *timeout)
{
    return usbWaitState(waitState, waitMode, timeout, 0);
}

// Subroutine sceUsbWaitStateCB - Address 0x00002FAC - Export 0x616F2B61
s32 sceUsbWaitStateCB(u32 waitState, u32 waitMode, SceUInt *timeout)
{
    return usbWaitState(waitState, waitMode, timeout, 1);
}

// Subroutine sceUsbWaitCancel - Address 0x00002FC8 - Export 0x1C360735
s32 sceUsbWaitCancel(void)
{
    s32 oldK1;

    if (g_ctrl.started == 0)
        return SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    oldK1 = pspShiftK1();
    sceKernelCancelEventFlag(g_ctrl.evFlag, g_ctrl.unkE8 | g_ctrl.unkEC | g_ctrl.unkF0, NULL);
    pspSetK1(oldK1);
    return 0;
}

/*
 * Register a callback that is notified whenever the USB connection state
 * changes. Only one callback may be registered at a time; the callback is
 * notified immediately with the current state. Exported from sceUsb as
 * 0x8BFC3DE8 and from sceUsb_driver as 0x9A1DE1D5. (Inferred name.)
 */
// Subroutine sceUsb_8BFC3DE8 - Address 0x00000448
s32 sceUsb_8BFC3DE8(SceUID cbid)
{
    SceSysmemUidCB *cb;
    s32 oldK1;
    s32 intr;
    s32 ret;

    oldK1 = pspShiftK1();

    if (sceKernelGetThreadmanIdType(cbid) != SCE_KERNEL_TMID_Callback) {
        pspSetK1(oldK1);
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    }
    if (sceKernelGetUIDcontrolBlock(cbid, &cb) != 0
        || (pspK1IsUserMode() && (cb->attr & 0x2) == 0)) {
        pspSetK1(oldK1);
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    }

    intr = sceKernelCpuSuspendIntr();
    if (g_ctrl.notifyCbId < 0) {
        g_ctrl.notifyCbId = cbid;
        sceKernelNotifyCallback(cbid, g_ctrl.unkE8 | g_ctrl.unkEC | g_ctrl.unkF0);
        ret = 0;
    } else {
        ret = SCE_ERROR_USB_CALLBACK_IN_USE;
    }
    sceKernelCpuResumeIntr(intr);
    pspSetK1(oldK1);
    return ret;
}

/*
 * Unregister the state-change callback previously registered with
 * sceUsb_8BFC3DE8. Exported from sceUsb as 0x89DE0DC5 and from sceUsb_driver
 * as 0xC6418665. (Inferred name.)
 */
// Subroutine sceUsb_89DE0DC5 - Address 0x00000538
s32 sceUsb_89DE0DC5(SceUID cbid)
{
    s32 oldK1;
    s32 intr;
    s32 ret;

    oldK1 = pspShiftK1();
    if (cbid < 0) {
        pspSetK1(oldK1);
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    }

    intr = sceKernelCpuSuspendIntr();
    if (g_ctrl.notifyCbId == cbid) {
        g_ctrl.notifyCbId = -1;
        ret = 0;
    } else {
        ret = SCE_ERROR_USB_INVALID_ARGUMENT;
    }
    sceKernelCpuResumeIntr(intr);
    pspSetK1(oldK1);
    return ret;
}

/*
 * Request-queue / descriptor-ring engine. sceUsbbdReqSend queues a chain of
 * transfer requests onto an endpoint and kicks the hardware DMA.
 */

/* Mask off every endpoint that is not configured so the controller stops
   servicing it. */
// Subroutine sub_405c - Address 0x0000405C
static void sub_405c(void) __attribute__((noinline));
static void sub_405c(void)
{
    s32 i;

    for (i = 0; i < g_ctrl.totalEndpoints; i++)
        if (USB_REQQ(i).state != 128)
            HW(USB_HW_EP_B(i)) |= 0x80;
}

/* Stop DMA on an endpoint and drop it from the packet-ready bitmap. */
// Subroutine sub_4278 - Address 0x00004278
static void sub_4278(s32 ep) __attribute__((noinline));
static void sub_4278(s32 ep)
{
    UsbEpRing *r = (ep == 0) ? USB_EP0RING : &USB_EPRING(ep);
    s32 mask = 1 << ep;

    if ((r->flags & 1) == 0)
        return;
    r->flags &= ~1;
    HW(USB_HW_DMA_ENABLE) |= mask;
    if (ep == 0)
        USB_EP0_PKT = 0;
    if (r->ctx->active == 1) {
        USB_PKT_READY &= ~mask;
        if ((USB_PKT_READY & 0xffff) == 0)
            HW(USB_HW_DMA_FLAG) |= 0x20;
    }
}

/* Abort the endpoint's current transfer. */
// Subroutine sub_4424 - Address 0x00004424
static void sub_4424(s32 ep) __attribute__((noinline));
static void sub_4424(s32 ep)
{
    UsbEpRing *r = &USB_EPRING(ep);

    if ((r->flags & 1) == 0)
        return;
    r->flags &= ~8;
    HW(USB_HW_EP_B(ep)) |= 0x80;
    r->flags &= ~1;
}

/* Kick the hardware to start servicing the endpoint's queued request. */
// Subroutine sub_40b8 - Address 0x000040B8
static void sub_40b8(s32 ep) __attribute__((noinline));
static void sub_40b8(s32 ep)
{
    UsbEpRing *r = (ep == 0) ? USB_EP0RING : &USB_EPRING(ep);
    UsbEpQueue *ctx;

    if (r->flags & 0xC0) {
        sub_4278(ep);
        if (r->ctx->state == 255)
            sub_4424(ep);
        return;
    }
    if (r->flags & 1)
        return;

    if (ep == 0) {
        r->flags = 9;
        if (HW(USB_HW_GLOBAL) & 0x40)
            HW(USB_HW_GLOBAL) |= 0x100;
        if (HW(USB_HW_GLOBAL) & 0x40) {
            sub_405c();
            USB_EP0_PKT = 1;
        } else {
            HW(USB_HW_REQ_START) = 1;
            pspSync();
            HW(USB_HW_DMA_ENABLE) &= ~1;
        }
    } else {
        HW(USB_HW_REQ_START) = 1 << ep;
        if (HW(USB_HW_EP_A(ep)) & 0x40)
            HW(USB_HW_EP_A(ep)) |= 0x100;
        pspSync();
        HW(USB_HW_DMA_ENABLE) &= ~(1 << ep);
    }

    ctx = r->ctx;
    if (ctx->active == 1) {
        HW(USB_HW_DMA_ARM) = 32;
        pspSync();
        USB_PKT_READY |= (1 << ep);
        HW(USB_HW_DMA_FLAG) &= ~0x20;
    }
    r->flags |= 1;
}

/* The receive-side DMA harvest engine. These four routines form a mutually
   recursive cycle (4328 -> 4480 -> 27f4 -> 4328, plus 4328 -> 4930), so they
   are forward-declared together. */
static void sub_27f4(UsbEpQueue *ctx, s32 res) __attribute__((noinline));
static void sub_4328(s32 ep) __attribute__((noinline));
static s32  sub_4480(s32 ep) __attribute__((noinline));
static s32  sub_4930(UsbEpRing *r) __attribute__((noinline));

/* Program one hardware DMA descriptor for the endpoint and point the engine at
   it. Returns the number of bytes armed, or -1 when nothing can be armed. The
   active descriptor block ping-pongs between r16 and r20 (selected by r24), and
   ctx->q0 points at a block whose field 4 holds the hardware endpoint index. */
// Subroutine sub_4930 - Address 0x00004930
static s32 sub_4930(UsbEpRing *r)
{
    UsbEpQueue *ctx = r->ctx;
    s32 hwep = ((s32 *)ctx->q0)[1];
    u32 *desc = ((u32 **)((char *)r + 16))[r->r24];
    s32 q12 = ctx->q12;
    struct UsbdDeviceReq *head = ctx->head;
    s32 f = r->flags;
    s32 rem;
    s32 n;

    if (hwep == 0 && (f & 4)) {
        r->flags = f | 0x400;
        desc[0] &= ~0xF0000000u;
        *(u16 *)desc = 0;
        desc[0] |= 0x08000000;
        desc[2] = (u32)USB_DMACUR(0).d0 & 0x1FFFFFFF;
        HW(USB_HW_BASE + 0x214) = (u32)desc & 0x1FFFFFFF;
        return 0;
    }
    if (f & 0x400)
        return -1;
    if (head == NULL) {
        r->flags = f & ~8;
        HW(USB_HW_EP_B(hwep)) |= 0x80;
        return -1;
    }
    rem = head->size - head->recvsize;
    n = (q12 < rem) ? q12 : rem;
    if (n == 0 && head->unkc != 1)
        return 0;
    desc[0] &= ~0xF0000000u;
    *(u16 *)desc = 0;
    desc[0] |= 0x08000000;
    desc[2] = (u32)head->link + head->recvsize;
    HW(USB_HW_BASE + 0x214 + hwep * 0x20) = (u32)desc & 0x1FFFFFFF;
    r->flags = f | 0x400;
    return n;
}

/* Harvest the descriptors the controller has completed for the endpoint,
   coalescing physically contiguous full-size chunks, copying each request's
   payload out of the DMA buffer (with the matching cache maintenance) and
   completing requests as they fill. Returns 1 if the ring wrapped with work
   still queued, -1 if the ring was empty, 0 otherwise. */
// Subroutine sub_4480 - Address 0x00004480
static s32 sub_4480(s32 ep)
{
    UsbEpRing  *r = &USB_EPRING(ep);
    UsbEpDma   *cur = &USB_DMACUR(ep);
    UsbEpQueue *ctx = r->ctx;
    struct UsbdDeviceReq *req = ctx->head;
    s32 ret = 0;

    if (cur->produced == cur->consumed) {
        cur->produced = 0;
        cur->consumed = 0;
        r->flags &= ~0x10;
        return -1;
    }
    r->flags |= 0x20;
    if (req == NULL)
        goto finish;

    for (;;) {
        s32 idx = cur->consumed;
        UsbDmaCompDesc *d = &cur->descBase[idx];
        void *dst = (char *)req->data + req->recvsize;
        s32 len = d->len;

        if (len != 0) {
            void *src = d->buf;
            s32 total = len;
            s32 rem = req->size - req->recvsize;
            u32 s, lo, e;

            if (len == ctx->q12 && len < rem && cur->produced != idx + 1) {
                s32 k = idx + 1;
                UsbDmaCompDesc *nd = &cur->descBase[idx + 1];

                cur->consumed = k;
                for (;;) {
                    s32 nlen = nd->len;

                    len = nlen;
                    total += nlen;
                    if (!(nlen == ctx->q12 && total < rem))
                        break;
                    nd++;
                    k++;
                    if (cur->produced == k)
                        break;
                    cur->consumed = k;
                }
            }
            s = (u32)src;
            lo = s & ~0x3fu;
            e = (s + total - 1) | 0x3f;
            sceKernelDcacheInvalidateRange((void *)lo, (e + 1) - lo);
            sceKernelMemcpy(dst, src, total);
            if ((211 >> ((u32)dst >> 29)) & 1)
                sceKernelDcacheWritebackRange(dst, total);
            req->recvsize += total;
        }

        if (!(req->recvsize < req->size && len >= ctx->q12)) {
            sub_27f4(ctx, 0);
            if (ep == 0) {
                r->flags |= 8;
                HW(USB_HW_GLOBAL) |= 0x100;
                if (HW(USB_HW_GLOBAL) & 0x40) {
                    sub_405c();
                    USB_EP0_PKT = 2;
                }
            }
            req = ctx->head;
        }

        if (cur->produced == cur->consumed + 1) {
            cur->produced = 0;
            cur->consumed = 0;
            r->flags &= ~0x10;
            if (ctx->head != NULL)
                ret = 1;
            goto finish;
        }
        cur->consumed = cur->consumed + 1;
        if (req == NULL)
            goto finish;
    }

finish:
    r->flags &= ~0x20;
    return ret;
}

/* Complete the request at the head of the endpoint queue: unlink it, re-arm the
   hardware for the next request in the chain, store the final result code, bill
   the transferred byte count and fire the driver's completion callback. */
// Subroutine sub_27f4 - Address 0x000027F4
static void sub_27f4(UsbEpQueue *ctx, s32 res)
{
    struct UsbdDeviceReq *req = ctx->head;
    struct UsbdDeviceReq *next;
    struct UsbEndpoint *endp;
    void *cb;
    s32 total;

    if (req == NULL)
        return;
    next = (struct UsbdDeviceReq *)req->unk1c;
    if (next == NULL) {
        ctx->tail = NULL;
        ctx->head = NULL;
        if (g_ctrl.unkE8 == 512 && g_ctrl.unkE4 != 32) {
            if (req->size != 0)
                sub_4278(req->endp->busEndpNumber);
            else
                sub_4424(req->endp->busEndpNumber);
        }
        if (res == -2)
            res = -3;
    } else {
        ctx->head = next;
        if (g_ctrl.unkE8 == 512 && g_ctrl.unkE4 != 32 && res != -2) {
            if (next->retcode == 2)
                sub_4328(req->endp->busEndpNumber);
            else
                sub_40b8(req->endp->busEndpNumber);
        }
    }
    req->retcode = res;
    endp = req->endp;
    total = endp->transferred + req->recvsize;
    cb = req->func;
    req->unk1c = 0;
    if (cb != NULL)
        ((void (*)(struct UsbdDeviceReq *))cb)(req);
    else
        endp->transferred = total;
}

/* Try to arm the endpoint for the next receive: clear any error, harvest what
   the controller already finished, program the next descriptor and poke the
   hardware when the engine is idle. */
// Subroutine sub_4328 - Address 0x00004328
static void sub_4328(s32 ep)
{
    UsbEpRing *r = &USB_EPRING(ep);
    s32 f = r->flags;

    if (f & 0x20)
        return;
    if (f & 0xC0) {
        sub_4424(ep);
        return;
    }
    if (f & 0x400)
        return;
    if (f & 0x10) {
        if (sub_4480(ep) == 0)
            return;
    }
    if (sub_4930(r) < 0)
        return;
    if (r->flags & 1)
        return;
    r->flags |= 8;
    if (USB_DMA_BUSY == 0 && USB_EP0_PKT == 0)
        HW(USB_HW_EP_B(ep)) |= 0x100;
    r->flags |= 1;
}

/* Validate a request chain against the current bus state and the endpoint.
   Returns 0 if the whole chain may be queued, otherwise a USB error. */
// Subroutine sub_3304 - Address 0x00003304
static s32 sub_3304(struct UsbdDeviceReq *req) __attribute__((noinline));
static s32 sub_3304(struct UsbdDeviceReq *req)
{
    struct UsbdDeviceReq *p;
    s32 ep;

    if (g_ctrl.unkE8 != 512 || g_ctrl.unkEC != 32 || g_ctrl.unkF0 == 4
        || g_ctrl.unkE4 == 32)
        return SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    if (req == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    if (((0x220202 >> (((u32)req->data >> 27) & 0x1f)) & 1) == 0)
        return SCE_ERROR_USB_INVALID_ARGUMENT;

    ep = req->endp->busEndpNumber;
    for (p = req; p != NULL; p = (struct UsbdDeviceReq *)p->unk1c) {
        if (p->endp->busEndpNumber != ep)
            return SCE_ERROR_USB_INVALID_ARGUMENT;
        if (p->retcode > 0)
            return SCE_ERROR_USB_ALREADY_DONE;
        if (p->size == 0 && p->unkc == 0)
            return SCE_ERROR_USB_INVALID_ARGUMENT;
    }
    return 0;
}

// Subroutine sceUsbbdReqSend - Address 0x00002328 - Export 0x23E51D8F
int sceUsbbdReqSend(struct UsbdDeviceReq *req)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sub_3304(req);
    if (ret >= 0) {
        s32 ep = req->endp->busEndpNumber;
        UsbEpQueue *q = &USB_REQQ(ep);
        struct UsbdDeviceReq *p;

        if (q->active == 0)
            req->unkc = 1;
        req->retcode = 1;
        req->link = (void *)USB_DESCWORD(req->data);
        req->recvsize = 0;
        if (q->tail == NULL) {
            q->head = req;
        } else {
            q->tail->unk1c = (s32)req;
        }
        for (p = req; p->unk1c != 0; ) {
            struct UsbdDeviceReq *n = (struct UsbdDeviceReq *)p->unk1c;

            if (q->active == 0)
                n->unkc = 1;
            p = n;
            p->recvsize = 0;
            p->link = (void *)USB_DESCWORD(p->data);
            p->retcode = 1;
        }
        q->tail = p;
        sub_40b8(ep);
    }
    sceKernelCpuResumeIntr(intr);
    return ret;
}

// Subroutine sceUsbbdReqRecv - Address 0x00002444 - Export 0x913EC15D
int sceUsbbdReqRecv(struct UsbdDeviceReq *req)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = sub_3304(req);
    if (ret >= 0) {
        s32 ep = req->endp->busEndpNumber;
        UsbEpQueue *q = &USB_REQQ(ep);
        struct UsbdDeviceReq *p;

        if (q->active == 0)
            req->unkc = 1;
        req->retcode = 2;
        req->link = (void *)USB_DESCWORD(req->data);
        req->recvsize = 0;
        if (q->tail == NULL) {
            q->head = req;
        } else {
            q->tail->unk1c = (s32)req;
        }
        for (p = req; p->unk1c != 0; ) {
            struct UsbdDeviceReq *n = (struct UsbdDeviceReq *)p->unk1c;

            if (q->active == 0)
                n->unkc = 1;
            p = n;
            p->recvsize = 0;
            p->link = (void *)USB_DESCWORD(p->data);
            p->retcode = 2;
        }
        q->tail = p;
        sub_4328(ep);
    }
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* Reclaim the descriptor the controller is working on so a pending request can
   be cancelled. For each of the endpoint's descriptor blocks the ownership bits
   (top two bits of the first word) say whether the controller still has it: if
   it is still owned (status 0) the block is handed back (|= 0xC0000000), the
   active buffer is swapped and the hardware is re-pointed at the other block; a
   finished block (status 3) is simply released. A block still mid-transfer
   (status 1/2) cannot be reclaimed, so the ring is flagged (0x100/0x200) and the
   function reports failure. Returns 0 when nothing is left in flight. */
// Subroutine sub_472c - Address 0x0000472C
static int sub_472c(s32 ep, s32 res) __attribute__((noinline));
static int sub_472c(s32 ep, s32 res)
{
    UsbEpRing *r = &USB_EPRING(ep);
    s32 flags = r->flags;
    s32 s1 = 0;
    s32 s5 = 0;
    UsbEpRing *r2;

    if (flags & 0x300) {
        r->flags = (res == -1) ? (flags | 0x100) : (flags | 0x200);
        return -1;
    }

    if (r->ctx->state != 128) {
        u32 *desc = ((u32 **)&r->r16)[r->r24];
        s32 intr = sceKernelCpuSuspendIntr();
        s32 other = (r->r24 == 0) ? 1 : 0;
        u32 d0 = desc[0];
        s32 status = (s32)(d0 >> 30);

        if (status == 0) {
            /* controller still owns it: reclaim and swap to the other block */
            desc[0] = d0 | 0xC0000000;
            r->flags &= ~0x400;
            HW(USB_HW_EP_B(ep) + 0x14) =
                (u32)(((u32 **)&r->r16)[other]) & 0x1FFFFFFF;
            r->r24 = other;
            s1 = 0;
        } else if (status == 3) {
            s1 = 0;
        } else {
            s1 = -1;
        }
        sceKernelCpuResumeIntrWithSync(intr);
        if (s1 == 0)
            r->flags &= ~0x300;
        else
            r->flags = (res == -1) ? (r->flags | 0x100) : (r->flags | 0x200);
    }

    /* ep0 cancels against the dedicated control ring; every other endpoint
       re-examines its own ring. */
    r2 = (ep != 0) ? r : USB_EP0RING;
    if (r2->ctx->state != 0) {
        u32 *desc2 = ((u32 **)&r2->r16)[0];
        u32 d0;
        s32 status;

        HW(USB_HW_EP_A(ep)) &= ~0x8;
        d0 = desc2[0];
        status = (s32)(d0 >> 30);
        if (status == 0) {
            desc2[0] = d0 | 0xC0000000;
            r2->flags &= ~0x400;
            s5 = 0;
            r2->flags &= ~0x300;
        } else if (status == 3) {
            s5 = 0;
            r2->flags &= ~0x300;
        } else {
            s5 = -1;
            r2->flags = (res == -1) ? (r2->flags | 0x100) : (r2->flags | 0x200);
        }
    }
    return s5 | s1;
}

/* Cancel every request queued on an endpoint. If the hardware DMA engine is
   live the in-flight descriptor is reclaimed first (sub_472c); if that fails the
   engine is busy and the request cannot be withdrawn. Otherwise each queued
   request is completed with -2 (cancelled). */
// Subroutine sub_26d4 - Address 0x000026D4
static int sub_26d4(s32 ep) __attribute__((noinline));
static int sub_26d4(s32 ep)
{
    UsbEpQueue *q = &USB_REQQ(ep);
    s32 intr = sceKernelCpuSuspendIntr();

    if (g_ctrl.unkE8 == 512 && g_ctrl.unkEC == 32 &&
        g_ctrl.unkF0 != 4 && g_ctrl.unkE4 != 32) {
        if (q->head != NULL) {
            if (sub_472c(ep, -2) != 0) {
                sceKernelCpuResumeIntr(intr);
                return SCE_ERROR_USB_DRIVER_IS_SYSTEM;
            }
            while (q->head != NULL)
                sub_27f4(q, -2);
        }
    } else {
        while (q->head != NULL)
            sub_27f4(q, -2);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Cancel a single queued request. If it is the head request the hardware may
   still own it, so it is reclaimed through sub_472c (when the DMA engine is
   live) before being completed; a request further down the chain is simply
   unlinked, billed and handed to its completion callback. */
// Subroutine sceUsbbdReqCancel - Address 0x00002564 - Export 0xCC57EC9D
int sceUsbbdReqCancel(struct UsbdDeviceReq *req)
{
    struct UsbEndpoint *endp;
    s32 ep;
    UsbEpQueue *q;
    struct UsbdDeviceReq *cur, *prev;
    s32 intr;

    if (req == NULL)
        return 0;
    endp = req->endp;
    if (endp == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    ep = endp->busEndpNumber;
    q = &USB_REQQ(ep);
    intr = sceKernelCpuSuspendIntr();

    cur = q->head;
    prev = cur;
    if (cur == NULL) {
        sceKernelCpuResumeIntr(intr);
        return 0;
    }
    while (cur != req) {
        prev = cur;
        cur = (struct UsbdDeviceReq *)cur->unk1c;
        if (cur == NULL)
            break;
    }
    if (cur == NULL) {
        sceKernelCpuResumeIntr(intr);
        return 0;
    }

    if (q->head == cur) {
        if (g_ctrl.unkE8 == 512 && g_ctrl.unkEC == 32 &&
            g_ctrl.unkF0 != 4 && g_ctrl.unkE4 != 32) {
            if (sub_472c(ep, -1) != 0) {
                sceKernelCpuResumeIntr(intr);
                return SCE_ERROR_USB_DRIVER_IS_SYSTEM;
            }
        }
        sub_27f4(q, -1);
    } else {
        endp = req->endp;
        req->retcode = -1;
        prev->unk1c = req->unk1c;
        endp->transferred += req->recvsize;
        req->unk1c = 0;
        if (req->func != NULL)
            ((void (*)(struct UsbdDeviceReq *))req->func)(req);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

// Subroutine sceUsbbdReqCancelAll - Address 0x00003094 - Export 0xC5E53685
int sceUsbbdReqCancelAll(struct UsbEndpoint *endp)
{
    if (endp == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    if (endp->busEndpNumber == 0)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    return sub_26d4(endp->busEndpNumber);
}

// Subroutine sceUsbbdAccessoryGetHostPowerStat - Address 0x00008A90 - Export 0x48CCE3C1
s32 sceUsbbdAccessoryGetHostPowerStat(void)
{
    return g_ctrl.accHostPowerStat;
}

// Subroutine sceUsbbdAccessoryUnuseHostPower - Address 0x00008A84 - Export 0x7B87815D
void sceUsbbdAccessoryUnuseHostPower(void)
{
    g_ctrl.accUseHostPower = 0;
}

// Subroutine sceUsbbdAccessoryGetAuthStat - Address 0x00008A5C - Export 0x8A3EB5D2
s32 sceUsbbdAccessoryGetAuthStat(void)
{
    return g_ctrl.accAuthStat;
}

// Subroutine sceUsbbdAccessoryUseHostPower - Address 0x00008A74 - Export 0x90B82F55
s32 sceUsbbdAccessoryUseHostPower(void)
{
    g_ctrl.accUseHostPower = 1;
    return 1;
}

// Subroutine sceUsbbdAccessoryAuthenticated - Address 0x00008A3C - Export 0xFBA2072B
s32 sceUsbbdAccessoryAuthenticated(void)
{
    if (g_ctrl.accUseHostPower != 0)
        g_ctrl.accAuthStat = 1;
    return 1;
}

/* Return the first driver in the list whose name matches, else NULL. */
// Subroutine sub_811c - Address 0x0000811C
static struct UsbDriver *usbFindDriver(struct UsbDriver *node, const char *name)
    __attribute__((noinline));
static struct UsbDriver *usbFindDriver(struct UsbDriver *node, const char *name)
{
    while (node != NULL) {
        if (strncmp(name, node->name, strlen(node->name)) == 0)
            return node;
        node = node->link;
    }
    return NULL;
}

/* Like usbFindDriver, but also report the matching driver's predecessor
   (NULL when the match is the list head) so the caller can unlink it. */
// Subroutine sub_817c - Address 0x0000817C
static struct UsbDriver *usbFindDriverPrev(struct UsbDriver *node,
                                           struct UsbDriver **prev,
                                           const char *name) __attribute__((noinline));
static struct UsbDriver *usbFindDriverPrev(struct UsbDriver *node,
                                           struct UsbDriver **prev,
                                           const char *name)
{
    *prev = NULL;
    while (node != NULL) {
        if (strncmp(name, node->name, strlen(node->name)) == 0)
            return node;
        *prev = node;
        node = node->link;
    }
    return NULL;
}

/* Append drv to the tail of the list headed by head. Returns the node drv was
   linked after, or NULL if the list was empty (drv becomes the new head). */
// Subroutine sub_81f0 - Address 0x000081F0
static struct UsbDriver *usbAppendDriver(struct UsbDriver *head, struct UsbDriver *drv)
    __attribute__((noinline));
static struct UsbDriver *usbAppendDriver(struct UsbDriver *head, struct UsbDriver *drv)
{
    struct UsbDriver *node;

    if (head == NULL) {
        drv->link = NULL;
        return NULL;
    }
    node = head;
    while (node->link != NULL)
        node = node->link;
    node->link = drv;
    drv->link = NULL;
    return node;
}

/* Track the GPS-debug driver: set bit 0 of gpsDebugFlag when it registers,
   clear it when it unregisters. */
// Subroutine sub_8d60 - Address 0x00008D60
static void usbSetGpsDebugFlag(const char *name, s32 unregistering)
    __attribute__((noinline));
static void usbSetGpsDebugFlag(const char *name, s32 unregistering)
{
    if (strncmp(name, g_ctrl.gpsDebugName, strlen(g_ctrl.gpsDebugName)) == 0) {
        if (unregistering)
            g_ctrl.gpsDebugFlag &= ~1;
        else
            g_ctrl.gpsDebugFlag |= 1;
    }
}

// Subroutine sceUsbbdRegister - Address 0x00008224 - Export 0xB1644BE7
int sceUsbbdRegister(struct UsbDriver *drv)
{
    struct UsbInterface *iface;
    s32 total;
    int ret;

    if (drv == NULL || drv->name == NULL
        || drv->start_func == NULL || drv->stop_func == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;

    iface = (struct UsbInterface *)drv->intp;
    if (iface->interfaceNumber < 0)
        total = iface->numInterfaces;
    else
        total = iface->interfaceNumber + iface->numInterfaces;
    if (total >= 9)
        return SCE_ERROR_USB_INVALID_ARGUMENT;

    if (sceKernelWaitSema(g_ctrl.sema, 1, NULL) < 0)
        return SCE_ERROR_USB_INVALID_ARGUMENT;

    if (usbFindDriver(g_ctrl.sysDriverList, drv->name) != NULL
        || usbFindDriver(g_ctrl.driverList, drv->name) != NULL) {
        ret = SCE_ERROR_USB_ALREADY_DONE;
    } else {
        if (usbAppendDriver(g_ctrl.driverList, drv) == NULL)
            g_ctrl.driverList = drv;
        usbSetGpsDebugFlag(drv->name, 0);
        ret = 0;
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    return ret;
}

// Subroutine sceUsbbdUnregister - Address 0x00008364 - Export 0xC1E2A540
int sceUsbbdUnregister(struct UsbDriver *drv)
{
    struct UsbDriver *prev;
    struct UsbDriver *found;
    int ret;

    if (drv == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;

    if (sceKernelWaitSema(g_ctrl.sema, 1, NULL) < 0)
        return SCE_ERROR_USB_INVALID_ARGUMENT;

    found = usbFindDriverPrev(g_ctrl.driverList, &prev, drv->name);
    if (found == NULL) {
        if (usbFindDriver(g_ctrl.sysDriverList, drv->name) != NULL)
            ret = SCE_ERROR_USB_DRIVER_IS_SYSTEM;
        else
            ret = SCE_ERROR_USB_DRIVER_NOT_FOUND;
    } else {
        if (prev == NULL)
            g_ctrl.driverList = found->link;
        else
            prev->link = found->link;
        usbSetGpsDebugFlag(drv->name, 1);
        ret = 0;
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    return ret;
}

/*
 * One entry of the list sceUsbGetDrvList fills in. The caller sets .size to
 * sizeof(struct UsbDriverName) on every entry; the bus driver rejects the
 * call otherwise. .flags marks where the driver came from (built-in vs
 * registered).
 */
struct UsbDriverName {
    /* 0x00 */ s32 size;          /* caller sets this to sizeof(struct UsbDriverName) */
    /* 0x04 */ char name[32];
    /* 0x24 */ u32 flags;         /* 1 = built-in driver, 2 = registered driver */
    /* 0x28 */ u32 reserved[2];
};

#define USB_DRV_STATE_ACTIVE      1   /* bus started, or a built-in driver */
#define USB_DRV_STATE_REGISTERED  2   /* bus stopped, or a registered driver */

// Subroutine sceUsbGetDrvState - Address 0x00007FE4 - Export 0x112CC951
int sceUsbGetDrvState(const char *name)
{
    s32 oldK1;
    int ret;

    if (name == NULL)
        return SCE_ERROR_INVALID_POINTER;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_ILLEGAL_CONTEXT;
    }
    if (!pspK1PtrOk(name) || !pspK1PtrOk(name + strlen(name))) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }

    if (strncmp(name, "USBBusDriver", 12) == 0)
        ret = (g_ctrl.started == 1) ? USB_DRV_STATE_ACTIVE : USB_DRV_STATE_REGISTERED;
    else if (usbFindDriver(g_ctrl.sysDriverList, name) != NULL)
        ret = USB_DRV_STATE_ACTIVE;
    else if (usbFindDriver(g_ctrl.driverList, name) != NULL)
        ret = USB_DRV_STATE_REGISTERED;
    else
        ret = SCE_ERROR_USB_DRIVER_NOT_FOUND;

    sceKernelSignalSema(g_ctrl.sema, 1);
    pspSetK1(oldK1);
    return ret;
}

/* Copy a driver name into one output entry, truncated to 31 chars + NUL. */
static void usbFillDrvName(struct UsbDriverName *out, const char *name, u32 flags)
{
    u32 n = strlen(name);

    if (n >= sizeof(out->name))
        n = sizeof(out->name) - 1;
    strncpy(out->name, name, n);
    out->name[n] = '\0';
    out->flags = flags;
}

// Subroutine sceUsbGetDrvList - Address 0x00007D80 - Export 0x4E537366
int sceUsbGetDrvList(u32 flags, struct UsbDriverName *list, int size)
{
    s32 oldK1;
    s32 count;
    s32 i;
    int ret;
    struct UsbDriver *drv;
    struct UsbDriverName *out;

    if (size > 0 && list == NULL)
        return SCE_ERROR_INVALID_POINTER;
    if ((flags & 3) == 0)
        return SCE_ERROR_INVALID_FLAG;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_ILLEGAL_CONTEXT;
    }
    if (!pspK1DynBufOk(list, size * (int)sizeof(struct UsbDriverName))) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }

    for (i = 0; i < size; i++) {
        if (list[i].size != (int)sizeof(struct UsbDriverName)) {
            pspSetK1(oldK1);
            return SCE_ERROR_INVALID_VALUE;
        }
    }

    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }

    count = 0;
    out = list;
    if (flags & 1) {
        for (drv = g_ctrl.sysDriverList; drv != NULL; drv = drv->link) {
            if (count < size)
                usbFillDrvName(out++, drv->name, 1);
            count++;
        }
    }
    if (flags & 2) {
        for (drv = g_ctrl.driverList; drv != NULL; drv = drv->link) {
            if (count < size)
                usbFillDrvName(out++, drv->name, 2);
            count++;
        }
    }

    /* Clear the entries past the ones that were filled (count stays the total). */
    for (i = count; i < size; i++) {
        out->name[0] = '\0';
        out->flags = 0;
        out++;
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    pspSetK1(oldK1);
    return count;
}

/*
 * Remap a driver name while the GPS-debug driver is active (gpsDebugFlag bit 0):
 * the accessory base driver is hidden (NULL, so start/stop skips it) and the
 * normal GPS driver is replaced by its debug variant. Otherwise the name passes
 * through unchanged.
 */
// Subroutine sub_8dec - Address 0x00008DEC
static const char *usbRemapGpsDebugName(const char *name) __attribute__((noinline));
static const char *usbRemapGpsDebugName(const char *name)
{
    if (g_ctrl.gpsDebugFlag == 0)
        return name;
    if ((g_ctrl.gpsDebugFlag & 1) == 0)
        return name;
    if (strncmp(name, "USBAccBaseDriver", 16) == 0)
        return NULL;
    if (strncmp(name, "USBGps_Driver", 13) == 0)
        return "USBGpsDebug_Driver";
    return name;
}

// Subroutine sceUsbStop - Address 0x00007B3C - Export 0xC2464FA0
int sceUsbStop(const char *name, u32 size, void *args)
{
    s32 oldK1;
    struct UsbDriver *prev;
    struct UsbDriver *found;
    int ret;

    if (name == NULL)
        return SCE_ERROR_INVALID_POINTER;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_ILLEGAL_CONTEXT;
    }
    if (!pspK1PtrOk(name) || !pspK1PtrOk(name + strlen(name))
        || !pspK1DynBufOk(args, size)) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }

    if (g_ctrl.unkE8 == 512) {
        ret = SCE_ERROR_USB_DRIVER_IS_SYSTEM;
    } else if (strncmp(name, "USBBusDriver", 12) == 0) {
        if (g_ctrl.started == 0) {
            ret = SCE_ERROR_USB_ALREADY_DONE;
        } else {
            ret = g_ctrl.busStopFunc(size, args);
            if (ret >= 0) {
                g_ctrl.started = 0;
                ret = 0;
            }
        }
    } else if (g_ctrl.started == 0) {
        ret = SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    } else {
        const char *drvName = usbRemapGpsDebugName(name);

        if (drvName == NULL) {
            ret = 0;
        } else {
            found = usbFindDriverPrev(g_ctrl.sysDriverList, &prev, drvName);
            if (found == NULL) {
                if (usbFindDriver(g_ctrl.driverList, drvName) != NULL)
                    ret = SCE_ERROR_USB_ALREADY_DONE;
                else
                    ret = SCE_ERROR_USB_DRIVER_NOT_FOUND;
            } else {
                ret = found->stop_func(size, args);
                if (ret >= 0) {
                    if (prev == NULL)
                        g_ctrl.sysDriverList = found->link;
                    else
                        prev->link = found->link;
                    if (usbAppendDriver(g_ctrl.driverList, found) == NULL)
                        g_ctrl.driverList = found;
                    g_ctrl.totalEndpoints -= found->endpoints - 1;
                    g_ctrl.totalInterfaces -= found->intp->numInterfaces;
                    ret = 0;
                }
            }
        }
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    pspSetK1(oldK1);
    return ret;
}

/*
 * Range-check a single descriptor field value against the USB limits that
 * apply to its type at the given speed (speed 2 selects the high-speed
 * limits). Returns 0 when the value is acceptable and non-zero otherwise.
 * The leading argument carries the endpoint address at the call sites but is
 * not used here. (retail sub_8668)
 *
 *   type 0  device bMaxPacketSize   : HS  64          FS  8 / 16 / 32 / 64
 *   type 1  (reserved sizes)        : HS  < 1025      FS  < 1024
 *   type 2  bulk wMaxPacketSize     : HS  512         FS  8 / 16 / 32 / 64
 *   type 3  wMaxPacketSize          : HS  < 1025      FS  < 65
 */
static int usbCheckDescValue(int endpoint __attribute__((unused)), int type,
                             int value, int speed) __attribute__((noinline));
static int usbCheckDescValue(int endpoint __attribute__((unused)), int type,
                             int value, int speed)
{
    int highSpeed = (speed == 2);

    switch (type) {
    case 0:
        if (highSpeed)
            return (value == 64) ? 0 : -1;
        break;
    case 1:
        return (value < (highSpeed ? 1025 : 1024)) ? 0 : -1;
    case 2:
        if (highSpeed)
            return (value == 512) ? 0 : -1;
        break;
    case 3:
        return (value < (highSpeed ? 1025 : 65)) ? 0 : -1;
    default:
        return -1;
    }

    /* type 0 or 2 at full speed */
    if (value == 8 || value == 16 || value == 32 || value == 64)
        return 0;
    return -1;
}

/*
 * Validate one speed's descriptor tree (device descriptor plus configuration:
 * config descriptor, interface list, and the 16-byte-spaced endpoint
 * descriptors). Returns 0 when the tree is consistent and -1 otherwise.
 * Called once for full speed and once for high speed by the descriptor
 * validator below.
 */
static int usbValidateDescTree(const struct DeviceDescriptor *dev,
                               const struct UsbConfiguration *cfg, int speed)
{
    const struct EndpointDescriptor *ep;
    int i;

    if (dev == NULL || cfg == NULL)
        return -1;
    if (usbCheckDescValue(0, 0, dev->bMaxPacketSize, speed) != 0)
        return -1;
    if (cfg->confDesc == NULL || cfg->interfaces == NULL)
        return -1;
    for (i = 0; i < cfg->confDesc->bNumInterfaces; i++) {
        if (cfg->interfaces[i].num >= 3)
            return -1;
    }
    if (cfg->infp == NULL)
        return -1;

    ep = cfg->endp;
    if (ep != NULL && ep->bLength != 0) {
        for (;;) {
            if (usbCheckDescValue(ep->bEndpointAddress & 0xf,
                                  ep->bmAttributes & 0x3,
                                  ep->wMaxPacketSize, speed) != 0)
                return -1;
            ep = (const struct EndpointDescriptor *)
                     ((const u8 *)ep + USB_ENDPOINT_DESC_STRIDE);
            if (ep->bLength == 0)
                break;
        }
    }
    return 0;
}

/*
 * Validate a driver's full-speed descriptor tree and, when the full-speed
 * device reports USB 2.0 or later and a high-speed tree is supplied, the
 * high-speed tree too. Returns 0 when the driver's descriptors are acceptable
 * and -1 otherwise. (retail sub_8440)
 */
static int usbValidateDescriptors(struct UsbDriver *drv) __attribute__((noinline));
static int usbValidateDescriptors(struct UsbDriver *drv)
{
    if (usbValidateDescTree(drv->devp, drv->confp, 1) < 0)
        return -1;

    if (drv->devp_hi == NULL)
        return (drv->confp_hi == NULL) ? 0 : -1;
    if (drv->confp_hi == NULL)
        return -1;
    if (((const struct DeviceDescriptor *)drv->devp)->bcdUSB < 512)
        return 0;

    return usbValidateDescTree(drv->devp_hi, drv->confp_hi, 2);
}

// Subroutine sceUsbStart - Address 0x000078B4 - Export 0xAE5DE6AF
int sceUsbStart(const char *name, u32 size, void *args)
{
    s32 oldK1;
    struct UsbDriver *prev;
    struct UsbDriver *found;
    int ret;

    if (name == NULL)
        return SCE_ERROR_INVALID_POINTER;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_ILLEGAL_CONTEXT;
    }
    if (!pspK1PtrOk(name) || !pspK1PtrOk(name + strlen(name))
        || !pspK1DynBufOk(args, size)) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }

    if (strncmp(name, "USBBusDriver", 12) == 0) {
        if (g_ctrl.started == 1) {
            ret = SCE_ERROR_USB_ALREADY_DONE;
        } else {
            ret = g_ctrl.busStartFunc(size, args);
            if (ret >= 0) {
                g_ctrl.started = 1;
                ret = 0;
            }
        }
    } else if (g_ctrl.started == 0) {
        ret = SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    } else if (g_ctrl.unkE8 == 512) {
        ret = SCE_ERROR_USB_DRIVER_IS_SYSTEM;
    } else {
        const char *drvName = usbRemapGpsDebugName(name);

        if (drvName == NULL) {
            ret = 0;
        } else {
            found = usbFindDriverPrev(g_ctrl.driverList, &prev, drvName);
            if (found == NULL) {
                if (usbFindDriver(g_ctrl.sysDriverList, drvName) != NULL)
                    ret = SCE_ERROR_USB_ALREADY_DONE;
                else
                    ret = SCE_ERROR_USB_DRIVER_NOT_FOUND;
            } else {
                ret = found->start_func(size, args);
                if (ret >= 0) {
                    if (usbValidateDescriptors(found) < 0) {
                        found->stop_func(0, NULL);
                        ret = SCE_ERROR_USB_INVALID_ARGUMENT;
                    } else {
                        if (prev == NULL)
                            g_ctrl.driverList = found->link;
                        else
                            prev->link = found->link;
                        if (usbAppendDriver(g_ctrl.sysDriverList, found) == NULL)
                            g_ctrl.sysDriverList = found;
                        if (found->intp->interfaceNumber < 0)
                            found->intp->interfaceNumber = -1;
                        g_ctrl.totalInterfaces += found->intp->numInterfaces;
                        g_ctrl.totalEndpoints += found->endpoints - 1;
                        ret = 0;
                    }
                }
            }
        }
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    pspSetK1(oldK1);
    return ret;
}

/* Re-arm the endpoint's active hardware descriptor: clear its status nibble and
   low 16 bits, set the "own" bit, point its link word at a completion-descriptor
   buffer and hand the descriptor's physical address to the controller. When arm
   is zero the harvest cursor is rewound (and clamped once it passes 16) and the
   descriptor at the current produce index is used. */
// Subroutine sub_4a88 - Address 0x00004A88
static void sub_4a88(UsbEpRing *r, s32 arm) __attribute__((noinline));
static void sub_4a88(UsbEpRing *r, s32 arm)
{
    UsbEpQueue *ctx = r->ctx;
    s32 hwep = ((s32 *)ctx->q0)[1];
    u32 *desc = ((u32 **)&r->r16)[r->r24];
    UsbEpDma *cur = &USB_DMACUR(hwep);
    s32 idx;

    if (arm) {
        idx = 0;
    } else {
        if (hwep == 0) {
            cur->produced = 0;
            cur->consumed = 0;
        }
        if (cur->produced >= 16) {
            cur->consumed = 0;
            cur->produced = 0;
        }
        idx = cur->produced;
    }

    desc[0] &= 0x0FFFFFFF;
    *(u16 *)desc = 0;
    desc[0] |= 0x08000000;
    desc[2] = (u32)cur->descBase[idx].buf & 0x1FFFFFFF;
    HW(USB_HW_EP_B(hwep) + 0x14) = (u32)desc & 0x1FFFFFFF;
    r->flags |= 0x400;
}

/* sceUsbbdClearFIFO worker: abort the endpoint's in-flight transfer, then either
   restart it (configured endpoint) or arm a fresh descriptor, depending on the
   controller's run state. Returns 0, or early-out 0 if already cleared. */
// Subroutine sub_3c10 - Address 0x00003C10
static s32 sub_3c10(s32 ep) __attribute__((noinline));
static s32 sub_3c10(s32 ep)
{
    UsbEpRing  *r = &USB_EPRING(ep);
    UsbEpQueue *ctx;
    s32 intr;

    if (!(g_ctrl.unkE8 == 512 && g_ctrl.unkEC == 32 && g_ctrl.unkF0 != 4))
        return SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;

    if ((USB_CLEARFIFO_MASK >> ep) & 1)
        return 0;

    r->flags |= 0x40;
    if (ep == 0)
        USB_EP0RING->flags |= 0x40;

    intr = sceKernelCpuSuspendIntr();
    ctx = r->ctx;
    if (sceUsbbdReqCancel(ctx->head) < 0) {
        sceKernelCpuResumeIntr(intr);
        return 0;
    }

    ctx = r->ctx;
    if (ctx->state == 128) {
        r->flags &= ~0x40;
        HW(USB_HW_EP_A(ep)) |= 0x2;
        if (ctx->head != NULL)
            sub_40b8(ep);
        sceKernelCpuResumeIntr(intr);
        return 0;
    }

    r->flags &= ~0x10;
    USB_DMACUR(ep).produced = 0;
    USB_DMACUR(ep).consumed = 0;

    if (HW(USB_HW_STATUS) & 0x8000) {
        UsbEpRing  *rr;
        UsbEpQueue *cc;

        if (ep == 0) {
            r->flags &= ~0x40;
            rr = USB_EP0RING;
            cc = rr->ctx;
        } else {
            rr = r;
            cc = ctx;
        }
        if (cc->state == 255)
            HW(USB_HW_EP_A(ep)) |= 0x2;
        rr->flags &= ~0x40;
        if (cc->head != NULL) {
            if (cc->head->retcode == 2)
                sub_4328(ep);
            else
                sub_40b8(ep);
        }
        sceKernelCpuResumeIntr(intr);
        return 0;
    }

    USB_CLEARFIFO_MASK |= (1 << ep);
    r->r12 = 16;
    if (USB_DMACUR(ep).descBase != NULL)
        sub_4a88(r, 1);
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* sceUsbbdStall worker: halt the endpoint. Mirrors sub_3c10 but marks it stalled
   across the whole bus (sub_405c masks every unconfigured endpoint) and drives
   the halt bits on both register banks. */
// Subroutine sub_3e34 - Address 0x00003E34
static s32 sub_3e34(s32 ep) __attribute__((noinline));
static s32 sub_3e34(s32 ep)
{
    UsbEpRing  *r = &USB_EPRING(ep);
    UsbEpQueue *ctx;
    s32 intr;

    if (!(g_ctrl.unkE8 == 512 && g_ctrl.unkEC == 32 && g_ctrl.unkF0 != 4))
        return SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;

    if ((USB_DMA_BUSY >> ep) & 1)
        return 0;

    r->flags |= 0x80;
    if (ep == 0)
        USB_EP0RING->flags |= 0x80;

    intr = sceKernelCpuSuspendIntr();
    ctx = r->ctx;
    if (sceUsbbdReqCancel(ctx->head) < 0) {
        sceKernelCpuResumeIntr(intr);
        return 0;
    }

    sub_405c();

    ctx = r->ctx;
    if (ctx->state != 128) {
        r->flags &= ~0x10;
        USB_DMACUR(ep).produced = 0;
        USB_DMACUR(ep).consumed = 0;
    }

    if (HW(USB_HW_STATUS) & 0x8000) {
        UsbEpRing  *rr;
        UsbEpQueue *cc;

        if (ctx->state != 128) {
            r->flags &= ~0x80;
            HW(USB_HW_EP_B(ep)) |= 0x1;
        }
        if (ep == 0) {
            rr = USB_EP0RING;
            cc = rr->ctx;
        } else {
            rr = r;
            cc = ctx;
        }
        if (cc->state != 0) {
            rr->flags &= ~0x80;
            HW(USB_HW_EP_A(ep)) |= 0x2;
            HW(USB_HW_EP_A(ep)) |= 0x1;
        }
        if (cc->head != NULL) {
            if (cc->head->retcode == 2)
                sub_4328(ep);
            else
                sub_40b8(ep);
        }
        sceKernelCpuResumeIntr(intr);
        return 0;
    }

    USB_DMA_BUSY |= (1 << ep);
    if (USB_DMACUR(ep).descBase != NULL)
        sub_4a88(r, 1);
    sceKernelCpuResumeIntr(intr);
    return 0;
}

// Subroutine sceUsbbdClearFIFO - Address 0x00005E04 - Export 0x951A24CC
int sceUsbbdClearFIFO(struct UsbEndpoint *endp)
{
    if (endp == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    if (endp->busEndpNumber == 0)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    return sub_3c10(endp->busEndpNumber);
}

// Subroutine sceUsbbdStall - Address 0x00005E48 - Export 0xE65441C1
int sceUsbbdStall(struct UsbEndpoint *endp)
{
    if (endp == NULL)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    if (endp->busEndpNumber == 0)
        return SCE_ERROR_USB_INVALID_ARGUMENT;
    return sub_3e34(endp->busEndpNumber);
}

/*
 * Imports from the lowio (sysreg/gpio), syscon and power kernel drivers used by
 * the activate/deactivate machinery. The reversed ones live in lowio_sysreg.h /
 * lowio_gpio.h / syscon.h / power_kernel.h; they and the raw-NID sysreg export
 * (psplibdoc calls it sceSysregUsbDplusOpen) are declared here until those
 * headers are wired in. Linked through the driver stub libraries added to the
 * module Makefile's LIBS.
 */
extern s32 sceSysregUsbResetEnable(void);
extern s32 sceSysregUsbResetDisable(void);
extern s32 sceSysregUsbQueryIntr(void);
extern s32 sceSysregUsbAcquireIntr(s32 arg);
extern s32 sceSysregGetTachyonVersion(void);
extern s32 sceSysregUsbBusClockEnable(void);
extern s32 sceSysregUsbBusClockDisable(void);
extern s32 sceSysregUsbClkEnable(s32 clk);
extern s32 sceSysregUsbClkDisable(s32 clk);
extern s32 sceSysreg_driver_9275DD37(void);   /* inferred: sceSysregUsbDplusOpen */
extern s32 sceGpioPortSet(s32 bits);
extern s32 sceGpioPortClear(s32 bits);
extern s32 sceGpioSetPortMode(s32 port, s32 mode);
extern s32 _sceSysconGetBaryonVersion(void);
extern s32 scePowerBatteryDisableUsbCharging(void);

/* Broadcast the current USB state (the OR of the three state words) to waiters
   on the event flag and to the registered state-change callback. */
// Subroutine sub_079C - Address 0x0000079C
static void sub_79c(void) __attribute__((noinline));
static void sub_79c(void)
{
    u32 state = (u32)g_ctrl.unkE8 | (u32)g_ctrl.unkEC | (u32)g_ctrl.unkF0;

    sceKernelClearEventFlag(g_ctrl.evFlag, 0);
    sceKernelSetEventFlag(g_ctrl.evFlag, state);
    sceKernelNotifyCallback(g_ctrl.notifyCbId, state);
}

/* Release host power through the attached accessory handler's own method. */
// Subroutine sub_8AFC - Address 0x00008AFC
static void sub_8afc(void) __attribute__((noinline));
static void sub_8afc(void)
{
    if (g_ctrl.accUseHostPower != 0 && g_ctrl.accHostPowerStat != 0) {
        (*(void (**)(void))((char *)g_ctrl.acc648 + 12))();
        g_ctrl.accHostPowerStat = 0;
    }
}

/* Enable or disable the USB controller's bus and function clocks. A specific
   Tachyon revision needs a control bit toggled in its system registers first
   and runs on clock domain 1 rather than 9. */
// Subroutine sub_58D8 - Address 0x000058D8
static void sub_58d8(s32 enable) __attribute__((noinline));
static void sub_58d8(s32 enable)
{
    s32 clk = 9;

    if ((sceSysregGetTachyonVersion() & 0xFFE00000) == 0x00800000) {
        s32 intr = sceKernelCpuSuspendIntr();
        if (enable != 0)
            HW(USB_TACHYON_x240) |= 0x40;
        else
            HW(USB_TACHYON_x240) &= ~0x40;
        sceKernelCpuResumeIntr(intr);
        clk = 1;
    }
    if (enable != 0) {
        sceSysregUsbBusClockEnable();
        sceSysregUsbClkEnable(clk);
    } else {
        sceSysregUsbBusClockDisable();
        sceSysregUsbClkDisable(clk);
    }
}

/* Stop the USB controller: drop host power, gate the clocks, and on the early
   Baryon revisions pull the external D+ pull-up down over GPIO. */
// Subroutine sub_35C4 - Address 0x000035C4
static void sub_35c4(void) __attribute__((noinline));
static void sub_35c4(void)
{
    s32 baryon;

    if (g_ctrl.unk190 == 0)
        return;
    sub_8afc();
    sub_58d8(0);
    baryon = (_sceSysconGetBaryonVersion() >> 16) & 0xFF;
    if ((u32)(baryon - 48) >= 2)
        return;
    HW(USB_TACHYON_CTRL) |= 1;
    sceGpioPortClear(4);
    sceGpioSetPortMode(2, 2);
}

/* Notify every started driver that the bus is going down: stop USB charging if
   it was enabled, then call each driver's detach entry. */
// Subroutine sub_22B0 - Address 0x000022B0
static void sub_22b0(void) __attribute__((noinline));
static void sub_22b0(void)
{
    struct UsbDriver *d;

    if (g_ctrl.chargingEnabled == 1)
        scePowerBatteryDisableUsbCharging();
    for (d = g_ctrl.sysDriverList; d != NULL; d = d->link) {
        if (d->detach != NULL)
            ((void (*)(void))d->detach)();
    }
}

/* Tear down the controller's interrupt sources; if the bus was still attached,
   force the disconnect bit first, then re-open the D+ line and assert reset. */
// Subroutine sub_38BC - Address 0x000038BC
static void sub_38bc(void) __attribute__((noinline));
static void sub_38bc(void)
{
    if (USB_ALARM_ID > 0) {
        sceKernelCancelAlarm(USB_ALARM_ID);
        USB_ALARM_ID = -1;
    }
    sceKernelDisableIntr(26);
    sceKernelDisableIntr(57);
    sceKernelDisableIntr(56);
    if (g_ctrl.unkEC == 32)
        HW(USB_HW_x404) |= 0x400;
    sceSysreg_driver_9275DD37();   /* inferred: sceSysregUsbDplusOpen */
    sceSysregUsbResetEnable();
}

/* Stop the controller and release its DMA ring pool. */
// Subroutine sub_5D4C - Address 0x00005D4C
static void sub_5d4c(void) __attribute__((noinline));
static void sub_5d4c(void)
{
    USB_HW_TAG = 0x3D090;
    sub_35c4();
    sceKernelDeleteFpl(USB_RING_FPL);
}

// Subroutine sceUsbDeactivate - Address 0x000002A8 - Export 0xC572A9C8
int sceUsbDeactivate(void)
{
    s32 oldK1;
    s32 intr;
    int ret;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT;
    }
    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }

    if (g_ctrl.started == 0) {
        ret = SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    } else if (g_ctrl.unkE8 == 256) {
        ret = SCE_ERROR_USB_ALREADY_DONE;
    } else {
        intr = sceKernelCpuSuspendIntr();
        g_ctrl.unkE8 = 256;
        if (g_ctrl.unkE4 == 16) {
            if (g_ctrl.unkEC == 32)
                sub_38bc();
            if (g_ctrl.unkF0 == 2) {
                s32 i;
                sub_22b0();
                for (i = 0; i < g_ctrl.totalEndpoints; i++)
                    sub_26d4(i);
            }
        }
        sub_5d4c();
        sceKernelDeleteFpl(g_ctrl.fpl184);
        sceKernelDeleteFpl(g_ctrl.fpl178);
        sceKernelDeleteFpl(g_ctrl.fpl17C);
        if (g_ctrl.unk100 != 0)
            sceKernelDeleteFpl(g_ctrl.fpl180);
        g_ctrl.unkF0 = 1;
        g_ctrl.unk120 = 0;
        g_ctrl.unk130 = 0;
        sub_79c();
        sceKernelCpuResumeIntr(intr);
        ret = 0;
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    pspSetK1(oldK1);
    return ret;
}

/* Clear the accessory authentication status. */
// Subroutine sub_8A68 - Address 0x00008A68
static void sub_8a68(void) __attribute__((noinline));
static void sub_8a68(void)
{
    g_ctrl.accAuthStat = 0;
}

/* Ask the attached accessory to turn host power on; counterpart of sub_8afc. */
// Subroutine sub_8AA8 - Address 0x00008AA8
static void sub_8aa8(void) __attribute__((noinline));
static void sub_8aa8(void)
{
    if (g_ctrl.accUseHostPower != 0 && g_ctrl.accHostPowerStat == 0) {
        (*(void (**)(void))((char *)g_ctrl.acc648 + 8))();
        g_ctrl.accHostPowerStat = 1;
    }
}

/* Start the USB controller: bring the clocks up and, on the early Baryon
   revisions, drive the external D+ pull-up up over GPIO. Counterpart of
   sub_35c4. */
// Subroutine sub_353C - Address 0x0000353C
static void sub_353c(void) __attribute__((noinline));
static void sub_353c(void)
{
    s32 baryon;

    if (g_ctrl.unk190 == 0)
        return;
    baryon = (_sceSysconGetBaryonVersion() >> 16) & 0xFF;
    if ((u32)(baryon - 48) < 2) {
        sceGpioSetPortMode(2, 0);
        sceGpioPortSet(4);
        HW(USB_TACHYON_CTRL) &= ~1;
    }
    sub_58d8(1);
    sub_8a68();
    sub_8aa8();
}

/* Release USB reset and re-arm the controller interrupt after a restart. */
// Subroutine sub_5D88 - Address 0x00005D88
static void sub_5d88(void) __attribute__((noinline));
static void sub_5d88(void)
{
    sceSysregUsbResetDisable();
    if (sceSysregUsbQueryIntr() & 4)
        sceSysregUsbAcquireIntr(4);
    pspSync();
    sceKernelEnableIntr(57);
}

// Subroutine sceUsbRestart - Address 0x000005C4 - Export 0xEDA8A020
int sceUsbRestart(int delay)
{
    s32 oldK1;
    s32 intr;
    int ret;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT;
    }
    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }

    if (g_ctrl.started == 0) {
        ret = SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    } else if (g_ctrl.unkE8 == 256) {
        ret = SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    } else {
        intr = sceKernelCpuSuspendIntr();
        g_ctrl.unkE8 = 256;
        if (g_ctrl.unkE4 == 16) {
            if (g_ctrl.unkEC == 32)
                sub_38bc();
            if (g_ctrl.unkF0 == 2) {
                s32 i;
                sub_22b0();
                for (i = 0; i < g_ctrl.totalEndpoints; i++)
                    sub_26d4(i);
            }
        }
        sub_35c4();
        g_ctrl.unkF0 = 1;
        g_ctrl.unkE8 = 512;
        sub_79c();
        g_ctrl.unkE8 = 256;
        sceKernelCpuResumeIntr(intr);
        sceKernelDelayThread(delay);
        intr = sceKernelCpuSuspendIntr();
        sub_353c();
        g_ctrl.unkE8 = 512;
        sub_79c();
        if (g_ctrl.unkEC == 32 && g_ctrl.unkE4 == 16)
            sub_5d88();
        sceKernelCpuResumeIntr(intr);
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    pspSetK1(oldK1);
    return ret;
}
