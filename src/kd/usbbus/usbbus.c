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
#include <sysmem_suspend_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <sysmem_utils_kernel.h>
#include <syscon.h>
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
#define SCE_ERROR_USB_DRIVER_ERROR            0x80243004 /* inferred: activate build/setup failure */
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
    /* 0x0C */ struct UsbInterfaces *interfaces; /* bus-driver internal back-pointer; the serializer
                   stores it here and the linearizer walks it. Belongs in usbbus.h at integration. */
};

struct EndpointDescriptor {
    /* 0x00 */ u8  bLength;
    /* 0x01 */ u8  bDescriptorType;
    /* 0x02 */ u8  bEndpointAddress;
    /* 0x03 */ u8  bmAttributes;
    /* 0x04 */ u16 wMaxPacketSize;
    /* 0x06 */ u8  bInterval;
    /* 0x08 */ void *extra;        /* class-specific trailing bytes (0 if none) */
    /* 0x0C */ s32   extraLength;
};

/*
 * The bus driver's internal interface descriptor. The public usbbus.h
 * struct InterfaceDescriptor is the 9-byte wire descriptor; a protocol driver
 * actually hands over this richer 24-byte form (the wire fields plus the
 * endpoint list and class-specific "extra" bytes). confp->infp and
 * UsbInterfaces.infp[] point at arrays of these. Kept local until the header
 * is completed at integration.
 */
struct UsbIfDesc {
    /* 0x00 */ u8  bLength;
    /* 0x01 */ u8  bDescriptorType;
    /* 0x02 */ u8  bInterfaceNumber;
    /* 0x03 */ u8  bAlternateSetting;
    /* 0x04 */ u8  bNumEndpoints;
    /* 0x05 */ u8  bInterfaceClass;
    /* 0x06 */ u8  bInterfaceSubClass;
    /* 0x07 */ u8  bInterfaceProtocol;
    /* 0x08 */ u8  iInterface;
    /* 0x0C */ struct EndpointDescriptor *endpoints;
    /* 0x10 */ void *extra;        /* class-specific trailing bytes (0 if none) */
    /* 0x14 */ s32   extraLength;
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
/* The suspend worker saves the pre-suspend value of unkF0 here. */
#define USB_SAVED_F0  (*(s32 *)((char *)&g_ctrl + 0x484))
/* The module's internal EP0 control-response request, overlaid on the pool-queue
   memory (its endp field is poolQueue.self). sub_2000 fills and sends it. */
#define USB_EP0_REQ   (*(struct UsbdDeviceReq *)((char *)&g_ctrl + 0x148))
/* Uncached pointer to the controller's DMA descriptor block (built by sub_598c);
   the bus-reset/configure path hands its physical address to the controller. */
#define USB_DMA_DESC0 (*(u32 **)((char *)&g_ctrl + 0x480))
/* Backing store for that descriptor block, overlaid on the reserved control-
   block region at g_ctrl+0x4C0: a 16-byte header descriptor (the one
   USB_DMA_DESC0 points at) followed by two ping-pong 16-byte descriptors for
   each of the ten endpoint rings. Built by sub_598c. */
#define USB_DESC_BLOCK ((char *)&g_ctrl + 0x4C0)

/* Tachyon system-register block (distinct from the USB controller at 0xBD80xxxx). */
#define USB_TACHYON_CTRL  0xBC1000B8
#define USB_TACHYON_x240  0xBC100240

/* Pack a data buffer address into the hardware DMA descriptor word: bit30 is
   set for a cached (< 0x80000000) address, bits 0..28 hold the low address. */
#define USB_DESCWORD(d) \
    (((((u32)(d) >> 31) ^ 1u) << 30) | ((u32)(d) & 0x1FFFFFFF))

/*
 * A small self-referencing control block the activate worker initialises just
 * before it creates the hardware ring pool (its exact role is managed by the
 * HW engine). Carved from reserved space; belongs with the rest of the control
 * block in usbbus.h at integration.
 */
typedef struct {
    /* 0x00 */ void *h0;
    /* 0x04 */ s32   h4;
    /* 0x08 */ s32   h8;
    /* 0x0C */ void *self;      /* set to point at this block */
    /* 0x10 */ s32   w10;
    /* 0x14 */ s32   w14;
    /* 0x18 */ s32   w18;       /* set to 1 */
    /* 0x1C */ s32   w1C;
    /* 0x20 */ s32   w20;
    /* 0x24 */ s32   w24;
    /* 0x28 */ s32   w28;
    /* 0x2C */ s32   w2C;
} UsbPoolQueue;

/*
 * An accessory host-power back-end. Two instances are embedded in the control
 * block: one drives host power over a GPIO line (used when the connector has no
 * external power source), the other over syscon (used when it does). sub_89CC
 * selects one into g_ctrl.accBackend from the connected power type and the rest
 * of the driver reaches the hardware only through these five entries.
 */
typedef struct {
    s32 (*attach)(void);    /* bind the back-end to the hardware (slot 0) */
    s32 (*detach)(void);    /* release it (slot 1) */
    s32 (*powerOn)(void);   /* turn host power on (slot 2) */
    s32 (*powerOff)(void);  /* turn host power off (slot 3) */
    s32 (*sync)(void);      /* wait for / settle a pending power change (slot 4) */
} UsbAccessoryBackend;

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
    /* 0x0E0 */ s32 unkE0;                    /* current speed/descriptor-set selector (==2 => high speed) */
    /* 0x0E4 */ s32 unkE4;                    /* connection state, checked by sub_3304 */
    /* 0x0E8 */ s32 unkE8;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0EC */ s32 unkEC;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0F0 */ s32 unkF0;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0F4 */ s32 totalInterfaces;         /* sum of the started drivers' interface counts */
    /* 0x0F8 */ s32 totalEndpoints;          /* sum of the started drivers' (endpoints - 1) */
    /* 0x0FC */ void *hsDevDescBuf;          /* inferred: high-speed device descriptor, NULL if the
                                                device is full-speed only (doubles as the HS-present flag) */
    /* 0x100 */ void *unk100;                /* inferred: high-speed configuration clone (hsConfigBuf);
                                                non-zero once the 4th descriptor pool exists */
    /* 0x104 */ void *devDescBuf;            /* inferred: device descriptor pool block */
    /* 0x108 */ void *fsConfigBuf;           /* inferred: full-speed configuration clone */
    /* 0x10C */ void *serialTmp;             /* inferred: string-descriptor section cursor */
    /* 0x110 */ void *hsQualDst;             /* inferred: high-speed device-qualifier destination */
    /* 0x114 */ void *fsQualDst;             /* inferred: full-speed device-qualifier destination */
    /* 0x118 */ void *hsGetDescBuf;          /* inferred: linearised HS GetDescriptor buffer */
    /* 0x11C */ void *fsGetDescBuf;          /* inferred: linearised FS GetDescriptor buffer */
    /* 0x120 */ void *unk120;                /* GetDescriptor(STRING,0) source: points at
                                                langIdDesc (0x19C) once built, else NULL */
    /* 0x124 */ void *cfgSecPtr[3];          /* inferred: string-descriptor section pointers */
    /* 0x130 */ s32 unk130;                  /* string-descriptor index; cleared on deactivate */
    /* 0x134 */ struct DeviceRequest setup;   /* the EP0 control setup packet currently being served
                                                 (bmRequestType, bRequest, wValue, wIndex, wLength) */
    /* 0x13C */ UsbPoolQueue poolQueue;      /* 0x13C..0x16B */
    u8  reserved_16c[0x170 - 0x16C];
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
    /* 0x19C */ u32 langIdDesc;              /* USB String Descriptor Zero (LANGID list); unk120
                                                points here. Initialised in .data, see g_ctrl. */
    u8  reserved_1a0[0x1DC - 0x1a0];
    /* 0x1DC */ SceSysEventHandler sysEvent;  /* registered by sub_7564 on suspend power-up (0x1DC..0x21C) */
    /* 0x21C */ UsbAccessoryBackend accNoPower;   /* GPIO host-power back-end */
    /* 0x230 */ UsbAccessoryBackend accHostPower; /* syscon host-power back-end */
    /* 0x244 */ const char *gpsDebugName;    /* "USBGpsDebug_Driver" (init data) */
    u8  reserved_248[0x640 - 0x248];
    /* 0x640 */ struct UsbDriver *driverList; /* head of the registered driver list */
    /* 0x644 */ s32 accUseHostPower;         /* accessory host-power request flag */
    /* 0x648 */ const UsbAccessoryBackend *accBackend; /* selected host-power back-end */
    /* 0x64c */ s32 accHostPowerStat;
    /* 0x650 */ s32 accAuthStat;             /* accessory authentication status */
    /* 0x654 */ SceSysconPacket accSysconPkt; /* host-power command packet (0x654..0x6B4) */
    /* 0x6b4 */ s32 accPwrInFlight;          /* inferred: level of the in-flight syscon host-power command (-1 = none) */
    /* 0x6b8 */ s32 accPwrPending;           /* inferred: queued next host-power level (-1 = none) */
    /* 0x6bc */ s32 gpsDebugFlag;            /* bit0 tracks the GPS-debug driver */
    u8  reserved_6c0[0x6c4 - 0x6c0];
} UsbBusCtrl;

/* System-event worker (sub_75a4) and the two accessory back-ends' vtable
   entries. These are taken as .data initializers below, so they are declared
   ahead of the control block. */
static s32  sub_75a4(s32 eventId, char *eventName, void *param, s32 *result);
static s32  sub_8bd0(void);   /* no-power: attach  */
static s32  sub_8c0c(void);   /* no-power: detach  */
static s32  sub_8c30(void);   /* no-power: powerOn */
static s32  sub_8c4c(void);   /* no-power: powerOff*/
static s32  sub_8c68(void);   /* no-power: sync    */
static s32  sub_8c70(void);   /* host-power: attach  */
static s32  sub_8cac(void);   /* host-power: detach  */
static s32  sub_8760(void);   /* host-power: powerOn */
static s32  sub_87fc(void);   /* host-power: powerOff*/
static s32  sub_8884(void);   /* host-power: sync    */

/* The internal "USBBusDriver" start/stop entries. They sit in the control
   block's retail .data image as the function pointers at g_ctrl+0x188 /
   +0x18C; sceUsbStart / sceUsbStop dispatch the bus controller itself through
   them. start (sub_2c08) runs the one-time cold bring-up — the USB state event
   flag, the descriptor ring (sub_598c) and the interrupt handlers (sub_5a98);
   stop (sub_2cdc) tears it back down. */
static int  sub_2c08(int size, void *args);
static int  sub_2cdc(int size, void *args);

static UsbBusCtrl g_ctrl = {
    .gpsDebugName = "USBGpsDebug_Driver",
    /* Initial USB state, present in the retail .data image of the control block.
       sceUsbGetState returns unkE8|unkEC|unkF0 = 0x111 before the first state
       change (retail g_ctrl+0xE8/+0xEC/+0xF0), and sub_3304 reads the connection
       state from unkE4 (+0xE4). Without these the module reports state 0. */
    .unkE4 = 0x20,
    .unkE8 = 0x100,
    .unkEC = 0x10,
    .unkF0 = 0x1,
    /* USB String Descriptor Zero (retail g_ctrl+0x19C): bLength 4, bDescriptorType
       STRING (3), wLANGID 0x0409 (English - United States). Returned for
       GetDescriptor(STRING, index 0) through unk120. Little-endian u32 0x04090304
       == bytes 04 03 09 04. */
    .langIdDesc = 0x04090304,
    /* The bus controller's own start/stop routines (retail .data function
       pointers at g_ctrl+0x188/+0x18C), dispatched by sceUsbStart/sceUsbStop. */
    .busStartFunc = sub_2c08,
    .busStopFunc  = sub_2cdc,
    /* The system-event handler the suspend path registers; its worker runs the
       accessory back-end and the controller power sequence on sleep/wake. */
    .sysEvent = { .size = sizeof(SceSysEventHandler), .name = "SceUsb",
                  .typeMask = 0x00FFFF00, .handler = sub_75a4 },
    /* The two built-in accessory host-power back-ends (retail .data vtables at
       g_ctrl+0x21C and +0x230). */
    .accNoPower   = { sub_8bd0, sub_8c0c, sub_8c30, sub_8c4c, sub_8c68 },
    .accHostPower = { sub_8c70, sub_8cac, sub_8760, sub_87fc, sub_8884 },
};

/* Compile-time guard: the control block must keep the exact retail layout, or
   every absolute-offset access in the engine silently reads the wrong field. */
typedef char usbbus_ctrl_layout_check[
    (__builtin_offsetof(UsbBusCtrl, started)      == 0xDC  &&
     __builtin_offsetof(UsbBusCtrl, unkE0)        == 0xE0  &&
     __builtin_offsetof(UsbBusCtrl, totalEndpoints) == 0xF8 &&
     __builtin_offsetof(UsbBusCtrl, setup)        == 0x134 &&
     __builtin_offsetof(UsbBusCtrl, poolQueue)    == 0x13C &&
     __builtin_offsetof(UsbBusCtrl, sema)         == 0x170 &&
     __builtin_offsetof(UsbBusCtrl, busStartFunc) == 0x188 &&
     __builtin_offsetof(UsbBusCtrl, busStopFunc)  == 0x18C &&
     __builtin_offsetof(UsbBusCtrl, unk190)       == 0x190 &&
     __builtin_offsetof(UsbBusCtrl, sysEvent)     == 0x1DC &&
     __builtin_offsetof(UsbBusCtrl, accNoPower)   == 0x21C &&
     __builtin_offsetof(UsbBusCtrl, accHostPower) == 0x230 &&
     __builtin_offsetof(UsbBusCtrl, gpsDebugName) == 0x244 &&
     __builtin_offsetof(UsbBusCtrl, driverList)   == 0x640 &&
     __builtin_offsetof(UsbBusCtrl, accBackend)   == 0x648 &&
     __builtin_offsetof(UsbBusCtrl, accSysconPkt) == 0x654 &&
     __builtin_offsetof(UsbBusCtrl, accPwrInFlight) == 0x6B4 &&
     __builtin_offsetof(UsbBusCtrl, accPwrPending)  == 0x6B8 &&
     __builtin_offsetof(UsbBusCtrl, gpsDebugFlag) == 0x6BC &&
     sizeof(UsbBusCtrl)                           == 0x6C4) ? 1 : -1];

/* The retail module exports one variable, NID 0x0F28C4EF, under the otherwise
   empty library sceUsbSer (see exports.exp). In the retail image its export
   entry resolves to an address inside sceUsbRestart and nothing imports it: it
   is a leftover library marker carrying no data. It is reproduced here only so
   usb.prx presents the same export table as retail. */
s32 sceUsbSer_0F28C4EF;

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
    s32 r1Res = 0;
    s32 r2Res = 0;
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
            r1Res = 0;
        } else if (status == 3) {
            r1Res = 0;
        } else {
            r1Res = -1;
        }
        sceKernelCpuResumeIntrWithSync(intr);
        if (r1Res == 0)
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
            r2Res = 0;
            r2->flags &= ~0x300;
        } else if (status == 3) {
            r2Res = 0;
            r2->flags &= ~0x300;
        } else {
            r2Res = -1;
            r2->flags = (res == -1) ? (r2->flags | 0x100) : (r2->flags | 0x200);
        }
    }
    return r2Res | r1Res;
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
        /* Sony bug: retail 0x2634 unlinks req via prev->unk1c = req->unk1c but
         * never updates q->tail, so cancelling the tail request leaves q->tail
         * pointing at the unlinked node. Reproduced faithfully, not fixed. */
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
extern s32 sceSysreg_driver_1561BCD2(void);   /* inferred: sceSysregUsbDplusPullUp */
extern s32 sceSysreg_driver_87B61303(void);
extern s32 sceSysreg_driver_6F3B6D7D(void);
extern s32 sceSysregUsbGetConnectStatus(void);
extern s32 _sceSysconGetUsbPowerType(void);
extern s32 scePowerBatteryEnableUsbCharging(void);
extern s32 sceDdrFlush(s32 arg);
extern s32 sceGpioPortSet(s32 bits);
extern s32 sceGpioPortClear(s32 bits);
extern s32 sceGpioSetPortMode(s32 port, s32 mode);
extern s32 _sceSysconGetBaryonVersion(void);
extern s32 scePowerBatteryDisableUsbCharging(void);
extern s32 scePowerGetUsbChargingCapability(void);
extern s32 sceIdStorageLookup(u32 key, u32 offset, void *buf, u32 len);
extern s32 sceIdStorageGetLeafSize(void);
extern s32 sceOpenPSIDGetOpenPSID(void *openpsid);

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
        g_ctrl.accBackend->powerOff();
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
        g_ctrl.accBackend->powerOn();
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

/* ------------------------------------------------------------------------
 * sceUsbActivate worker tree (NIDs 0x586DB82C / 0xE20B23A6).
 *
 * Activating the bus driver flattens the per-protocol-driver descriptor trees
 * into three combined descriptor pools (device, configuration, GetDescriptor
 * linearisation), allocates the DMA ring pool, then starts the controller.
 * The whole tree below is private; keep it as one unit.
 * ---------------------------------------------------------------------- */

#define USB_ROUNDUP64(x)  (((x) + 63) & ~0x3F)

/* UsbDriver.unk34 is used here as a per-driver "configuration built" callback,
   not the plain word the public header models it as. */
typedef int (*UsbCfgBuiltFn)(int speed, int stringBase, void *ifaces);

static s32  sub_8e70(s32 pid) __attribute__((noinline));
static s32  sub_8a9c(void) __attribute__((noinline));
static s32  sub_0804(void) __attribute__((noinline));
static s32  sub_0848(void) __attribute__((noinline));
static void sub_0a98(void) __attribute__((noinline));
static s32  sub_36d4(struct UsbDriver *drv, const void *devdesc,
                     const struct UsbConfiguration *config) __attribute__((noinline));
static s32  sub_363c(void) __attribute__((noinline));
static s32  sub_33dc(void) __attribute__((noinline));
static void sub_1544(s32 pid) __attribute__((noinline));
static void sub_1728(s32 flag) __attribute__((noinline));
static void sub_1968(const void *src, void *dst) __attribute__((noinline));
static void sub_19c0(const struct ConfigDescriptor *srcCfg, void *dst) __attribute__((noinline));
static s32  sub_0bc0(s32 pid, s32 *scratch) __attribute__((noinline));
static void *sub_0f74(s32 speed, s32 *callerScratch) __attribute__((noinline));
static s32  sub_17f4(void) __attribute__((noinline));
static s32  sub_0b24(s32 pid) __attribute__((noinline));
static s32  sub_0078(s32 pid, s32 flag) __attribute__((noinline));

/* Debug PID remap: the GPS-debug driver forces a fixed product id. */
static s32 sub_8e70(s32 pid)
{
    if (g_ctrl.gpsDebugFlag != 0 && (g_ctrl.gpsDebugFlag & 1) != 0)
        return 593;
    return pid;
}

/* Accessory host-power request flag. */
static s32 sub_8a9c(void)
{
    return g_ctrl.accUseHostPower;
}

/* Composite-device class validator: a combined device must present class 0 in
   every member driver's device descriptor. */
static s32 sub_0804(void)
{
    struct UsbDriver *d = g_ctrl.sysDriverList;

    if (d->link == NULL)
        return 0;
    do {
        if (((const struct DeviceDescriptor *)d->devp)->bDeviceClass != 0)
            return -1;
        d = d->link;
    } while (d != NULL);
    return 0;
}

/* Allocate each driver a base interface number, honouring any that request a
   fixed one, then order the driver list by the assigned interface number. */
static s32 sub_0848(void)
{
    struct UsbDriver *d;
    struct UsbDriver *cur;
    struct UsbDriver *foundPrev;
    struct UsbDriver *prevSorted;
    s32 ifmap[8];
    s32 i, base, n, slot, target;

    for (d = g_ctrl.sysDriverList; d != NULL; d = d->link)
        d->intp->alternateSetting = -1;
    for (i = 0; i < 8; i++)
        ifmap[i] = -2;

    /* Pass 1: drivers that pin their own interface number. */
    for (d = g_ctrl.sysDriverList; d != NULL; d = d->link) {
        base = d->intp->interfaceNumber;
        if (base == -1)
            continue;
        n = d->intp->numInterfaces;
        for (i = base; i < base + n; i++) {
            if (ifmap[i] != -2)
                return -1;
            ifmap[i] = base;
        }
        d->intp->alternateSetting = base;
    }

    /* Pass 2: auto-assign the rest into the first free interface-number runs. */
    for (slot = 0; slot < g_ctrl.totalInterfaces; slot++) {
        if (ifmap[slot] != -2)
            continue;
        for (d = g_ctrl.sysDriverList; d != NULL; d = d->link) {
            s32 ok;
            if (d->intp->interfaceNumber != -1)
                continue;
            if (d->intp->alternateSetting != -1)
                continue;
            n = d->intp->numInterfaces;
            ok = 1;
            for (i = 0; i < n; i++) {
                if (ifmap[slot + i] != -2) {
                    ok = 0;
                    break;
                }
            }
            if (!ok)
                continue;
            for (i = 0; i < n; i++)
                ifmap[slot + i] = -1;
            d->intp->alternateSetting = slot;
            break;
        }
    }

    /* Selection-sort the list by ascending assigned interface number. */
    prevSorted = NULL;
    target = 0;
    for (;;) {
        foundPrev = NULL;
        cur = (prevSorted == NULL) ? g_ctrl.sysDriverList : prevSorted->link;
        while (cur->intp->alternateSetting != target) {
            foundPrev = cur;
            cur = cur->link;
        }
        n = cur->intp->numInterfaces;
        if (foundPrev != NULL) {
            foundPrev->link = cur->link;
            if (prevSorted == NULL) {
                cur->link = g_ctrl.sysDriverList;
                g_ctrl.sysDriverList = cur;
            } else {
                cur->link = prevSorted->link;
                prevSorted->link = cur;
            }
        }
        prevSorted = cur;
        target += n;
        if (cur->link == NULL)
            break;
    }
    return 0;
}

/* Assign each driver endpoint a bus-wide endpoint number and index the request
   queues by it. */
static void sub_0a98(void)
{
    struct UsbDriver *d;
    s32 cumBase = 0;

    for (d = g_ctrl.sysDriverList; d != NULL; d = d->link) {
        struct UsbEndpoint *endp = d->endp;
        s32 k;
        endp[0].busEndpNumber = 0;
        for (k = 1; k < d->endpoints; k++) {
            s32 busEp = cumBase + endp[k].endpNumber;
            endp[k].busEndpNumber = busEp;
            /* Retail stores q0 for every endpoint k in [1, endpoints-1]: the
               REQQ(busEp).q0 = &endp[k] store sits in the delay slot of
               `beqz t4,0xb0c` (0x0afc/0x0b00), a plain (non-likely) branch,
               so it executes on the final iteration too. */
            USB_REQQ(busEp).q0 = &endp[k];
        }
        cumBase += d->endpoints - 1;
    }
}

/* Accumulate the worst-case per-endpoint packet sizes for one configuration
   and reject it if either direction would exceed the controller's budget. */
static s32 sub_36d4(struct UsbDriver *drv, const void *devdesc,
                    const struct UsbConfiguration *config)
{
    const struct ConfigDescriptor *P;
    struct UsbInterfaces *IA;
    s32 maxPkt, nif, g;
    s32 outTotal, inTotal;

    maxPkt = ((const struct DeviceDescriptor *)devdesc)->bMaxPacketSize;
    if (USB_DMACUR(0).d4 < maxPkt)
        USB_DMACUR(0).d4 = maxPkt;
    P = config->confDesc;
    nif = P->bNumInterfaces;
    outTotal = maxPkt;
    inTotal = maxPkt;
    IA = P->interfaces;
    for (g = 0; g < nif; g++, IA++) {
        struct UsbIfDesc *inf = (struct UsbIfDesc *)IA->infp[0];
        s32 num = IA->num;
        s32 ii;
        s32 outMax = 0, inMax = 0, outAcc = 0, inAcc = 0;
        for (ii = 0; ii < num; ii++, inf = (struct UsbIfDesc *)((char *)inf + 24)) {
            s32 ne = inf->bNumEndpoints;
            struct EndpointDescriptor *ep = inf->endpoints;
            s32 ee;
            for (ee = 0; ee < ne; ee++, ep = (struct EndpointDescriptor *)((char *)ep + 16)) {
                s8 addr = (s8)ep->bEndpointAddress;
                s32 w = ep->wMaxPacketSize;
                if (addr < 0) {
                    inAcc += ((ep->bmAttributes & 3) == 1) ? w * 2 : w;
                } else {
                    s32 epnum = ep->bEndpointAddress & 0xf;
                    s32 hwep = epnum;
                    s32 j;
                    outAcc += w;
                    for (j = 0; j < drv->endpoints; j++) {
                        if (drv->endp[j].endpNumber == epnum) {
                            hwep = drv->endp[j].busEndpNumber;
                            break;
                        }
                    }
                    if (USB_DMACUR(hwep).d4 < w)
                        USB_DMACUR(hwep).d4 = w;
                }
            }
            if (outMax < outAcc)
                outMax = outAcc;
            if (inMax < inAcc)
                inMax = inAcc;
        }
        outTotal += outMax;
        inTotal += inMax;
    }
    if (outTotal < 3265 && inTotal < 3265)
        return 0;
    return -1;
}

/* Reset the per-endpoint packet-size table and fold in every started driver's
   full- and high-speed configurations. */
static s32 sub_363c(void)
{
    struct UsbDriver *d;
    s32 i;

    for (i = 0; i < 9; i++)
        USB_DMACUR(i).d4 = 0;
    for (d = g_ctrl.sysDriverList; d != NULL; d = d->link) {
        if (d->devp_hi != NULL) {
            if (sub_36d4(d, d->devp_hi, d->confp_hi) < 0)
                return -1;
        }
        if (sub_36d4(d, d->devp, d->confp) < 0)
            return -1;
    }
    return 0;
}

/* Allocate and carve the DMA ring pool from the per-endpoint packet sizes. */
static s32 sub_33dc(void)
{
    s32 totalSize;
    s32 descCount;
    s32 i;
    void *buf;
    char *p;
    char *q;
    SceUID h;

    totalSize = USB_ROUNDUP64(USB_DMACUR(0).d4);
    descCount = 1;
    for (i = 1; i <= 8; i++) {
        s32 sz = USB_DMACUR(i).d4;
        if (sz != 0) {
            s32 t = sz << 4;
            if (t >= 3265)
                t = 3264;
            t = USB_ROUNDUP64(t);
            USB_DMACUR(i).d4 = t;
            totalSize += t;
            descCount += 16;
        }
    }
    totalSize += descCount << 3;

    h = sceKernelCreateFpl("SceUsbSoftwareFIFO", 1, 256, totalSize, 1, NULL);
    USB_RING_FPL = h;
    if (h < 0)
        return SCE_ERROR_USB_DRIVER_ERROR;
    if (sceKernelTryAllocateFpl(h, &buf) < 0) {
        sceKernelDeleteFpl(USB_RING_FPL);
        return SCE_ERROR_USB_DRIVER_ERROR;
    }

    p = buf;
    for (i = 0; i <= 8; i++) {
        if (USB_DMACUR(i).d4 != 0) {
            USB_DMACUR(i).d0 = p;
            p += USB_DMACUR(i).d4;
        }
    }
    USB_DMACUR(0).descBase = (UsbDmaCompDesc *)p;
    q = p + 8;
    for (i = 1; i <= 8; i++) {
        if (USB_DMACUR(i).d4 != 0) {
            USB_DMACUR(i).descBase = (UsbDmaCompDesc *)q;
            q += 128;
        }
    }

    sub_353c();
    if (sub_8a9c() == 0)
        return 0;
    USB_HW_TAG = 3000;
    return 0;
}

/* Fill the device descriptor's manufacturer and product strings from the
   IdStorage USB leaves, overriding vendor/product ids when present. */
static void sub_1544(s32 pid)
{
    u8 *devDesc = g_ctrl.devDescBuf;
    s32 leafSize;
    s32 count;
    s32 offset, key, rem, i;
    u32 vendor;
    u32 recId;

    devDesc[14] = 0;
    *(u16 *)(devDesc + 8) = 0x054C;
    devDesc[15] = 0;
    *(u16 *)(devDesc + 10) = (u16)pid;

    leafSize = sceIdStorageGetLeafSize();
    g_ctrl.unk130 = 0;

    if (sceIdStorageLookup(65, 0, &vendor, 4) < 0)
        return;
    *(u16 *)(devDesc + 8) = (u16)vendor;

    if (sceIdStorageLookup(65, 4, g_ctrl.cfgSecPtr[0], 64) < 0)
        return;
    g_ctrl.unk130++;
    devDesc[14] = (u8)g_ctrl.unk130;

    if (sceIdStorageLookup(65, 68, &count, 4) < 0)
        return;
    if (count <= 0)
        return;

    offset = 72;
    key = 65;
    for (i = 0; i < count; i++) {
        rem = leafSize - offset;
        if (rem >= 69)
            rem = 68;
        if (sceIdStorageLookup(key, offset, &recId, 4) < 0)
            return;
        if (recId == (u32)pid) {
            if (sceIdStorageLookup(key, offset + 4, g_ctrl.cfgSecPtr[1], rem - 4) < 0)
                return;
            if (rem < 68) {
                key = (key + 1) & 0xffff;
                if (key >= 67)
                    return;
                /* FW BUG (6.60): the leaf-straddle continuation is written to
                   cfgSecPtr[1] + rem, but the first fragment ended at + (rem - 4),
                   so bytes [rem-4, rem) are left unwritten and the final 4 bytes
                   land past the 64-byte config section. Faithful to retail
                   (0x16fc: addu a2,s4,s0). The path only fires when a config
                   record straddles a leaf boundary (>= 7 records in a 512-byte
                   leaf), which does not occur with the PID set Sony ships. */
                if (sceIdStorageLookup(key, 0, (char *)g_ctrl.cfgSecPtr[1] + rem, 68 - rem) < 0)
                    return;
            }
            g_ctrl.unk130++;
            devDesc[15] = (u8)g_ctrl.unk130;
            return;
        }
        if (rem < 68) {
            key = (key + 1) & 0xffff;
            if (key >= 67)
                return;
            offset = 68 - rem;
        } else {
            offset += rem;
        }
    }
}

/* Build the serial-number string descriptor from the OpenPSID (low nibbles of
   the 16 PSID bytes as UTF-16 hex), or clear iSerialNumber when not requested. */
static void sub_1728(s32 flag)
{
    u8 psid[16];
    u8 *sec;
    u16 *p;
    s32 i;

    if (flag == 0) {
        ((u8 *)g_ctrl.devDescBuf)[16] = 0;
        return;
    }
    if (sceOpenPSIDGetOpenPSID(psid) < 0) {
        for (i = 0; i < 16; i++)
            psid[i] = 0;
    }
    sec = g_ctrl.cfgSecPtr[g_ctrl.unk130];
    p = (u16 *)(sec + 2);
    for (i = 0; i < 16; i++) {
        s32 n = psid[i] & 0xf;
        p[i] = (u16)((n < 10) ? (n + 48) : (n + 55));
    }
    sec[1] = 3;
    sec[0] = 34;
    g_ctrl.unk130++;
    ((u8 *)g_ctrl.devDescBuf)[16] = (u8)g_ctrl.unk130;
}

/* Build a USB device-qualifier descriptor from a device descriptor. */
static void sub_1968(const void *src, void *dst)
{
    u8 *d = dst;

    sceKernelMemcpy(dst, src, 8);
    d[0] = 10;
    d[1] = 6;
    d[9] = 0;
    d[8] = ((const u8 *)src)[17];
}

/* Linearise a configuration descriptor tree (config, interfaces, endpoints and
   their class-specific trailers) into a flat GetDescriptor buffer. */
static void sub_19c0(const struct ConfigDescriptor *srcCfg, void *dst)
{
    char *p = dst;
    struct UsbInterfaces *IA;
    s32 g;

    sceKernelMemcpy(p, srcCfg, 9);
    p += 9;
    if (srcCfg->bNumInterfaces == 0)
        return;
    IA = srcCfg->interfaces;
    for (g = 0; g < srcCfg->bNumInterfaces; g++, IA++) {
        struct UsbIfDesc *ID = (struct UsbIfDesc *)IA->infp[0];
        s32 num = IA->num;
        s32 ii;
        if (num <= 0)
            continue;
        for (ii = 0; ii < num; ii++, ID = (struct UsbIfDesc *)((char *)ID + 24)) {
            struct EndpointDescriptor *ep;
            s32 ne, ee;
            sceKernelMemcpy(p, ID, 9);
            p += 9;
            if (ID->extraLength != 0) {
                sceKernelMemcpy(p, ID->extra, ID->extraLength);
                p += ID->extraLength;
            }
            ne = ID->bNumEndpoints;
            if (ne == 0)
                continue;
            ep = ID->endpoints;
            for (ee = 0; ee < ne; ee++, ep = (struct EndpointDescriptor *)((char *)ep + 16)) {
                sceKernelMemcpy(p, ep, 7);
                p += 7;
                if (ep->extraLength != 0) {
                    sceKernelMemcpy(p, ep->extra, ep->extraLength);
                    p += ep->extraLength;
                }
            }
        }
    }
}

/* Build the combined device descriptor pool (and the device strings) from all
   started drivers. scratch[di] receives each driver's string count and
   scratch[8] their total (consumed by the configuration serializer). */
static s32 sub_0bc0(s32 pid, s32 *scratch)
{
    struct UsbDriver *d;
    s32 driverIdx;
    s32 speedKind;      /* 2 = high-speed combined, 1 = full-speed only */
    s32 serialMarker;   /* 3 if any driver requests the IdStorage serial */
    s32 minBcd;
    s32 minMaxPkt;
    s32 allocSize;
    SceUID h;
    void *buf;
    u8 *devDesc;
    u8 *secBase;
    char *strOut;

    speedKind = 2;
    serialMarker = 0;
    minBcd = 0;
    minMaxPkt = 0;
    scratch[8] = 0;

    d = g_ctrl.sysDriverList;
    if (d == NULL) {
        speedKind = 1;
    } else {
        for (driverIdx = 0; d != NULL; d = d->link, driverIdx++) {
            const struct DeviceDescriptor *dev = (const struct DeviceDescriptor *)d->devp;
            if (d->devp_hi == NULL)
                speedKind = 1;
            if (d->confp_hi == NULL)
                speedKind = 1;
            if (driverIdx == 0) {
                minBcd = dev->bcdUSB;
                minMaxPkt = dev->bMaxPacketSize;
            } else {
                if (dev->bMaxPacketSize < minMaxPkt)
                    minMaxPkt = dev->bMaxPacketSize;
                if (dev->bcdUSB < minBcd)
                    minBcd = dev->bcdUSB;
            }
            scratch[driverIdx] = 0;
            if (dev->iSerialNumber == 3)
                serialMarker = 3;
            if (d->str != NULL && *(const u8 *)d->str != 0) {
                const u8 *s = (const u8 *)d->str;
                do {
                    scratch[driverIdx]++;
                    s += 64;
                } while (*s != 0);
            }
            scratch[8] += scratch[driverIdx];
        }
    }

    if (minBcd < 512)
        speedKind = 1;
    if (speedKind != 2) {
        g_ctrl.unk100 = NULL;
        g_ctrl.hsDevDescBuf = NULL;
        allocSize = 20;
    } else {
        allocSize = 40;
    }
    allocSize += 192;
    if (scratch[8] > 0)
        allocSize += scratch[8] * 64 + 64;

    h = sceKernelCreateFpl("SceUsbDevDesc", 1, 256, allocSize, 1, NULL);
    g_ctrl.fpl178 = h;
    if (h < 0)
        return -1;
    if (sceKernelTryAllocateFpl(h, &buf) < 0) {
        sceKernelDeleteFpl(g_ctrl.fpl178);
        return -1;
    }

    g_ctrl.devDescBuf = buf;
    devDesc = buf;
    sceKernelMemcpy(devDesc, g_ctrl.sysDriverList->devp, 20);
    devDesc[7] = (u8)minMaxPkt;
    *(u16 *)(devDesc + 2) = (u16)minBcd;
    if (speedKind == 2) {
        u8 *hsDesc = devDesc + 20;
        g_ctrl.hsDevDescBuf = hsDesc;
        sceKernelMemcpy(hsDesc, g_ctrl.sysDriverList->devp_hi, 20);
        for (d = g_ctrl.sysDriverList->link; d != NULL; d = d->link) {
            u16 b = *(const u16 *)((const u8 *)d->devp_hi + 2);
            if (b < *(u16 *)(hsDesc + 2))
                *(u16 *)(hsDesc + 2) = b;
        }
        secBase = devDesc + 40;
    } else {
        secBase = devDesc + 20;
    }

    g_ctrl.cfgSecPtr[0] = secBase;
    g_ctrl.cfgSecPtr[1] = secBase + 64;
    g_ctrl.cfgSecPtr[2] = secBase + 128;
    strOut = (char *)secBase + 192;

    sub_1544(pid);
    sub_1728(serialMarker);

    if (speedKind == 2) {
        u8 *hsDesc = g_ctrl.hsDevDescBuf;
        *(u16 *)(hsDesc + 8) = *(u16 *)(devDesc + 8);
        *(u16 *)(hsDesc + 10) = *(u16 *)(devDesc + 10);
        hsDesc[14] = devDesc[14];
        hsDesc[15] = devDesc[15];
        hsDesc[16] = devDesc[16];
    }

    if (scratch[8] == 0) {
        g_ctrl.serialTmp = NULL;
    } else {
        char *sb = strOut;
        g_ctrl.serialTmp = strOut;
        for (d = g_ctrl.sysDriverList, driverIdx = 0; d != NULL; d = d->link, driverIdx++) {
            if (scratch[driverIdx] != 0) {
                sceKernelMemcpy(sb, d->str, scratch[driverIdx] * 64);
                sb += scratch[driverIdx] * 64;
            }
        }
        *sb = 0;
    }

    if (g_ctrl.unk130 != 0 || g_ctrl.serialTmp != NULL)
        g_ctrl.unk120 = &g_ctrl.langIdDesc;
    else
        g_ctrl.unk120 = NULL;
    sceKernelDcacheWritebackRange(g_ctrl.devDescBuf, allocSize);
    return 0;
}

/* Serialize every driver's descriptor tree for one speed into a single
   renumbered combined configuration, returning the pool block (or NULL). */
static void *sub_0f74(s32 speed, s32 *callerScratch)
{
    struct UsbDriver *d;
    s32 di, numDrv;
    s32 sumWTot, accA, accB, accC;
    s32 arrGroups[8], arrIfaces[8], arrEpm1[8];
    s32 base, allocSize, combinedWTot;
    SceUID *fplDst;
    SceUID h;
    void *buf;
    u8 *bufp;
    struct ConfigDescriptor *outCD;
    struct UsbInterfaces *ifOut;
    struct UsbIfDesc *idOut;
    struct EndpointDescriptor *epOut;
    char *rawOut;
    s32 ifNumBase, epBase, stringBase;

    numDrv = 0;
    sumWTot = 0;
    accA = 0;
    accB = 0;
    accC = 0;

    /* Size pass. */
    for (d = g_ctrl.sysDriverList, di = 0; d != NULL; d = d->link, di++) {
        const struct UsbConfiguration *cfg =
            (speed == 1) ? (const struct UsbConfiguration *)d->confp
                         : (const struct UsbConfiguration *)d->confp_hi;
        const struct ConfigDescriptor *P = cfg->confDesc;
        struct UsbInterfaces *IA = cfg->interfaces;
        s32 nIfGroups = P->bNumInterfaces;
        s32 ifaceCount = 0;
        s32 g;
        sumWTot += P->wTotalLength;
        arrGroups[di] = nIfGroups;
        for (g = 0; g < nIfGroups; g++)
            ifaceCount += IA[g].num;
        arrIfaces[di] = ifaceCount;
        arrEpm1[di] = d->endpoints - 1;
        accA += nIfGroups;
        accB += ifaceCount;
        accC += d->endpoints - 1;
        numDrv++;
    }

    base = sumWTot - numDrv * 9;
    allocSize = base + 80 + accA * 12 + accB * 15 + accC * 9;
    combinedWTot = base + 9;
    fplDst = (speed == 1) ? &g_ctrl.fpl17C : &g_ctrl.fpl180;

    h = sceKernelCreateFpl("SceUsbConfig", 1, 256, allocSize, 1, NULL);
    *fplDst = h;
    if (h < 0)
        return NULL;
    if (sceKernelTryAllocateFpl(h, &buf) < 0) {
        sceKernelDeleteFpl(*fplDst);
        return NULL;
    }

    /* Buffer layout. */
    bufp = buf;
    outCD = (struct ConfigDescriptor *)(bufp + 16);
    ifOut = (struct UsbInterfaces *)(bufp + 40);
    idOut = (struct UsbIfDesc *)(bufp + 40 + accA * 12);
    epOut = (struct EndpointDescriptor *)(bufp + 64 + accA * 12 + accB * 24);
    ((void **)buf)[0] = outCD;
    ((void **)buf)[1] = ifOut;
    ((void **)buf)[2] = idOut;
    if (accC == 0) {
        ((void **)buf)[3] = NULL;
        rawOut = (char *)epOut;
    } else {
        ((void **)buf)[3] = epOut;
        rawOut = (char *)epOut + accC * 16 + 16;
    }

    /* Configuration descriptor, copied once from the first driver. */
    {
        const struct UsbConfiguration *cfg0 =
            (speed == 1) ? (const struct UsbConfiguration *)g_ctrl.sysDriverList->confp
                         : (const struct UsbConfiguration *)g_ctrl.sysDriverList->confp_hi;
        sceKernelMemcpy(bufp + 16, cfg0->confDesc, 24);
    }
    outCD->iConfiguration = 0;
    outCD->wTotalLength = (u16)combinedWTot;
    outCD->bNumInterfaces = (u8)accA;
    if (g_ctrl.chargingEnabled == 1) {
        outCD->bmAttributes = 0x80;
        outCD->bMaxPower = 0xFA;
    } else {
        outCD->bmAttributes = 0xC0;
        outCD->bMaxPower = 1;
    }
    outCD->interfaces = ifOut;

    /* Per-driver build + renumber pass. */
    stringBase = g_ctrl.unk130;
    ifNumBase = 0;
    epBase = 0;
    for (d = g_ctrl.sysDriverList, di = 0; d != NULL; d = d->link, di++) {
        const struct UsbConfiguration *cfg =
            (speed == 1) ? (const struct UsbConfiguration *)d->confp
                         : (const struct UsbConfiguration *)d->confp_hi;
        struct UsbInterfaces *srcIA = cfg->interfaces;
        struct UsbInterfaces *ifOutDriver = ifOut;
        s32 nIfGroups = arrGroups[di];
        s32 g;

        sceKernelMemcpy(ifOut, srcIA, nIfGroups * 12);
        sceKernelMemcpy(idOut, cfg->infp, arrIfaces[di] * 24);
        if (arrEpm1[di] != 0)
            sceKernelMemcpy(epOut, cfg->endp, arrEpm1[di] * 16);

        for (g = 0; g < nIfGroups; g++, srcIA++, ifOut++) {
            struct UsbIfDesc *srcID = (struct UsbIfDesc *)srcIA->infp[0];
            s32 numIf = ifOut->num;
            s32 ii;
            ifOut->infp[0] = (struct InterfaceDescriptor *)idOut;
            for (ii = 0; ii < numIf;
                 ii++, idOut = (struct UsbIfDesc *)((char *)idOut + 24),
                 srcID = (struct UsbIfDesc *)((char *)srcID + 24)) {
                s32 ne, ee;
                idOut->bInterfaceNumber = (u8)(idOut->bInterfaceNumber + ifNumBase);
                if (idOut->iInterface != 0)
                    idOut->iInterface = (u8)(idOut->iInterface + stringBase);
                if (idOut->extraLength != 0) {
                    idOut->extra = rawOut;
                    sceKernelMemcpy(rawOut, srcID->extra, idOut->extraLength);
                    rawOut += idOut->extraLength;
                }
                ne = idOut->bNumEndpoints;
                if (ne == 0)
                    continue;
                idOut->endpoints = epOut;
                {
                    struct EndpointDescriptor *srcEp = srcID->endpoints;
                    for (ee = 0; ee < ne;
                         ee++, epOut = (struct EndpointDescriptor *)((char *)epOut + 16),
                         srcEp = (struct EndpointDescriptor *)((char *)srcEp + 16)) {
                        if (di != 0) {
                            u8 a = epOut->bEndpointAddress;
                            epOut->bEndpointAddress = (u8)((a & 0x80) | ((a & 0xf) + epBase));
                        }
                        if (epOut->extraLength != 0) {
                            epOut->extra = rawOut;
                            sceKernelMemcpy(rawOut, srcEp->extra, epOut->extraLength);
                            rawOut += epOut->extraLength;
                        }
                    }
                }
            }
        }

        if (d->unk34 != 0)
            ((UsbCfgBuiltFn)(u32)d->unk34)(speed, stringBase, ifOutDriver);

        ifNumBase += arrGroups[di];
        epBase += arrEpm1[di];
        stringBase += callerScratch[di];
    }

    *(u8 *)idOut = 0;
    if (accC != 0)
        *(u8 *)epOut = 0;
    return buf;
}

/* Build the GetDescriptor linearisation pool: a device qualifier and a flat
   configuration for each supported speed. */
static s32 sub_17f4(void)
{
    const struct UsbConfiguration *fsCfg = g_ctrl.fsConfigBuf;
    s32 fsLen = USB_ROUNDUP64(fsCfg->confDesc->wTotalLength);
    s32 size;
    SceUID h;
    void *buf;
    char *p;

    if (g_ctrl.unk100 == NULL) {
        size = fsLen + 12;
    } else {
        const struct UsbConfiguration *hsCfg = g_ctrl.unk100;
        size = fsLen + 24 + USB_ROUNDUP64(hsCfg->confDesc->wTotalLength);
    }

    h = sceKernelCreateFpl("SceUsbGetDescData", 1, 256, size, 1, NULL);
    g_ctrl.fpl184 = h;
    if (h < 0)
        return -1;
    if (sceKernelTryAllocateFpl(h, &buf) < 0) {
        sceKernelDeleteFpl(g_ctrl.fpl184);
        return -1;
    }

    g_ctrl.fsGetDescBuf = buf;
    p = (char *)buf + USB_ROUNDUP64(((const struct UsbConfiguration *)g_ctrl.fsConfigBuf)->confDesc->wTotalLength);
    if (g_ctrl.unk100 != NULL) {
        g_ctrl.hsGetDescBuf = p;
        p += USB_ROUNDUP64(((const struct UsbConfiguration *)g_ctrl.unk100)->confDesc->wTotalLength);
    }
    g_ctrl.fsQualDst = p;
    if (g_ctrl.unk100 != NULL)
        g_ctrl.hsQualDst = p + 12;

    sub_1968(g_ctrl.devDescBuf, g_ctrl.fsQualDst);
    sub_19c0(((const struct UsbConfiguration *)g_ctrl.fsConfigBuf)->confDesc, g_ctrl.fsGetDescBuf);
    if (g_ctrl.unk100 != NULL) {
        sub_1968(g_ctrl.hsDevDescBuf, g_ctrl.hsQualDst);
        sub_19c0(((const struct UsbConfiguration *)g_ctrl.unk100)->confDesc, g_ctrl.hsGetDescBuf);
    }
    sceKernelDcacheWritebackRange(g_ctrl.fsGetDescBuf, size);
    return 0;
}

/* Build the full-speed and, where supported, high-speed combined
   configuration pools. */
static s32 sub_0b24(s32 pid)
{
    s32 scratch[16];
    void *r;
    void *r2;
    void *needHs;

    if (sub_0bc0(pid, scratch) < 0)
        return -1;

    r = sub_0f74(1, scratch);
    g_ctrl.fsConfigBuf = r;
    if (r == NULL)
        sceKernelDeleteFpl(g_ctrl.fpl178);
    /* FW BUG (6.60): on a full-speed build failure retail frees fpl178 and
       falls through instead of returning an error (unlike the symmetric
       high-speed path below). With no high-speed descriptor it then returns 0
       with fsConfigBuf == NULL, so the activate path dereferences a NULL
       config. Preserved as-is to match retail (verified at disasm 0x0B58 ->
       0x0BB0 -> 0x0B64). */
    needHs = g_ctrl.hsDevDescBuf;
    if (needHs == NULL)
        return 0;

    r2 = sub_0f74(2, scratch);
    g_ctrl.unk100 = r2;
    if (r2 != NULL)
        return 0;
    sceKernelDeleteFpl(g_ctrl.fpl17C);
    sceKernelDeleteFpl(g_ctrl.fpl178);
    return -1;
}

/* The activate gate and worker, shared by sceUsbActivate and
   sceUsbActivateWithCharging. */
static s32 sub_0078(s32 pid, s32 flag)
{
    s32 ret;
    s32 intr;

    if (sceKernelIsIntrContext())
        return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT;
    ret = sceKernelWaitSema(g_ctrl.sema, 1, NULL);
    if (ret < 0)
        return ret;

    if (g_ctrl.started == 0) {
        ret = SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED;
    } else if (g_ctrl.unkE8 == 512) {
        ret = SCE_ERROR_USB_ALREADY_DONE;
    } else if (g_ctrl.sysDriverList == NULL) {
        ret = SCE_ERROR_USB_DRIVER_NOT_FOUND;
    } else if (sub_0804() < 0) {
        ret = SCE_ERROR_USB_INVALID_ARGUMENT;
    } else if (g_ctrl.totalInterfaces >= 9) {
        ret = SCE_ERROR_USB_CALLBACK_IN_USE;
    } else if (g_ctrl.totalEndpoints >= 10) {
        ret = SCE_ERROR_USB_CALLBACK_IN_USE;
    } else {
        s32 pidRemap;
        g_ctrl.chargingEnabled = flag;
        pidRemap = sub_8e70(pid);
        if (sub_0848() < 0) {
            ret = SCE_ERROR_USB_INVALID_ARGUMENT;
        } else {
            sub_0a98();
            if (sub_363c() < 0) {
                ret = SCE_ERROR_USB_DRIVER_ERROR;
            } else if (sub_0b24(pidRemap) != 0) {
                ret = SCE_ERROR_USB_DRIVER_ERROR;
            } else if (sub_17f4() < 0) {
                ret = SCE_ERROR_USB_DRIVER_ERROR;
                sceKernelDeleteFpl(g_ctrl.fpl178);
                sceKernelDeleteFpl(g_ctrl.fpl17C);
                if (g_ctrl.unk100 != NULL)
                    sceKernelDeleteFpl(g_ctrl.fpl180);
            } else {
                g_ctrl.poolQueue.w18 = 1;
                g_ctrl.poolQueue.w24 = 0;
                g_ctrl.poolQueue.w10 = 0;
                g_ctrl.poolQueue.w14 = 0;
                g_ctrl.poolQueue.w1C = 0;
                g_ctrl.poolQueue.w28 = 0;
                g_ctrl.poolQueue.w2C = 0;
                g_ctrl.poolQueue.w20 = 0;
                g_ctrl.poolQueue.self = &g_ctrl.poolQueue;
                ret = sub_33dc();
                if (ret != 0) {
                    sceKernelDeleteFpl(g_ctrl.fpl184);
                    sceKernelDeleteFpl(g_ctrl.fpl178);
                    sceKernelDeleteFpl(g_ctrl.fpl17C);
                    if (g_ctrl.unk100 != NULL)
                        sceKernelDeleteFpl(g_ctrl.fpl180);
                } else {
                    intr = sceKernelCpuSuspendIntr();
                    g_ctrl.unkE8 = 512;
                    sub_79c();
                    if (g_ctrl.unkEC == 32 && g_ctrl.unkE4 == 16)
                        sub_5d88();
                    sceKernelCpuResumeIntr(intr);
                }
            }
        }
    }

    sceKernelSignalSema(g_ctrl.sema, 1);
    return ret;
}

// Subroutine sceUsbActivate - Address 0x00002F60 - Export 0x586DB82C
int sceUsbActivate(u32 pid)
{
    s32 oldK1;
    int ret;

    oldK1 = pspShiftK1();
    ret = sub_0078(pid, 0);
    pspSetK1(oldK1);
    return ret;
}

// Subroutine sceUsbActivateWithCharging - Address 0x00000000 - Export 0xE20B23A6
int sceUsbActivateWithCharging(u32 pid, s32 enableCharging)
{
    s32 oldK1;
    int ret;

    oldK1 = pspShiftK1();
    if (enableCharging == 1) {
        /* Charging requested: honour it only if the hardware supports USB
           charging, otherwise fall back to activating without charging. */
        if (scePowerGetUsbChargingCapability() == 0)
            enableCharging = 0;
        ret = sub_0078(pid, enableCharging);
    } else if (enableCharging != 0) {
        ret = SCE_ERROR_USB_INVALID_ARGUMENT;
    } else {
        ret = sub_0078(pid, enableCharging);
    }
    pspSetK1(oldK1);
    return ret;
}

// Subroutine module_reboot_before - Address 0x00002E88
s32 module_reboot_before(void)
{
    struct UsbDriverName entry;

    if (g_ctrl.started == 1) {
        /* Tear the bus down cleanly before the reboot: deactivate it if it is
           currently activated, then stop every registered driver one by one,
           and finally the bus driver itself. */
        if (g_ctrl.unkE8 == 512)
            sceUsbDeactivate();

        entry.size = sizeof(struct UsbDriverName);
        while (sceUsbGetDrvList(1, &entry, 1) > 0) {
            if (sceUsbStop(entry.name, 0, NULL) < 0)
                break;
        }
        sceUsbStop("USBBusDriver", 0, NULL);
    }

    sceKernelDeleteSema(g_ctrl.sema);
    g_ctrl.sema = 0;
    return 0;
}

/* ====================================================================== *
 *  USB interrupt-handler engine (suspend/resume).                        *
 *                                                                        *
 *  Reconstructed from retail usb.prx. This tree is reached from the two  *
 *  suspend/resume exports (sceUsb_driver_46EA407B / _1582F0A2) and from  *
 *  the bus-driver cold bring-up (sub_2c08 -> sub_598c -> sub_5a98), all  *
 *  of which are now wired up, so with the scaffold macro off every       *
 *  function here is referenced and USB_ISR_USED adds no "used" attribute.*
 * ====================================================================== */
#define USB_ISR_DEV_SCAFFOLD 0
#if USB_ISR_DEV_SCAFFOLD
#define USB_ISR_USED __attribute__((used, noinline))
#else
#define USB_ISR_USED __attribute__((noinline))
#endif

static void sub_1dd0(void) USB_ISR_USED;
static s32  sub_1b90(void) USB_ISR_USED;
static s32  sub_2000(void) USB_ISR_USED;
static s32  sub_3950(struct DeviceRequest *req) USB_ISR_USED;
static void sub_57fc(s32 enable) USB_ISR_USED;
static void sub_5dd4(s32 ep) USB_ISR_USED;
static s32  sub_2234(void) USB_ISR_USED;
static s32  sub_30d8(s32 ep) USB_ISR_USED;
static s32  sub_7564(void) USB_ISR_USED;
static void sub_89cc(void) USB_ISR_USED;
static void sub_8b74(void) USB_ISR_USED;
static s32  sub_1b0c(void) USB_ISR_USED;
static void sub_74c4(void) USB_ISR_USED;
static void sub_7584(void) USB_ISR_USED;
static s32  sub_5cb4(void) USB_ISR_USED;
static s32  sub_736c(void) USB_ISR_USED;
static s32  sub_73f4(void) USB_ISR_USED;
static SceUInt sub_51ac(void *common) USB_ISR_USED;
static s32  sub_5ec0(s32 arg) USB_ISR_USED;
static s32  sub_39c4(struct EndpointDescriptor *epDesc) USB_ISR_USED;
static s32  sub_6148(void) USB_ISR_USED;
static void sub_6530(void) USB_ISR_USED;
static s32  sub_65f8(UsbEpRing *ring) USB_ISR_USED;
static s32  sub_671c(UsbEpRing *ring) USB_ISR_USED;
static void sub_61e8(void) USB_ISR_USED;
static s32  sub_6900(UsbEpRing *ring) USB_ISR_USED;
static s32  sub_71b4(void) USB_ISR_USED;
static s32  sub_7254(void) USB_ISR_USED;
static void sub_741c(void) USB_ISR_USED;
static s32  sub_1e5c(s32 interfaceNum, s32 altSetting,
                     struct ConfigDescriptor *confDesc) USB_ISR_USED;
static s32  sub_302c(struct ConfigDescriptor *confDesc) USB_ISR_USED;
static s32  sub_5394(s32 ep) USB_ISR_USED;
static s32  sub_54dc(s32 ep) USB_ISR_USED;
static SceUInt sub_4fec(void *arg) USB_ISR_USED;
static SceUInt sub_5094(void *arg) USB_ISR_USED;
static void sub_4b60(void) USB_ISR_USED;
static s32  sub_6cf0(void) USB_ISR_USED;
static s32  sub_5a98(void) USB_ISR_USED;
static s32  sub_7620(void) USB_ISR_USED;
static s32  sub_7788(void) USB_ISR_USED;
static s32  sub_8b4c(void);
s32 sceUsb_driver_46EA407B(void);
s32 sceUsb_driver_1582F0A2(void);

/* Broadcast an EP0 control setup packet to every started driver's recvctl hook
   when the device is suspended-pending (unkF0 == 2); results are discarded. */
// Subroutine sub_1DD0 - Address 0x00001DD0
static void sub_1dd0(void)
{
    struct UsbDriver *drv;

    if (g_ctrl.unkF0 != 2)
        return;
    for (drv = g_ctrl.sysDriverList; drv != NULL; drv = drv->link)
        if (drv->recvctl)
            drv->recvctl(g_ctrl.setup.bmRequestType & 0x1f, -1, &g_ctrl.setup);
}

/*
 * Dispatch the current EP0 control setup packet to the driver that owns the
 * addressed recipient (device / interface / endpoint), returning that driver's
 * recvctl result (or -1 if nobody handled it). Non-owning drivers are notified
 * with an index of -1 so they can drop any state for the request.
 */
// Subroutine sub_1B90 - Address 0x00001B90
static s32 sub_1b90(void)
{
    struct UsbDriver *drv = g_ctrl.sysDriverList;
    s32 recip = g_ctrl.setup.bmRequestType & 0x1f;
    s32 ret = -1;

    if (recip == 1) {
        /* Interface recipient: find the driver whose assigned interface range
           contains the addressed interface and hand it the relative index. */
        s32 iface = (u8)g_ctrl.setup.wIndex;

        for (; drv != NULL; drv = drv->link) {
            s32 end = drv->intp->alternateSetting + drv->intp->numInterfaces;

            if (iface < end) {
                if (drv->recvctl)
                    ret = drv->recvctl(1, iface - drv->intp->alternateSetting,
                                       &g_ctrl.setup);
                for (drv = drv->link; drv != NULL; drv = drv->link)
                    if (drv->recvctl)
                        drv->recvctl(recip, -1, &g_ctrl.setup);
                return ret;
            }
            if (drv->recvctl)
                drv->recvctl(recip, -1, &g_ctrl.setup);
        }
        return ret;
    }

    if (recip == 2) {
        /* Endpoint recipient: find the driver that owns the addressed hardware
           endpoint and hand it the driver-relative endpoint number. */
        s32 epnum = g_ctrl.setup.wIndex & 0xf;

        for (; drv != NULL; drv = drv->link) {
            struct UsbEndpoint *found = NULL;
            s32 i;

            for (i = 0; i < drv->endpoints; i++) {
                if (drv->endp[i].busEndpNumber == epnum) {
                    found = &drv->endp[i];
                    break;
                }
            }
            if (found != NULL) {
                if (drv->recvctl)
                    ret = drv->recvctl(2, found->endpNumber, &g_ctrl.setup);
                for (drv = drv->link; drv != NULL; drv = drv->link)
                    if (drv->recvctl)
                        drv->recvctl(2, -1, &g_ctrl.setup);
                return ret;
            }
            if (drv->recvctl)
                drv->recvctl(2, -1, &g_ctrl.setup);
        }
        return ret;
    }

    /* Device recipient (0) or any other: offer the request to every driver. */
    for (; drv != NULL; drv = drv->link) {
        if (drv->recvctl) {
            s32 r = drv->recvctl(recip, 0, &g_ctrl.setup);
            if (r >= 0)
                ret = r;
        }
    }
    return ret;
}

/*
 * GET_DESCRIPTOR handler: build or point the EP0 response at the descriptor the
 * host asked for (device / configuration / string / device-qualifier /
 * other-speed-configuration) and queue it for transmission. Falls back to the
 * standard-request path (sub_1b90) for descriptor types it does not serve.
 */
// Subroutine sub_2000 - Address 0x00002000
static s32 sub_2000(void)
{
    u32 wValue = g_ctrl.setup.wValue;
    s32 descType = wValue >> 8;
    s32 descIdx = wValue & 0xff;
    s32 wLen = g_ctrl.setup.wLength;

    switch (descType) {
    case 1: {   /* DEVICE */
        USB_EP0_REQ.data = (g_ctrl.unkE0 == 2) ? g_ctrl.hsDevDescBuf
                                               : g_ctrl.devDescBuf;
        if (wLen >= 19)
            wLen = 18;
        break;
    }
    case 2:     /* CONFIGURATION */
    config_refetch:
        USB_EP0_REQ.data = (g_ctrl.unkE0 == 2) ? g_ctrl.hsGetDescBuf
                                               : g_ctrl.fsGetDescBuf;
        ((u8 *)USB_EP0_REQ.data)[1] = 2;
    config_tail:
        if (descIdx >= 2) {
            sub_1dd0();
            return -1;
        }
        {
            u16 total = ((u16 *)USB_EP0_REQ.data)[1];   /* wTotalLength */
            if (total < wLen)
                wLen = total;
        }
        sceKernelDcacheWritebackRange(USB_EP0_REQ.data, 64);
        break;
    case 3: {   /* STRING */
        void *p;

        if (descIdx == 0xEE) {
            sub_1b90();
            return -1;
        }
        if (g_ctrl.unk120 == NULL) {
            sub_1dd0();
            return -1;
        }
        if (descIdx == 0) {
            p = g_ctrl.unk120;
        } else if ((u32)descIdx <= (u32)g_ctrl.unk130) {
            p = *(void **)((char *)&g_ctrl + descIdx * 4 + 0x120);
        } else {
            char *base = g_ctrl.serialTmp;
            s32 k = (descIdx - g_ctrl.unk130) - 1;
            s32 j;

            if (base == NULL) {
                sub_1dd0();
                return -1;
            }
            for (j = 0; j < k; j++) {
                if (base[0] == 0) {
                    sub_1dd0();
                    return -1;
                }
                base += 64;
            }
            if (base[0] == 0) {
                sub_1dd0();
                return -1;
            }
            p = base;
        }
        {
            s32 bLen = *(u8 *)p;
            if (bLen < wLen)
                wLen = bLen;
        }
        USB_EP0_REQ.data = p;
        break;
    }
    case 6: {   /* DEVICE_QUALIFIER */
        if (g_ctrl.hsDevDescBuf == NULL) {
            sub_1dd0();
            return -1;
        }
        USB_EP0_REQ.data = (g_ctrl.unkE0 == 2) ? g_ctrl.fsQualDst
                                               : g_ctrl.hsQualDst;
        if (wLen >= 11)
            wLen = 10;
        break;
    }
    case 7: {   /* OTHER_SPEED_CONFIGURATION */
        void *osc;

        if (g_ctrl.unk100 == NULL) {
            sub_1dd0();
            return -1;
        }
        osc = (g_ctrl.unkE0 == 2) ? g_ctrl.fsGetDescBuf : g_ctrl.hsGetDescBuf;
        USB_EP0_REQ.data = osc;
        /* osc[1] = 7 is written before the NULL test on purpose: retail runs
           it in the delay slot of `bnez v1,0x20e4` (0x2224/0x2228), so the
           byte is stamped unconditionally. Faithful to 6.60. */
        ((u8 *)osc)[1] = 7;
        if (osc != NULL)
            goto config_tail;
        goto config_refetch;
    }
    default:
        sub_1b90();
        return -1;
    }

    {
        s32 ret;
        USB_EP0_REQ.size = wLen;
        ret = sceUsbbdReqSend(&USB_EP0_REQ);
        sub_1dd0();
        return ret;
    }
}

/* EP0 standard-request classifier: GET_DESCRIPTOR (bRequest 6) is served by
   sub_2000, every other request is stalled through sub_1dd0. */
// Subroutine sub_3950 - Address 0x00003950
static s32 sub_3950(struct DeviceRequest *req)
{
    if (req->bRequest == 6) {
        if (sceUsbbdAccessoryGetAuthStat() == 0)
            sub_8afc();
        return sub_2000();
    }
    sub_1dd0();
    return -1;
}

/*
 * Enable or disable the Tachyon USB-host bus clock. On the affected Tachyon
 * revisions (version field 0x80xxxx, baryon minor 50..63) a hardware control
 * bit must be toggled alongside the clock gate.
 */
// Subroutine sub_57FC - Address 0x000057FC
static void sub_57fc(s32 enable)
{
    u32 baryon = _sceSysconGetBaryonVersion();
    s32 intr = sceKernelCpuSuspendIntr();
    u32 minor = (baryon >> 16) & 0xff;

    if (enable) {
        if ((sceSysregGetTachyonVersion() & 0xFFE00000) == 0x800000
            && (u32)(minor - 50) >= 14)
            HW(0xBC1000C4) |= 1;
        sceSysreg_driver_6F3B6D7D();
    } else {
        /* Pair of sceSysreg_driver_6F3B6D7D on the enable path; retail imports
           0x87B61303 here, not sceSysregUsbhostBusClockDisable (0x4479C9BD). */
        sceSysreg_driver_87B61303();
        if ((sceSysregGetTachyonVersion() & 0xFFE00000) == 0x800000
            && (u32)(minor - 50) >= 14)
            HW(0xBC1000C4) &= ~1u;
    }
    sceKernelCpuResumeIntr(intr);
}

/* Reset one endpoint's descriptor ring to the idle/halted state. */
// Subroutine sub_5DD4 - Address 0x00005DD4
static void sub_5dd4(s32 ep)
{
    UsbEpRing *r = &USB_EPRING(ep);

    r->flags = 0;
    r->ctx->state = 255;
    r->r12 = 0;
}

/* Re-attach: re-enable USB charging if requested, then call every started
   driver's attach hook with the current speed selector. Returns the last
   attach hook's result (the new device state, stored into unkF0 by sub_74c4). */
// Subroutine sub_2234 - Address 0x00002234
static s32 sub_2234(void)
{
    struct UsbDriver *drv;
    s32 ret = 0;

    if (g_ctrl.chargingEnabled == 1)
        scePowerBatteryEnableUsbCharging();
    for (drv = g_ctrl.sysDriverList; drv != NULL; drv = drv->link)
        if (drv->attach) {
            /* Retail passes only the speed selector (a0); launder through void*
               so the one-argument call does not trip -Wcast-function-type. */
            void *attachFn = (void *)drv->attach;
            ret = ((s32 (*)(s32))attachFn)(g_ctrl.unkE0);
        }
    return ret;
}

/* Cancel every queued request on an endpoint (completion code -2). */
// Subroutine sub_30D8 - Address 0x000030D8
static s32 sub_30d8(s32 ep)
{
    UsbEpQueue *q = &USB_REQQ(ep);
    s32 intr = sceKernelCpuSuspendIntr();

    while (q->head != NULL)
        sub_27f4(q, -2);
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Register the module's system-event handler (suspend/resume notifications). */
// Subroutine sub_7564 - Address 0x00007564
static s32 sub_7564(void)
{
    return sceKernelRegisterSysEventHandler(&g_ctrl.sysEvent);
}

/* System-event worker for the suspend phase that powers the controller down for
   sleep: stop the drivers if the device was enumerated, gate the clocks and,
   on the early Baryon revisions, pull the external D+ pull-up down over GPIO,
   then detach the accessory back-end. */
// Subroutine sub_7620 - Address 0x00007620
static s32 sub_7620(void)
{
    s32 baryon;

    if (g_ctrl.unkE4 == 32)              /* already powered down */
        return 0;
    g_ctrl.unkE4 = 32;
    if (g_ctrl.unkE8 == 512 && g_ctrl.unkEC == 32)
        sub_38bc();
    if (g_ctrl.unkF0 == 2) {
        s32 i;
        sub_22b0();
        for (i = 0; i < g_ctrl.totalEndpoints; i++)
            sub_26d4(i);
        g_ctrl.unkF0 = 1;
    }
    if (g_ctrl.hsDevDescBuf != NULL)
        g_ctrl.unkE0 = 2;
    sceKernelDisableIntr(59);
    sceKernelDisableIntr(58);
    sub_57fc(0);
    sub_58d8(0);
    if (g_ctrl.unkE8 == 512) {
        baryon = (_sceSysconGetBaryonVersion() >> 16) & 0xFF;
        if ((u32)(baryon - 48) < 2) {
            HW(USB_TACHYON_CTRL) |= 1;
            sceGpioPortClear(4);
            sceGpioSetPortMode(2, 2);
        }
    }
    sub_8b74();
    g_ctrl.unkEC = 16;
    sub_79c();
    return 0;
}

/* System-event worker for the resume phase that powers the controller back up:
   re-latch the controller, re-select and attach the accessory back-end, and if
   the device was running before sleep restore its clocks and D+ line. */
// Subroutine sub_7788 - Address 0x00007788
static s32 sub_7788(void)
{
    s32 baryon;

    if (g_ctrl.unkE4 == 16)              /* already powered up */
        return 0;
    HW(0xBC000050) |= 0x20000;
    sceSysregUsbAcquireIntr(sceSysregUsbQueryIntr());
    pspSync();
    sub_89cc();
    sub_57fc(1);
    g_ctrl.unkE4 = 16;
    if (sceSysregUsbGetConnectStatus() != 0)
        g_ctrl.unkEC = 32;
    sub_79c();
    sceKernelEnableIntr(58);
    sceKernelEnableIntr(59);
    if (g_ctrl.unkE8 != 512)             /* was not running before sleep */
        return 0;
    baryon = (_sceSysconGetBaryonVersion() >> 16) & 0xFF;
    if ((u32)(baryon - 48) < 2) {
        sceGpioSetPortMode(2, 0);
        sceGpioPortSet(4);
        HW(USB_TACHYON_CTRL) &= ~1;
    }
    sub_58d8(1);
    sub_8a68();
    sub_8aa8();
    if (g_ctrl.unkEC != 32)
        return 0;
    sub_5d88();
    return 0;
}

/* The registered system-event handler: it only acts on the three phases of the
   suspend/resume sequence that the USB controller participates in. */
// Subroutine sub_75A4 - Address 0x000075A4
static s32 sub_75a4(s32 eventId, char *eventName __attribute__((unused)),
                    void *param __attribute__((unused)),
                    s32 *result __attribute__((unused)))
{
    switch (eventId) {
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_14:    /* 0x0000400E */
        return sub_7620();
    case SCE_SYSTEM_RESUME_EVENT_PHASE0_14:     /* 0x0001000E */
        return sub_7788();
    case SCE_SYSTEM_RESUME_EVENT_PHASE1_2:      /* 0x00100002 */
        return sub_8b4c();
    default:
        return 0;
    }
}

/* Select the accessory host-power back-end from the connected power type and
   reset its state, then invoke its probe entry (vtable slot 0). */
// Subroutine sub_89CC - Address 0x000089CC
static void sub_89cc(void)
{
    if (g_ctrl.accBackend == NULL) {
        if (_sceSysconGetUsbPowerType() != 0)
            g_ctrl.accBackend = &g_ctrl.accHostPower;
        else
            g_ctrl.accBackend = &g_ctrl.accNoPower;
    }
    g_ctrl.accHostPowerStat = 0;
    g_ctrl.accAuthStat = 0;
    g_ctrl.accBackend->attach();
}

/* Accessory host-power back-end: drop host power if it was taken (vtable slot
   3) and run the detach entry (vtable slot 1). */
// Subroutine sub_8B74 - Address 0x00008B74
static void sub_8b74(void)
{
    if (g_ctrl.accHostPowerStat != 0) {
        g_ctrl.accBackend->powerOff();
        g_ctrl.accHostPowerStat = 0;
    }
    g_ctrl.accBackend->detach();
}

/* Accessory refresh entry (vtable slot 4): run the selected back-end's own
   settle routine. On resume the sysevent worker calls it to let the host-power
   source finish any change it had in flight. */
// Subroutine sub_8B4C - Address 0x00008B4C
static s32 sub_8b4c(void)
{
    return g_ctrl.accBackend->sync();
}

/* ---------------------------------------------------------------------- *
 *  No-power accessory back-end (g_ctrl.accNoPower).                      *
 *                                                                        *
 *  Drives host power over GPIO port 23 (output / Hi-Z) with the 5V rail  *
 *  on GPIO 0x800000. Used when the connected accessory has no power type *
 *  reported by syscon.                                                   *
 * ---------------------------------------------------------------------- */

/* Slot 0 (attach): make GPIO 23 an output and clear the 5V rail. */
// Subroutine sub_8BD0 - Address 0x00008BD0
static s32 sub_8bd0(void)
{
    s32 ret = sceGpioSetPortMode(23, 0);
    if (ret >= 0) {
        sceGpioPortClear(0x800000);
        ret = 0;
    }
    return ret;
}

/* Slot 1 (detach): return GPIO 23 to its default (mode 2). */
// Subroutine sub_8C0C - Address 0x00008C0C
static s32 sub_8c0c(void)
{
    sceGpioSetPortMode(23, 2);
    return 0;
}

/* Slot 2 (power on): raise the 5V rail. */
// Subroutine sub_8C30 - Address 0x00008C30
static s32 sub_8c30(void)
{
    return sceGpioPortSet(0x800000);
}

/* Slot 3 (power off): drop the 5V rail. */
// Subroutine sub_8C4C - Address 0x00008C4C
static s32 sub_8c4c(void)
{
    return sceGpioPortClear(0x800000);
}

/* Slot 4 (sync): nothing to settle for the GPIO back-end. */
// Subroutine sub_8C68 - Address 0x00008C68
static s32 sub_8c68(void)
{
    return 0;
}

/* ---------------------------------------------------------------------- *
 *  Host-power accessory back-end (g_ctrl.accHostPower).                  *
 *                                                                        *
 *  Drives host power by asking syscon (command 0x55) to switch the 5V    *
 *  supply and tracks the request through a small coalescing state        *
 *  machine over accPwrInFlight/accPwrPending, so a new request issued     *
 *  while a syscon command is still running is deferred until it          *
 *  completes in sub_892C.                                                *
 * ---------------------------------------------------------------------- */

static s32 sub_88d8(s32 level);
static s32 sub_892c(SceSysconPacket *packet, void *argp);
static void sub_8d1c(s32 enable, void *argp);

/* Issue the syscon 5V-supply command (tx: 0x55, len 3, level) asynchronously,
   with sub_892C as its completion callback. */
// Subroutine sub_88D8 - Address 0x000088D8
static s32 sub_88d8(s32 level)
{
    s32 ret;

    g_ctrl.accSysconPkt.tx[0] = 0x55;
    g_ctrl.accSysconPkt.tx[1] = 3;
    g_ctrl.accSysconPkt.tx[2] = (u8)level;
    ret = sceSysconCmdExecAsync(&g_ctrl.accSysconPkt, 0, sub_892c, NULL);
    return (ret < 0) ? ret : 0;
}

/* Completion callback for the 5V-supply command: when the command finishes,
   issue the pending request (if any) and, for a power-on command that the
   supply has not acknowledged yet, ask to be run again. */
// Subroutine sub_892C - Address 0x0000892C
static s32 sub_892c(SceSysconPacket *packet, void *argp __attribute__((unused)))
{
    s32 level;

    /* rx[2] == 0x82 marks the command acknowledged; otherwise, a power-on
       (tx[2] == 1) that syscon still reports as off and with nothing newer
       queued is retried (callback return 2). */
    if (packet->rx[2] != 0x82 && packet->tx[2] == 1
        && sceSyscon_driver_DF20C984() == 0 && g_ctrl.accPwrPending == -1)
        return 2;

    level = g_ctrl.accPwrPending;
    if (level == -1) {
        g_ctrl.accPwrInFlight = -1;
        return 0;
    }
    g_ctrl.accPwrPending = -1;
    g_ctrl.accPwrInFlight = level;
    if (sub_88d8(level) < 0)
        g_ctrl.accPwrInFlight = -1;
    return 0;
}

/* syscon external-power state callback: when we are meant to be supplying host
   power (accHostPowerStat != 0) and the external source has dropped, drive our
   own 5V supply on; in every other case drive it off.
   (inferred: the callback's argument is 0 when the external supply is absent.) */
// Subroutine sub_8D1C - Address 0x00008D1C
static void sub_8d1c(s32 enable, void *argp __attribute__((unused)))
{
    if (g_ctrl.accHostPowerStat != 0 && enable == 0)
        sub_8760();
    else
        sub_87fc();
}

/* Slot 0 (attach): reset the request state and register the cable callback. */
// Subroutine sub_8C70 - Address 0x00008C70
static s32 sub_8c70(void)
{
    g_ctrl.accPwrPending = -1;
    g_ctrl.accPwrInFlight = -1;
    sceSyscon_driver_6C388E02(sub_8d1c, NULL);
    return 0;
}

/* Slot 1 (detach): unregister the cable callback and drain any in-flight
   command. */
// Subroutine sub_8CAC - Address 0x00008CAC
static s32 sub_8cac(void)
{
    sceSyscon_driver_6C388E02(NULL, NULL);
    while (g_ctrl.accPwrInFlight != -1) {
        if (sceSysconCmdSync(&g_ctrl.accSysconPkt, 0) < 0)
            break;
    }
    return 0;
}

/* Slot 2 (power on): request the 5V supply on, coalescing with any command
   already running. */
// Subroutine sub_8760 - Address 0x00008760
static s32 sub_8760(void)
{
    if (sceSyscon_driver_DF20C984() != 0)   /* supply not available */
        return 0;
    switch (g_ctrl.accPwrInFlight) {
    case -1:                                /* idle: issue it now */
        sub_88d8(1);
        g_ctrl.accPwrInFlight = 1;
        break;
    case 0:                                 /* off command running: queue on */
        if (g_ctrl.accPwrPending == -1)
            g_ctrl.accPwrPending = 1;
        break;
    case 1:                                 /* on command running: cancel a queued off */
        if (g_ctrl.accPwrPending == 0)
            g_ctrl.accPwrPending = -1;
        break;
    default:
        break;
    }
    return 0;
}

/* Slot 3 (power off): request the 5V supply off, coalescing with any command
   already running. */
// Subroutine sub_87FC - Address 0x000087FC
static s32 sub_87fc(void)
{
    switch (g_ctrl.accPwrInFlight) {
    case 0:                                 /* off command running: cancel a queued on */
        if (g_ctrl.accPwrPending == 1)
            g_ctrl.accPwrPending = -1;
        break;
    case 1:                                 /* on command running: queue off */
        if (g_ctrl.accPwrPending == -1)
            g_ctrl.accPwrPending = 0;
        break;
    case -1:                                /* idle: issue it now */
        sub_88d8(0);
        g_ctrl.accPwrInFlight = 0;
        break;
    default:
        break;
    }
    return 0;
}

/* Slot 4 (sync): block until the in-flight command finishes. */
// Subroutine sub_8884 - Address 0x00008884
static s32 sub_8884(void)
{
    s32 ret;

    if (g_ctrl.accPwrInFlight == -1)
        return 0;
    ret = sceSysconCmdSync(&g_ctrl.accSysconPkt, 1);
    if (ret < 0)
        return 0;
    if (ret != 0)
        return 0x80010010;              /* inferred: syscon-busy error */
    return 0;
}

/* USB interrupt 58 handler: the controller signalled bus suspend. */
// Subroutine sub_71B4 - Address 0x000071B4 (intr 58)
static s32 sub_71b4(void)
{
    sceSysregUsbAcquireIntr(1);
    g_ctrl.unkEC = 32;
    sub_79c();
    if (g_ctrl.unkE8 != 512)
        return -1;
    if (g_ctrl.unkE4 != 16)
        return -1;
    sub_8a68();
    sceSysregUsbResetDisable();
    if (sceSysregUsbQueryIntr() & 4)
        sceSysregUsbAcquireIntr(4);
    pspSync();
    sceKernelEnableIntr(57);
    return -1;
}

/* USB interrupt 59 handler: the controller signalled bus resume. */
// Subroutine sub_7254 - Address 0x00007254 (intr 59)
static s32 sub_7254(void)
{
    sceSysregUsbAcquireIntr(2);
    g_ctrl.unkEC = 16;
    if (g_ctrl.unkE8 == 512 && g_ctrl.unkE4 == 16) {
        sub_38bc();
        sub_8a68();
        sub_8aa8();
        if (g_ctrl.unkF0 == 2) {
            s32 intr = sceKernelCpuSuspendIntr();
            s32 i;

            sub_22b0();
            for (i = 0; i <= 9; i++) {
                UsbEpRing *r = &USB_EPRING(i);
                r->flags = 0;
                r->ctx->state = 255;
                r->r12 = 0;
            }
            for (i = 0; i < g_ctrl.totalEndpoints; i++)
                sub_26d4(i);
            sceKernelCpuResumeIntr(intr);
        }
    }
    g_ctrl.unkF0 = 1;
    sub_79c();
    return -1;
}

/* Tear down the active configuration for suspend: quiesce the driver tree,
   zero the controller bookkeeping and reset every endpoint ring. */
// Subroutine sub_741C - Address 0x0000741C
static void sub_741c(void)
{
    s32 oldF0 = g_ctrl.unkF0;
    s32 ep;

    if (oldF0 == 4)
        return;
    g_ctrl.unkF0 = 4;
    USB_SAVED_F0 = oldF0;
    if (oldF0 == 2)
        sub_22b0();
    sub_79c();
    USB_CLEARFIFO_MASK = 0;
    USB_DMA_BUSY = 0;
    USB_EP0_PKT = 0;
    for (ep = 0; ep < g_ctrl.totalEndpoints; ep++) {
        USB_EPRING(ep).flags = 0;
        USB_EPRING(ep).r12 = 0;
        sub_26d4(ep);
    }
}

/* EP0 control-request classifier by request type: standard requests go to the
   descriptor engine (sub_3950), class/vendor requests to the driver dispatch
   (sub_1b90, result floored at -1), reserved type rejected. */
// Subroutine sub_1B0C - Address 0x00001B0C
static s32 sub_1b0c(void)
{
    s32 type = g_ctrl.setup.bmRequestType & 0x60;

    if (type == 0x20 || type == 0x40) {         /* class or vendor */
        s32 r = sub_1b90();
        return (r >= 0) ? r : -1;
    }
    if (type == 0)                              /* standard */
        return sub_3950(&g_ctrl.setup);
    return -1;                                  /* reserved */
}

/* Re-activate the configuration on resume: pick the new device state (re-attach
   drivers if the pre-suspend state was 2) and re-arm every endpoint. */
// Subroutine sub_74C4 - Address 0x000074C4
static void sub_74c4(void)
{
    s32 ep;

    if (g_ctrl.unkF0 != 4)
        return;
    if (USB_SAVED_F0 == 2)
        g_ctrl.unkF0 = sub_2234();
    else
        g_ctrl.unkF0 = 1;
    sub_79c();
    for (ep = 0; ep < g_ctrl.totalEndpoints; ep++)
        sub_3c10(ep);
}

/* Unregister the module's system-event handler. */
// Subroutine sub_7584 - Address 0x00007584
static void sub_7584(void)
{
    sceKernelUnregisterSysEventHandler(&g_ctrl.sysEvent);
}

/* Stop the interrupt engine: disable and release every USB interrupt, drop the
   host bus clock, unregister the sysevent handler and detach the accessory. */
// Subroutine sub_5CB4 - Address 0x00005CB4
static s32 sub_5cb4(void)
{
    if (g_ctrl.unk190 == 0)
        return 0;
    sceKernelPowerLock(0);
    sceKernelDisableIntr(59);
    sceKernelDisableIntr(58);
    sub_57fc(0);
    sub_58d8(0);
    sub_7584();
    sceKernelPowerUnlock(0);
    sceKernelReleaseIntrHandler(56);
    sceKernelReleaseIntrHandler(57);
    sceKernelReleaseIntrHandler(59);
    sceKernelReleaseIntrHandler(58);
    sceKernelReleaseIntrHandler(26);
    sub_8b74();
    return 0;
}

/* USB interrupt 57 handler: VBUS/connect change. Debounce through a 0.25s alarm
   on older Tachyon revisions, or handle immediately (sub_51ac) on newer ones. */
// Subroutine sub_736C - Address 0x0000736C (intr 57)
static s32 sub_736c(void)
{
    sceSysregUsbAcquireIntr(4);
    if (g_ctrl.unkEC == 16)
        return -1;
    /* USB_HW_TAG (@0x47C) is really the connect-debounce alarm delay in us. */
    if (sceSysregGetTachyonVersion() > 0x4FFFFF)
        sub_51ac(&USB_EPRING(0));
    else
        USB_ALARM_ID = sceKernelSetAlarm(USB_HW_TAG, sub_51ac, &USB_EPRING(0));
    return -1;
}

/* USB interrupt 56 handler: controller requested a full reconfigure. */
// Subroutine sub_73F4 - Address 0x000073F4 (intr 56)
static s32 sub_73f4(void)
{
    sceSysregUsbAcquireIntr(8);
    sub_74c4();
    return -1;
}

/*
 * Bus-reset handler: once the controller reports a reset, invalidate the speed
 * selector, quiesce all ten endpoint rings (force each descriptor word's
 * ownership bits, halt the queue, cancel any pending ring alarm), then program
 * the controller's global/DMA registers, re-enable the EP0 and reconfigure
 * interrupts, raise the D+ pull-up and arm the connect poll. Registered as the
 * connect-debounce alarm handler, so it takes (and ignores) the alarm common.
 */
// Subroutine sub_51AC - Address 0x000051AC
static SceUInt sub_51ac(void *common)
{
    s32 i;

    (void)common;
    if (g_ctrl.unkEC == 16)
        return 0;
    g_ctrl.unkE0 = -1;
    USB_PKT_READY = 0;
    USB_CLEARFIFO_MASK = 0;
    USB_DMA_BUSY = 0;
    USB_EP0_PKT = 0;
    for (i = 0; i <= 9; i++) {
        UsbEpRing *r = &USB_EPRING(i);

        *(u32 *)r->r16 |= 0xC0000000u;
        *(u32 *)r->r16 |= 0x08000000u;
        *(u32 *)r->r20 |= 0xC0000000u;
        *(u32 *)r->r20 |= 0x08000000u;
        r->r24 = 0;
        r->flags = 0;
        r->ctx->state = 255;
        r->r12 = 0;
        if (r->r32 > 0) {
            sceKernelCancelAlarm(r->r32);
            r->r32 = 0;
        }
    }
    {
        s32 ctrl = (g_ctrl.chargingEnabled == 0) ? 168 : 160;

        if (g_ctrl.hsDevDescBuf == NULL)
            ctrl |= 1;
        HW(USB_HW_BASE + 0x400) = ctrl;
    }
    HW(USB_HW_x404) = 0x610;
    HW(USB_HW_BASE + 0x41C) = 0;
    HW(USB_HW_DMA_ARM) = HW(USB_HW_DMA_ARM);
    HW(USB_HW_REQ_START) = HW(USB_HW_REQ_START);
    HW(USB_HW_DMA_FLAG) = -73;
    HW(USB_HW_DMA_ENABLE) = -1;
    pspSync();
    sceKernelEnableIntr(26);
    if (sceSysregUsbQueryIntr() & 8)
        sceSysregUsbAcquireIntr(8);
    pspSync();
    sceKernelEnableIntr(56);
    sceSysreg_driver_1561BCD2();   /* inferred: sceSysregUsbDplusPullUp */
    HW(USB_HW_x404) = 528;
    if (g_ctrl.hsDevDescBuf == NULL)
        sub_5ec0(1);
    USB_ALARM_ID = -1;
    return 0;
}

/*
 * Program one endpoint's hardware from its descriptor: reset the request queue,
 * record the transfer type / direction / max packet size, and load the TX
 * (EP_A) or RX (EP_B) register bank accordingly. Isochronous IN endpoints
 * double-buffer and carry the polling interval in the ring's r28 slot.
 */
// Subroutine sub_39C4 - Address 0x000039C4
static s32 sub_39c4(struct EndpointDescriptor *epDesc)
{
    s32 ep     = epDesc->bEndpointAddress & 0xf;
    s32 dir    = epDesc->bEndpointAddress & 0x80;
    s32 type   = epDesc->bmAttributes & 3;
    s32 maxpkt = epDesc->wMaxPacketSize;
    UsbEpQueue *q    = &USB_REQQ(ep);
    UsbEpRing  *ring = &USB_EPRING(ep);
    UsbEpDma   *dma  = &USB_DMACUR(ep);

    sub_26d4(ep);
    q->active = type;
    q->state  = dir;
    q->q12    = maxpkt;
    q->tail   = NULL;
    q->head   = NULL;
    if (dma->descBase != NULL)
        dma->descBase->buf = dma->d0;

    if (dir == 128) {
        /* IN endpoint: program the TX register bank. */
        ring->r4 = (type == 1) ? maxpkt * 2 : maxpkt;   /* iso double-buffers */
        if (type == 1)
            ring->r28 = type << (epDesc->bInterval - 1);
        HW(USB_HW_EP_A(ep))       = type * 16 | 0x102;
        ring->flags |= 0x8;
        HW(USB_HW_EP_A(ep) + 8)   = (u32)ring->r4 >> 2;
        HW(USB_HW_EP_A(ep) + 0xC) = q->q12;
        HW(USB_HW_EP_A(ep) + 4)   = HW(USB_HW_EP_A(ep) + 4);
    } else {
        /* OUT endpoint: program the RX register bank. */
        ring->r4 = maxpkt;
        HW(USB_HW_EP_B(ep))       = type * 16 | 0x80;
        ring->flags &= ~0x8;
        HW(USB_HW_EP_B(ep) + 0xC) = q->q12;
        HW(USB_HW_EP_B(ep) + 4)   = HW(USB_HW_EP_B(ep) + 4);
        pspSync();
        HW(USB_HW_DMA_ENABLE) &= ~(1u << (ep + 16));
    }
    return 0;
}

/*
 * Enable the combined configuration in hardware: record the active speed,
 * program the EP0 register bank from the device descriptor's bMaxPacketSize0,
 * then walk the serialized configuration tree writing one packed endpoint
 * descriptor word per endpoint into the controller's descriptor table at
 * 0xBD800504+, and finally arm the global DMA/endpoint registers.
 */
// Subroutine sub_5EC0 - Address 0x00005EC0
static s32 sub_5ec0(s32 arg)
{
    struct UsbConfiguration *cfg;
    struct ConfigDescriptor *cd;
    struct UsbInterfaces *ia;
    struct UsbIfDesc *id;
    struct EndpointDescriptor *ep;
    u8 *devDesc;
    u8 maxp0;
    s32 ig, hwIdx;

    g_ctrl.unkE0 = arg;
    if (arg == 2) {
        cfg = (struct UsbConfiguration *)g_ctrl.unk100;    /* HS combined config */
        devDesc = (u8 *)g_ctrl.hsDevDescBuf;
    } else {
        cfg = (struct UsbConfiguration *)g_ctrl.fsConfigBuf;    /* FS combined config */
        devDesc = (u8 *)g_ctrl.devDescBuf;
    }

    if (USB_DMACUR(0).descBase != NULL)
        USB_DMACUR(0).descBase->buf = USB_DMACUR(0).d0;

    maxp0 = devDesc[7];                                     /* bMaxPacketSize0 */
    *(s32 *)((char *)USB_REQQ(0).q0 + 8) = 0;
    HW(USB_HW_BASE + 0x504) = (u32)maxp0 << 19;
    HW(USB_HW_BASE + 0x000) = 2;
    *(s32 *)((char *)&g_ctrl + 0x10) = maxp0;
    HW(USB_HW_BASE + 0x008) = maxp0 >> 2;
    USB_EP0RING->r4 = maxp0;
    HW(USB_HW_BASE + 0x00C) = maxp0;
    USB_EPRING(0).r4 = maxp0;
    HW(USB_HW_BASE + 0x200) = 0;
    HW(USB_HW_BASE + 0x20C) = maxp0;

    cd = cfg->confDesc;
    ia = cfg->interfaces;
    id = (struct UsbIfDesc *)cfg->infp;
    ep = cfg->endp;
    hwIdx = 1;
    for (ig = 0; ig < cd->bNumInterfaces; ig++) {
        s32 setting;
        s32 numSettings = ia->num;
        for (setting = 0; setting < numSettings; setting++) {
            s32 e;
            s32 numEp = id->bNumEndpoints;
            for (e = 0; e < numEp; e++) {
                s32 type = ep->bmAttributes & 3;
                u32 word = (ep->bEndpointAddress & 0xf)
                         | (((ep->bEndpointAddress >> 7) & 1) << 4)
                         | ((u32)type << 5)
                         | 0x80u
                         | ((u32)ig << 11)
                         | ((u32)setting << 15)
                         | ((u32)ep->wMaxPacketSize << 19)
                         | ((type == 1) ? (1u << 30) : 0u);
                HW(USB_HW_BASE + 0x504 + hwIdx * 4) = word;
                hwIdx++;
                ep++;
            }
            id++;
        }
        ia++;
    }

    HW(USB_HW_BASE + 0x004) = HW(USB_HW_BASE + 0x004);
    HW(USB_HW_BASE + 0x204) = HW(USB_HW_BASE + 0x204);
    pspSync();
    HW(USB_HW_DMA_FLAG) = (u32)-92;
    HW(USB_HW_DMA_ENABLE) = 0xFFFEFFFFu;
    *USB_DMA_DESC0 &= ~0xC0000000u;
    *USB_DMA_DESC0 &= ~0x30000000u;
    HW(USB_HW_BASE + 0x210) = (u32)USB_DMA_DESC0 & 0x1FFFFFFF;
    HW(USB_HW_x404) |= 0xC;
    USB_EPRING(0).flags |= 0x8;
    USB_EP0RING->flags &= ~0x8;
    HW(USB_HW_BASE + 0x200) |= 0x100;
    return 0;
}

/*
 * Harvest a completed EP0 SETUP packet from the controller's DMA descriptor:
 * when the descriptor word shows the SETUP-received status (0x80000000) and no
 * ClearFIFO is pending, copy the 8 setup bytes out of the descriptor into the
 * control scratch buffer. Always clears the descriptor's ownership/status bits.
 */
// Subroutine sub_6148 - Address 0x00006148
static s32 sub_6148(void)
{
    u32 *desc = USB_DMA_DESC0;
    s32 ret;

    if ((*desc & 0xF0000000) == 0x80000000) {
        ret = 0;
        if ((USB_CLEARFIFO_MASK & 1) == 0)
            sceKernelMemcpy((void *)((char *)&g_ctrl + 0x134), desc + 2, 8);
        else
            ret = -1;
    } else {
        ret = -1;
    }

    *USB_DMA_DESC0 &= ~0xC0000000u;
    *USB_DMA_DESC0 &= ~0x30000000u;
    return ret;
}

/*
 * When the controller is idle (no DMA busy and no pending EP0 packet), re-arm
 * the RX side of every OUT endpoint whose ring is flagged ready (flags bit3) by
 * setting the EP_B kick bit; EP0 is handled first, then endpoints 1..N-1.
 */
// Subroutine sub_6530 - Address 0x00006530
static void sub_6530(void)
{
    s32 busy = (USB_DMA_BUSY | USB_EP0_PKT) & 0xffff;
    s32 ep;

    if (busy == 0) {
        if ((USB_EPRING(0).flags >> 3) & 1)
            HW(USB_HW_EP_B(0)) |= 0x100;
    }
    for (ep = 1; ep < g_ctrl.totalEndpoints; ep++) {
        if (((USB_EPRING(ep).flags >> 3) & 1)
                && USB_REQQ(ep).state != 128
                && busy == 0)
            HW(USB_HW_EP_B(ep)) |= 0x100;
    }
}

/*
 * Arm one DMA descriptor for a ring: pull the pending request from the queue
 * context, compute this chunk's length (min of the remaining bytes and the
 * per-transfer max), fill the controller's descriptor word (ownership bit27,
 * length, and for isochronous transfers the next frame number), publish the
 * buffer address, then hand the descriptor's physical address to the endpoint's
 * TX register bank and kick it. Returns the chunk length, or -1 if nothing to do.
 */
// Subroutine sub_65F8 - Address 0x000065F8
static s32 sub_65f8(UsbEpRing *ring)
{
    UsbEpQueue *ctx = ring->ctx;
    char *req  = (char *)ctx->q0;
    char *xfer = (char *)ctx->head;
    volatile u32 *desc = (volatile u32 *)ring->r16;
    s32 maxChunk = ctx->q12;
    s32 ep = *(s32 *)(req + 4);
    s32 offset, total, rem, len;
    char *bufp;

    if (xfer == NULL)
        return -1;
    if ((ring->flags >> 10) & 1)
        return -1;
    ring->flags = (ring->flags | 0x400) & ~0x2;

    offset = *(s32 *)(xfer + 20);
    total  = *(s32 *)(xfer + 8);
    rem = total - offset;
    len = (maxChunk < rem) ? maxChunk : rem;
    bufp = *(char **)(xfer + 36) + offset;

    if (len == 0 && *(s32 *)(xfer + 12) != 1)
        return 0;

    *desc = (*desc & ~0xF0000000u) | 0x08000000u;
    *(volatile u16 *)desc = (u16)len;
    if (ctx->active == 1) {                         /* isochronous: stamp the frame */
        u32 status = HW(USB_HW_STATUS);
        s32 interval = ring->r28;
        u32 fnum = ((((status >> 18) & 0x7FF) + 1) | (u32)(interval - 1)) & 0x7FF;
        *desc = (*desc & ~(0x7FFu << 16)) | (fnum << 16);
    }
    *(volatile u32 *)((char *)desc + 8) = (u32)bufp;
    (void)*(volatile u32 *)((char *)desc + 8);
    if (len == 0)
        ring->flags |= 0x2;
    HW(USB_HW_EP_A(ep) + 0x14) = (u32)desc & 0x1FFFFFFF;
    pspSync();
    HW(USB_HW_EP_A(ep)) |= 0x8;
    return len;
}

/*
 * Service a completed DMA descriptor on a ring. Accounts the bytes transferred,
 * marks the descriptor consumed, then either re-arms the next chunk (more data
 * or a terminating zero-length packet), unwinds a halted/cancelled endpoint, or
 * reports the whole request complete (and re-primes EP0 RX). Returns 0 on a
 * handled completion, -1 when the descriptor was not ready.
 */
// Subroutine sub_671C - Address 0x0000671C
static s32 sub_671c(UsbEpRing *ring)
{
    UsbEpQueue *ctx = ring->ctx;
    s32 flags = ring->flags;
    volatile u32 *desc = (volatile u32 *)ring->r16;
    char *req  = (char *)ctx->q0;
    char *xfer = (char *)ctx->head;
    s32 ep = *(s32 *)(req + 4);
    u32 word, status;
    s32 f, total, off;

    if (xfer == NULL)
        return -1;
    ring->flags = flags & ~0x400;           /* no longer in flight */

    word = *desc;
    status = word & 0xF0000000;
    if (status == 0x40000000)
        return -1;                          /* still owned by the controller */
    if (status == 0x80000000) {
        if ((flags & 0x300) == 0)
            *(s32 *)(xfer + 20) += (u16)*desc;   /* advance by bytes received */
    }
    *desc = word | 0xC0000000u;             /* mark consumed */

    f = ring->flags;
    if (f & 0xc0) {
        if ((f >> 9) & 1)
            sub_26d4(ep);
        if ((ring->flags >> 6) & 1)
            sub_3c10(ep);
        else
            sub_3e34(ep);
        return 0;
    }
    if ((f >> 9) & 1) {
        sub_26d4(ep);
        return 0;
    }
    if ((f >> 8) & 1) {
        sceUsbbdReqCancel((struct UsbdDeviceReq *)xfer);
        return 0;
    }

    total = *(s32 *)(xfer + 8);
    off   = *(s32 *)(xfer + 20);
    if ((u32)total < (u32)off)
        goto done;
    if (total != off) {
        sub_65f8(ring);                     /* more data to transfer */
        return 0;
    }
    /* whole buffer sent: append a terminating zero-length packet when the size
       is an exact multiple of the max packet and the request asked for one. */
    if ((total % ctx->q12) == 0 && *(s32 *)(xfer + 12) != 0 && ((f >> 1) & 1) == 0) {
        sub_65f8(ring);
        return 0;
    }

done:
    if (ep != 0) {
        sub_27f4(ctx, 0);
        return 0;
    }
    if (USB_DMA_BUSY != 0 || USB_EP0_PKT != 0)
        return 0;
    USB_EPRING(0).flags |= 0x8;
    HW(USB_HW_EP_B(0)) |= 0x100;
    return 0;
}

/*
 * Bus state-change sweep, driven by the controller-active bit (STATUS 0x8000).
 * When the bus comes active it finishes any EP0 control phase, re-arms the live
 * descriptors, and completes pending requests; when the bus drops it tears down
 * each endpoint's in-flight descriptor and completes its request. Each endpoint
 * whose ring still owns a descriptor is finalized (ownership bits -> 3) and its
 * request handed to the detach (sub_4328) or normal (sub_40b8) completion path.
 */
// Subroutine sub_61E8 - Address 0x000061E8
static void sub_61e8(void)
{
    s32 ep;

    if ((HW(USB_HW_STATUS) & 0x8000) != 0) {
        /* --- bus active --- */
        s32 pkt = USB_EP0_PKT;
        USB_CLEARFIFO_MASK = 0;
        USB_DMA_BUSY = 0;
        if (pkt != 0) {
            HW(USB_HW_GLOBAL) |= 0x100;
            if (pkt == 1) {
                HW(USB_HW_REQ_START) = 1;
                pspSync();
                HW(USB_HW_DMA_ENABLE) &= ~0x1u;
            }
            USB_EP0_PKT = 0;
            USB_EP0RING->flags |= 0x8;
        }

        for (ep = 0; ep < g_ctrl.totalEndpoints; ep++) {
            UsbEpRing *r = &USB_EPRING(ep);
            UsbEpRing *rr;
            UsbEpQueue *c2;
            s32 fl = r->flags;
            char *xfer;

            if ((fl & 0xc0) == 0)
                continue;

            if (r->ctx->state != 128) {        /* finalize the live OUT descriptor */
                u32 *d;
                s32 sel;
                if ((fl >> 7) & 1)
                    HW(USB_HW_EP_B(ep)) |= 0x1;
                sel = r->r24;
                d = (u32 *)*(s32 *)((char *)r + 16 + sel * 4);
                *d |= 0xC0000000u;
                r->flags &= ~0x400;
            }

            if (ep == 0) {
                r->flags &= ~0xC0;
                rr = USB_EP0RING;
            } else {
                rr = r;
            }
            c2 = rr->ctx;
            if (c2->state != 0) {
                HW(USB_HW_EP_A(ep)) |= 0x2;
                if ((rr->flags >> 7) & 1)
                    HW(USB_HW_EP_A(ep)) |= 0x1;
            }
            rr->flags &= ~0xC0;
            xfer = (char *)c2->head;
            if (xfer != NULL) {
                if (*(s32 *)(xfer + 24) == 2)
                    sub_4328(ep);
                else
                    sub_40b8(ep);
            }
        }
    } else {
        /* --- bus inactive (disconnect / suspend) --- */
        for (ep = 0; ep < g_ctrl.totalEndpoints; ep++) {
            UsbEpRing *r = &USB_EPRING(ep);
            UsbEpRing *rr;
            UsbEpQueue *c;
            s32 n, sel;
            u32 *d;
            char *xfer;

            if (((r->flags >> 6) & 1) == 0)
                continue;
            n = r->r12 - 1;
            r->r12 = n;
            if (n != 0)
                continue;

            USB_CLEARFIFO_MASK &= ~(1 << ep);
            sel = r->r24;
            d = (u32 *)*(s32 *)((char *)r + 16 + sel * 4);
            *d |= 0xC0000000u;
            r->flags &= ~0x400;
            if (ep == 0) {
                r->flags &= ~0x40;
                rr = USB_EP0RING;
            } else {
                rr = r;
            }
            c = rr->ctx;
            if (c->state == 255)
                HW(USB_HW_EP_A(ep)) |= 0x2;
            rr->flags &= ~0x40;
            xfer = (char *)c->head;
            if (xfer != NULL) {
                if (*(s32 *)(xfer + 24) == 2)
                    sub_4328(ep);
                else
                    sub_40b8(ep);
            }
        }
    }
}

/*
 * Service a DMA transfer completion on one ring (the double-buffered TX/RX
 * engine). If the live descriptor is not yet owned by software, try to re-arm
 * from the partner buffer. Otherwise mark the descriptor consumed, harvest the
 * transferred byte count, and advance the request: re-arm the next chunk, emit a
 * terminating short/zero packet, or report the whole request complete (handing
 * EP0 back to the control-setup path). Halt, cancel and error states unwind the
 * endpoint via the matching helper. Returns 0 when handled, -1 when not ready.
 */
// Subroutine sub_6900 - Address 0x00006900
static s32 sub_6900(UsbEpRing *ring)
{
    UsbEpQueue *ctx = ring->ctx;
    s32 flags = ring->flags;
    s32 sel = ring->r24;
    char *req = (char *)ctx->q0;
    volatile u32 *desc = (volatile u32 *)*(s32 *)((char *)ring + 16 + sel * 4);
    s32 ep = *(s32 *)(req + 4);
    char *xfer = (char *)ctx->head;
    u32 word, status;
    s32 v1len;

    ring->flags = flags & ~0x400;
    word = *desc;
    status = word >> 30;

    if (status != 2) {
        /* live descriptor not complete: re-arm from the partner slot */
        volatile u32 *other =
            (volatile u32 *)*(s32 *)((char *)ring + (sel ? 16 : 20));
        if ((*other >> 30) != 2)
            return -1;
        if (status != 0)
            return 0;
        *desc &= ~0xF0000000u;
        *(volatile u16 *)desc = 0;
        *desc |= 0x08000000u;
        (void)*desc;
        HW(USB_HW_EP_A(ep) + 0x14) = (u32)desc & 0x1FFFFFFF;
        ring->flags |= 0x400;
        return 0;
    }

    /* live descriptor complete (status == 2). */
    if (((word >> 28) & 3) != 0) {
        /* error / stall status in the descriptor */
        s32 b2829 = (word >> 28) & 3;
        if (b2829 == 1 && (word & 0xc0) != 0) {
            *desc = word | 0xC8000000u;
            return 0;
        }
        if (b2829 == 1 && xfer == NULL) {
            /* no request: quiesce the endpoint and let sub_4a88 reclaim it */
            ring->flags = flags & ~0x408;
            HW(USB_HW_EP_B(ep)) |= 0x80;
            if ((u32)ctx->active == 0xC0000000u) {
                sub_4a88(ring, 1);
            } else {
                ring->flags |= 0x10;
                sub_4a88(ring, 0);
            }
            return 0;
        }
        *desc = word | 0xC0000000u;
        v1len = ctx->q12;
        goto complete;
    }

    *desc = word | 0xC0000000u;         /* mark consumed */

    if ((((USB_CLEARFIFO_MASK | USB_DMA_BUSY) & 0xffff) >> ep) & 1) {
        sub_4a88(ring, 1);              /* this endpoint is busy: defer */
        return 0;
    }

    flags = ring->flags;
    if (flags & 0xc0) {
        if ((flags >> 9) & 1)
            sub_26d4(ep);
        if ((ring->flags >> 6) & 1)
            sub_3c10(ep);
        else
            sub_3e34(ep);
        return 0;
    }

    if ((flags >> 4) & 1) {
        /* harvest the completed byte count into the endpoint's DMA ring */
        UsbEpDma *dma = &USB_DMACUR(ep);
        s32 produced = dma->produced;
        UsbDmaCompDesc *cd = &dma->descBase[produced];
        cd->len = (u16)*desc;
        dma->produced = produced + 1;
        if (produced + 1 < 16)
            cd[1].buf = (void *)((char *)cd->buf + ((cd->len - 1) | 3) + 1);

        if (xfer == NULL)
            return 0;
        flags = ring->flags;
        if ((flags >> 9) & 1) {
            sub_26d4(ep);
            return 0;
        }
        if ((flags >> 8) & 1) {
            sceUsbbdReqCancel((struct UsbdDeviceReq *)xfer);
            return 0;
        }
        if (sub_4480(ep) == 0)
            return 0;
        sub_4328(ep);
        return 0;
    }

    /* flags bit4 clear */
    if (ep == 0 && ((flags >> 2) & 1)) {
        sub_27f4(ctx, 0);
        ring->flags &= ~0x4;
        return 0;
    }
    v1len = (u16)*desc;
    if ((flags & 0x300) == 0) {
        if (xfer == NULL)
            return -1;
        *(s32 *)(xfer + 20) += v1len;
    }

complete:
    flags = ring->flags;
    if ((flags >> 9) & 1) {
        sub_26d4(ep);
        return 0;
    }
    if ((flags >> 8) & 1) {
        sceUsbbdReqCancel((struct UsbdDeviceReq *)xfer);
        return 0;
    }
    if ((u32)v1len < (u32)ctx->q12) {
        sub_27f4(ctx, 0);              /* short packet: request complete */
    } else {
        s32 total = *(s32 *)(xfer + 8);
        s32 off   = *(s32 *)(xfer + 20);
        if ((u32)total < (u32)off) {
            sub_27f4(ctx, 0);
        } else if (total != off) {
            sub_4930(ring);           /* more data to transfer */
            return 0;
        } else if (*(s32 *)(xfer + 12) != 0) {
            sub_4930(ring);           /* terminating zero-length packet */
            return 0;
        } else {
            sub_27f4(ctx, 0);
        }
    }

    if (ep != 0)
        return 0;
    /* EP0: hand control back to the setup-receive path */
    ring->flags |= 0x8;
    HW(USB_HW_GLOBAL) |= 0x100;
    if ((HW(USB_HW_GLOBAL) & 0x40) == 0)
        return 0;
    sub_405c();
    USB_EP0_PKT = 2;
    return 0;
}

/*
 * SET_INTERFACE handler for one interface group. Tears the group's current
 * alternate setting down (unless altSetting is negative) and brings altSetting
 * up, walking the interface-descriptor groups of confDesc to find the one whose
 * bInterfaceNumber matches interfaceNum. The current alternate setting is stored
 * in the group's infp[1] slot, repurposed at runtime as an integer.
 */
static s32 sub_1e5c(s32 interfaceNum, s32 altSetting,
                    struct ConfigDescriptor *confDesc)
{
    s32 numGroups = confDesc->bNumInterfaces;
    struct UsbInterfaces *grp;
    s32 g;

    if (numGroups == 0)
        return -1;

    grp = confDesc->interfaces;
    g = 0;
    for (;;) {
        struct UsbIfDesc *base = (struct UsbIfDesc *)grp->infp[0];
        if (base->bInterfaceNumber == interfaceNum) {
            s32 numSettings = grp->num;
            s32 alt = altSetting;
            struct UsbIfDesc *id;
            s32 i;

            if (alt >= 0) {
                /* tear the current alternate setting down */
                id = base;
                for (i = 0; i < numSettings;
                     i++, id = (struct UsbIfDesc *)((char *)id + 24)) {
                    if (id->bAlternateSetting == *(s32 *)&grp->infp[1]) {
                        struct EndpointDescriptor *ep = id->endpoints;
                        s32 e;
                        for (e = 0; e < id->bNumEndpoints;
                             e++, ep = (struct EndpointDescriptor *)((char *)ep + 16)) {
                            s32 epnum = ep->bEndpointAddress & 0xf;
                            sub_5dd4(epnum);
                            sub_26d4(epnum);
                            sub_3c10(epnum);
                        }
                        break;
                    }
                }
                base = (struct UsbIfDesc *)grp->infp[0];
                numSettings = grp->num;
            } else {
                alt = 0;
            }

            /* bring the requested alternate setting up */
            id = base;
            for (i = 0; i < numSettings;
                 i++, id = (struct UsbIfDesc *)((char *)id + 24)) {
                if (id->bAlternateSetting == alt) {
                    struct EndpointDescriptor *ep = id->endpoints;
                    s32 e;
                    *(s32 *)&grp->infp[1] = alt;
                    for (e = 0; e < id->bNumEndpoints;
                         e++, ep = (struct EndpointDescriptor *)((char *)ep + 16)) {
                        if (sub_39c4(ep) < 0)
                            return -1;
                    }
                    return 0;
                }
            }
            /* no matching alternate setting in this group; keep scanning */
        }
        g++;
        if (g >= (numGroups & 0xff))
            return -1;
        grp++;
    }
}

/* Reset every interface of confDesc to alternate setting 0 (altSetting < 0). */
static s32 sub_302c(struct ConfigDescriptor *confDesc)
{
    s32 count = confDesc->bNumInterfaces;
    s32 i;

    for (i = 0; i < count; i++) {
        if (sub_1e5c(i, -1, confDesc) < 0)
            return -1;
    }
    return 0;
}

/*
 * TX-bank (EP_A) descriptor-completion worker. Services the status bits of the
 * endpoint's EP_A control word: NAK (0x200), stall (0x80), forced disconnect
 * (0x400) or ordinary completion (0x40), then cancels any pending watchdog
 * alarm. ep 0 uses the dedicated EP0 harvest ring.
 */
static s32 sub_5394(s32 ep)
{
    volatile u32 *regA4 = (volatile u32 *)(USB_HW_EP_A(ep) + 4);
    u32 st = *regA4;
    u32 base = st & ~0x6c0u;
    UsbEpRing *ring = (ep == 0) ? USB_EP0RING : &USB_EPRING(ep);

    if (st & 0x6c0) {
        if (st & 0x200)
            *regA4 = base | 0x200;
        if (st & 0x80)
            *regA4 = base | 0x80;
        if (st & 0x400) {
            *regA4 = base | 0x400;
            sub_671c(ring);
            *regA4 = base | 0x40;
        } else if (st & 0x40) {
            if (ring->ctx->active != 1)
                sub_65f8(ring);
            *regA4 = base | 0x40;
        }
    }
    if (ring->r32 > 0) {
        sceKernelCancelAlarm(ring->r32);
        ring->r32 = 0;
    }
    return 0;
}

/*
 * RX-bank (EP_B) descriptor-completion worker. Handles the SETUP token (0x10)
 * and the data/OUT completion (0x20) for the endpoint; for EP0 it also advances
 * the control-transfer state machine (fetch the next setup packet, kick a status
 * stage, or queue a data stage). Cancels the endpoint's watchdog alarm on exit.
 */
static s32 sub_54dc(s32 ep)
{
    volatile u32 *regB4 = (volatile u32 *)(USB_HW_EP_B(ep) + 4);
    u32 st = *regB4;
    u32 base = st & ~0x2b0u;
    UsbEpRing *r0  = &USB_EPRING(0);
    UsbEpRing *re0 = USB_EP0RING;
    UsbEpRing *rep = &USB_EPRING(ep);

    if ((st & 0x2b0) == 0)
        goto cleanup;
    if (st & 0x200)
        *regB4 = base | 0x200;
    if (st & 0x80)
        *regB4 = base | 0x80;
    if (st & 0x10) {
        *regB4 = base | 0x10;
    rearm:
        sub_6900(rep);
        if (((USB_CLEARFIFO_MASK | USB_DMA_BUSY | USB_EP0_PKT) & 0xffff) != 0)
            sub_61e8();
    }
    if ((st & 0x20) == 0)
        goto cleanup;
    if ((*USB_DMA_DESC0 >> 30) != 2) {
        s32 sel = rep->r24;
        volatile u32 *adesc = (volatile u32 *)((u32 **)&rep->r16)[sel];
        if ((*adesc >> 30) == 2)
            goto rearm;
        st &= ~0x20u;
    }
    /* EP0 data/OUT completion */
    *regB4 = base | 0x20;
    sub_26d4(ep);
    USB_EP0_PKT = 0;
    HW(USB_HW_EP_A(ep)) |= 2;
    USB_DMACUR(ep).produced = 0;
    USB_DMACUR(ep).consumed = 0;
    r0->flags &= ~0x5;
    re0->flags &= ~0x1;
    {
        u32 f0 = (u32)r0->flags;
        if ((f0 & 0xc0) == 0x80) {
            USB_DMA_BUSY &= ~(1 << ep);
            r0->flags = (s32)(f0 & ~0x80u);
            re0->flags &= ~0x80;
        }
        if (sub_6148() < 0)
            goto drain;
        if (sub_1b0c() < 0) {
            sub_3e34(ep);
            goto drain;
        }
        if (g_ctrl.setup.wLength != 0) {
            if ((s8)g_ctrl.setup.bmRequestType < 0) {
                r0->flags |= 0x4;
                sub_4930(r0);
            }
            goto drain;
        }
        re0->flags |= 0x8;
        HW(USB_HW_EP_A(ep)) |= 0x100;
        if (HW(USB_HW_EP_A(ep)) & 0x40) {
            sub_405c();
            USB_EP0_PKT = 2;
        }
    drain:
        if (((USB_CLEARFIFO_MASK | USB_DMA_BUSY | USB_EP0_PKT) & 0xffff) != 0)
            sub_61e8();
        r0->flags |= 0x8;
    }
cleanup:
    if (rep->r32 > 0) {
        sceKernelCancelAlarm(rep->r32);
        rep->r32 = 0;
    }
    return 0;
}

/*
 * Watchdog alarm for a TX-bank (EP_A) transfer that the controller never
 * finished. Re-checks the endpoint's completion bits and descriptor ownership:
 * reschedules (500us) while the transfer is still in flight, or forces the
 * descriptor to be harvested once it has drained.
 */
static SceUInt sub_4fec(void *arg)
{
    UsbEpRing *ring = (UsbEpRing *)arg;
    UsbEpQueue *ctx = ring->ctx;
    s32 ep = *(s32 *)((char *)ctx->q0 + 4);

    if ((HW(USB_HW_EP_A(ep) + 4) & 0x680) == 0) {
        ring->r32 = 0;
        return 0;
    }
    if ((*(volatile u32 *)ring->r16 >> 30) != 2)
        return 500;
    if (HW(USB_HW_EP_A(ep)) & 8)
        return 500;
    if ((HW(USB_HW_REQ_START) >> ep) & 1)
        return 0;
    sub_5394(ep);
    ring->r32 = 0;
    return 0;
}

/*
 * Watchdog alarm for an RX-bank (EP_B) transfer. Mirrors sub_4fec but works on
 * the double-buffered descriptor pair (selected by ring->r24) and on the EP_B
 * status bits, and completes the transfer through sub_54dc when it has drained.
 */
static SceUInt sub_5094(void *arg)
{
    UsbEpRing *ring = (UsbEpRing *)arg;
    UsbEpQueue *ctx = ring->ctx;
    s32 ep = *(s32 *)((char *)ctx->q0 + 4);
    u32 x404;
    s32 sel;

    if ((HW(USB_HW_EP_B(ep) + 4) & 0x2b0) == 0) {
        ring->r32 = 0;
        return 0;
    }
    x404 = HW(USB_HW_x404);
    sel = ring->r24;
    if ((*(volatile u32 *)((u32 **)&ring->r16)[sel] >> 30) != 2) {
        if (!(ep == 0 && (*USB_DMA_DESC0 >> 30) == 2)) {
            if ((*(volatile u32 *)((u32 **)&ring->r16)[sel ? 0 : 1] >> 30) != 2)
                return 500;
        }
    }
    if (x404 & 4)
        return 500;
    if ((HW(USB_HW_REQ_START) >> (ep + 16)) & 1)
        return 0;
    ring->r32 = 0;
    sub_54dc(ep);
    HW(USB_HW_x404) |= 4;
    pspSync();
    sub_6530();
    return 0;
}

/*
 * DMA descriptor watchdog, run from the main ISR whenever the controller's
 * interrupt-status register reads back zero (a completion the hardware did not
 * raise an interrupt for). Walks the active endpoints in three passes keyed off
 * the pending request mask (REQ_START, 0x414) and the DMA-enable mask
 * (DMA_ENABLE, 0x418), harvesting finished descriptors through sub_5394 /
 * sub_54dc and arming a per-endpoint retry alarm for the rest.
 */
static void sub_4b60(void)
{
    u32 reqStart = HW(USB_HW_REQ_START);
    u32 dmaEnable = HW(USB_HW_DMA_ENABLE);
    u32 reqStartHigh;
    s32 intr;
    s32 ep;

    if (reqStart == 0)
        return;
    intr = sceKernelCpuSuspendIntr();
    HW(USB_HW_REQ_START) = reqStart;

    /* pass 1: endpoints flagged in the low REQ_START bits (TX bank) */
    for (ep = 0; ep < g_ctrl.totalEndpoints; ep++) {
        u32 regA4 = HW(USB_HW_EP_A(ep) + 4);
        UsbEpRing *ring = (ep != 0) ? &USB_EPRING(ep) : USB_EP0RING;
        if (reqStart & (1u << ep)) {
            s32 owner;
            if (regA4 & 0x40) {
                sub_5394(ep);
                continue;
            }
            if ((regA4 & 0x680) == 0)
                continue;
            owner = (s32)(*(volatile u32 *)ring->r16 >> 30);
            if (owner == 2) {
                sub_5394(ep);
                continue;
            }
            if (HW(USB_HW_EP_A(ep)) & 8)
                continue;
            if (owner == 1) {
                sceDdrFlush(1);
                if ((*(volatile u32 *)ring->r16 >> 30) == 2)
                    sub_5394(ep);
            }
        } else {
            u32 regA;
            if (dmaEnable & (1u << ep))
                continue;
            regA = HW(USB_HW_EP_A(ep));
            if ((regA4 & 0x680) == 0)
                continue;
            if ((*(volatile u32 *)ring->r16 >> 30) != 2 || (regA & 8)) {
                ring->r32 = sceKernelSetAlarm(500, sub_4fec, ring);
                continue;
            }
            if ((HW(USB_HW_REQ_START) >> ep) & 1)
                continue;
            sub_5394(ep);
        }
    }

    reqStartHigh = reqStart & 0xffff0000u;
    if (reqStartHigh) {
        /* pass 2: endpoints flagged in the high REQ_START bits */
        for (ep = 0; ep < g_ctrl.totalEndpoints; ep++) {
            UsbEpRing *ring = &USB_EPRING(ep);
            s32 sel;
            if ((reqStart & (1u << (ep + 16))) == 0)
                continue;
            sel = ring->r24;
            if ((*(volatile u32 *)((u32 **)&ring->r16)[sel] >> 30) == 2) {
                sub_54dc(ep);
                continue;
            }
            if (ep == 0 && (*USB_DMA_DESC0 >> 30) == 2) {
                sub_54dc(ep);
                continue;
            }
            if ((*(volatile u32 *)((u32 **)&ring->r16)[sel ? 0 : 1] >> 30) == 2) {
                sub_54dc(ep);
                continue;
            }
            if (HW(USB_HW_x404) & 4)
                continue;
            sceDdrFlush(1);
            if ((*(volatile u32 *)ring->r16 >> 30) == 2) {
                sub_54dc(ep);
                continue;
            }
            if (ep == 0 && (*USB_DMA_DESC0 >> 30) == 2) {
                sub_54dc(ep);
                continue;
            }
            if ((*(volatile u32 *)ring->r20 >> 30) == 2)
                sub_54dc(ep);
        }
    } else {
        /* pass 3: endpoints not yet enabled in DMA_ENABLE (RX bank) */
        for (ep = 0; ep < g_ctrl.totalEndpoints; ep++) {
            u32 regB4, x404;
            UsbEpRing *ring;
            s32 sel;
            if (dmaEnable & (1u << (ep + 16)))
                continue;
            regB4 = HW(USB_HW_EP_B(ep) + 4);
            x404 = HW(USB_HW_x404);
            if ((regB4 & 0x2b0) == 0)
                continue;
            ring = &USB_EPRING(ep);
            sel = ring->r24;
            if ((*(volatile u32 *)((u32 **)&ring->r16)[sel] >> 30) != 2) {
                if (!(ep == 0 && (*USB_DMA_DESC0 >> 30) == 2)) {
                    if ((*(volatile u32 *)((u32 **)&ring->r16)[sel ? 0 : 1] >> 30) != 2) {
                        ring->r32 = sceKernelSetAlarm(500, sub_5094, ring);
                        continue;
                    }
                }
            }
            if (x404 & 4) {
                ring->r32 = sceKernelSetAlarm(500, sub_5094, ring);
                continue;
            }
            if ((HW(USB_HW_REQ_START) >> ep) & 1)
                continue;
            sub_54dc(ep);
            reqStart |= (1u << ep);
        }
    }

    sceKernelCpuResumeIntr(intr);
    if (reqStartHigh) {
        HW(USB_HW_x404) |= 4;
        pspSync();
        sub_6530();
    }
}

/*
 * Bring the USB interrupt engine up: register the five controller interrupt
 * handlers, enable the hardware, and latch the current connection state. Called
 * from the resume path when the module is leaving its suspended state.
 */
static s32 sub_5a98(void)
{
    UsbEpRing *common = &USB_EPRING(0);
    s32 err;
    s32 q;

    if (g_ctrl.unk190 == 0)
        return 0;
    sub_89cc();

    err = sceKernelRegisterIntrHandler(26, 2, (void *)sub_6cf0, common, NULL);
    if (err < 0)
        goto reg26_fail;
    err = sceKernelRegisterIntrHandler(58, 2, (void *)sub_71b4, common, NULL);
    if (err < 0)
        goto reg58_fail;
    err = sceKernelRegisterIntrHandler(59, 2, (void *)sub_7254, common, NULL);
    if (err < 0)
        goto reg59_fail;
    err = sceKernelRegisterIntrHandler(57, 2, (void *)sub_736c, common, NULL);
    if (err < 0)
        goto reg57_fail;
    err = sceKernelRegisterIntrHandler(56, 2, (void *)sub_73f4, common, NULL);
    if (err < 0)
        goto reg56_fail;

    q = sceSysregUsbQueryIntr();
    if (q & 1)
        sceSysregUsbAcquireIntr(1);
    if (q & 2)
        sceSysregUsbAcquireIntr(2);

    pspSync();
    sceKernelPowerLock(0);
    err = sub_7564();
    if (err < 0)
        goto start_fail;

    {
        s32 i = sceKernelCpuSuspendIntr();
        HW(0xBC000050) |= 0x20000;
        sceKernelCpuResumeIntr(i);
    }
    sub_57fc(1);
    sceSysregUsbAcquireIntr(sceSysregUsbQueryIntr());
    pspSync();
    g_ctrl.unkE4 = 16;
    if (sceSysregUsbGetConnectStatus() != 0)
        g_ctrl.unkEC = 32;
    sub_79c();
    sceKernelEnableIntr(58);
    sceKernelEnableIntr(59);
    sceKernelPowerUnlock(0);
    return 0;

start_fail:
    sceKernelPowerUnlock(0);
    sceKernelReleaseIntrHandler(56);
reg56_fail:
    sceKernelReleaseIntrHandler(57);
reg57_fail:
    sceKernelReleaseIntrHandler(59);
reg59_fail:
    sceKernelReleaseIntrHandler(58);
reg58_fail:
    sceKernelReleaseIntrHandler(26);
reg26_fail:
    return err;
}

/*
 * Build the controller's DMA descriptor ring. Each of the ten endpoint rings
 * gets two ping-pong 16-byte hardware descriptors carved from the control
 * block's descriptor region (g_ctrl+0x4C0); the first 16 bytes of that region
 * are the header descriptor reached through USB_DMA_DESC0. Every descriptor is
 * tagged owned-by-software (bits 31:30 = 3, plus bit 27) and given its own
 * physical self-pointer, then the first nine rings are linked to their request
 * queues and ep0's ring (ring 9) to queue 0. Finishes by registering the
 * interrupt handlers (sub_5a98) and returns its result clamped to <= 0.
 */
// Subroutine sub_598C - Address 0x0000598C
static s32 sub_598c(void)
{
    char *block   = USB_DESC_BLOCK;             /* g_ctrl+0x4C0 */
    char *descMem = block + 16;                 /* first endpoint descriptor */
    s32 ep;
    s32 ret;

    /* Uncached alias of the descriptor block handed to the controller. */
    USB_DMA_DESC0 = (u32 *)(0xA0000000u | ((u32)block & 0x1FFFFFFF));

    for (ep = 0; ep < 10; ep++) {
        UsbEpRing *ring = &USB_EPRING(ep);
        char *desc = descMem + ep * 32;
        s32 i;

        for (i = 0; i <= 1; i++) {
            u32 *d = (u32 *)(0xA0000000u | ((u32)desc & 0x1FFFFFFF));

            ((u32 **)&ring->r16)[i] = d;         /* ring->r16, then ring->r20 */
            d[0] |= 0xC0000000u;                 /* owned by software */
            d[0] |= 0x08000000u;
            d[3] = (u32)d & 0x1FFFFFFF;          /* descriptor's own physical address */
            desc += 16;
        }
        ring->r24 = 0;
    }

    for (ep = 0; ep < 9; ep++) {
        USB_EPRING(ep).ctx = &USB_REQQ(ep);
        USB_EPRING(ep).r32 = 0;
    }

    USB_HW_TAG       = 0x0003D090;
    USB_EP0RING->ctx = &USB_REQQ(0);
    USB_ALARM_ID     = -1;

    ret = sub_5a98();
    return (ret < 0) ? ret : 0;
}

/*
 * "USBBusDriver" start: the bus controller's own driver-start routine,
 * dispatched by sceUsbStart through g_ctrl.busStartFunc. Runs the one-time cold
 * bring-up — resets the control/request state, creates the USB state event
 * flag, builds the descriptor ring (sub_598c) and registers the interrupt
 * handlers. Its size/args are ignored. Returns 0, or an error (deleting the
 * event flag again if the ring build failed).
 */
// Subroutine sub_2C08 - Address 0x00002C08
static int sub_2c08(int size __attribute__((unused)),
                    void *args __attribute__((unused)))
{
    SceUID ev;
    s32 ret;

    g_ctrl.sysDriverList   = NULL;
    g_ctrl.unkE0           = -1;
    g_ctrl.unkE8           = 256;
    g_ctrl.unkEC           = 16;
    g_ctrl.unkF0           = 1;
    USB_REQQ(0).q0         = &g_ctrl.poolQueue;
    USB_REQQ(0).state      = 255;
    g_ctrl.totalInterfaces = 0;
    g_ctrl.totalEndpoints  = 1;
    g_ctrl.unk120          = NULL;
    g_ctrl.unk130          = 0;
    g_ctrl.poolQueue.h4    = 0;
    g_ctrl.poolQueue.h0    = NULL;
    g_ctrl.poolQueue.h8    = 0;
    USB_REQQ(0).active     = 0;
    USB_REQQ(0).tail       = NULL;

    ev = sceKernelCreateEventFlag("SceUsb", 0x201, 0, NULL);
    USB_REQQ(0).head = NULL;
    if (ev < 0)
        return ev;
    g_ctrl.evFlag = ev;

    sub_79c();

    ret = sub_598c();
    if (ret < 0) {
        sceKernelDeleteEventFlag(g_ctrl.evFlag);
        return ret;
    }
    return 0;
}

/* Bus-driver teardown helper: stop the interrupt engine (sub_5cb4) and clamp
   the result to <= 0. */
// Subroutine sub_5E8C - Address 0x00005E8C
static s32 sub_5e8c(void)
{
    s32 ret = sub_5cb4();
    return (ret < 0) ? ret : 0;
}

/*
 * "USBBusDriver" stop: the bus controller's own driver-stop routine,
 * dispatched by sceUsbStop through g_ctrl.busStopFunc. Refuses while a system
 * driver is still started; otherwise stops the interrupt engine (sub_5e8c),
 * deletes the state event flag and resets the control state. Its size/args are
 * ignored.
 */
// Subroutine sub_2CDC - Address 0x00002CDC
static int sub_2cdc(int size __attribute__((unused)),
                    void *args __attribute__((unused)))
{
    if (g_ctrl.sysDriverList != NULL)
        return SCE_ERROR_USB_DRIVER_IS_SYSTEM;

    sub_5e8c();
    sceKernelDeleteEventFlag(g_ctrl.evFlag);
    g_ctrl.unkF0 = 1;
    g_ctrl.unkE4 = 32;
    g_ctrl.unkE8 = 256;
    g_ctrl.unkEC = 16;
    return 0;
}

/*
 * USB controller interrupt handler (interrupt 26). Reads the interrupt-status
 * register (0x40C) and dispatches each pending event in hardware priority order:
 * bus reset (0x8), speed/enumeration (0x40), DMA completion (0x20), host resume
 * (0x4), host suspend (0x10), SET_INTERFACE (0x2) and attach/detach (0x1); each
 * is acknowledged back into the same register. Returns -1 (not handled) so the
 * kernel runs the lower-priority sub-handlers too.
 */
static s32 sub_6cf0(void)
{
    u32 st = HW(USB_HW_DMA_ARM);
    s32 intr;
    s32 i;

    if (st == 0) {
        sub_4b60();
        return -1;
    }
    intr = sceKernelCpuSuspendIntr();

    if (st & 0x8) {                 /* bus reset */
        if (g_ctrl.unkF0 == 2) {
            sub_22b0();
            for (i = 0; i < g_ctrl.totalEndpoints; i++)
                sub_30d8(i);
            g_ctrl.unkF0 = 1;
            sub_79c();
        } else {
            sub_30d8(0);
        }
        for (i = 0; i < 10; i++) {
            USB_EPRING(i).flags = 0;
            USB_EPRING(i).ctx->state = 255;
            USB_EPRING(i).r12 = 0;
        }
        USB_EP0_PKT = 0;
        USB_PKT_READY = 0;
        USB_CLEARFIFO_MASK = 0;
        USB_DMA_BUSY = 0;
        for (i = 0; i < g_ctrl.totalEndpoints; i++)
            sub_3c10(i);
        if (g_ctrl.hsDevDescBuf != NULL)
            HW(USB_HW_DMA_FLAG) = (u32)-73;
        else
            sub_5ec0(1);
        HW(USB_HW_DMA_ARM) = 0x8;
    }

    if (st & 0x40) {                /* speed / enumeration */
        s32 speed;
        HW(USB_HW_DMA_ARM) = 0x40;
        speed = (HW(USB_HW_STATUS) & 0x6000) ? 1 : 2;
        if (g_ctrl.unkE0 == speed)
            HW(USB_HW_DMA_FLAG) = (u32)-92;
        else
            sub_5ec0(speed);
    }

    if (st & 0x20) {                /* DMA completion */
        u32 ready = USB_PKT_READY;
        if (ready != 0) {
            for (i = 1; i < g_ctrl.totalEndpoints; i++) {
                if ((ready >> i) & 1) {
                    UsbEpRing *r = &USB_EPRING(i);
                    if (((r->flags >> 10) & 1) == 0) {
                        sub_65f8(r);
                        HW(USB_HW_DMA_FLAG) |= 0x20;
                    }
                }
            }
        }
        HW(USB_HW_DMA_ARM) = 0x20;
    }

    if (st & 0x4) {                 /* host resume */
        (void)HW(USB_HW_STATUS);
        sub_741c();
        HW(USB_HW_DMA_ARM) = 0x4;
    }

    if (st & 0x10) {                /* host suspend */
        sub_741c();
        HW(USB_HW_DMA_ARM) = 0x10;
    }

    if (st & 0x2) {                 /* SET_INTERFACE */
        s32 iface = (HW(USB_HW_STATUS) >> 4) & 0xf;
        s32 alt   = (HW(USB_HW_STATUS) >> 8) & 0xf;
        struct ConfigDescriptor *cd;
        struct UsbDriver *drv;
        if (g_ctrl.unkE0 == 2)
            cd = ((struct UsbConfiguration *)g_ctrl.unk100)->confDesc;
        else
            cd = ((struct UsbConfiguration *)g_ctrl.fsConfigBuf)->confDesc;
        sub_1e5c(iface, alt, cd);
        for (drv = g_ctrl.sysDriverList; drv != NULL; drv = drv->link) {
            struct UsbInterface *ip = drv->intp;
            if (iface < ip->alternateSetting + ip->numInterfaces) {
                if (drv->func28 != NULL)
                    drv->func28(iface - ip->alternateSetting, alt, (s32)cd);
                break;
            }
        }
        sub_1dd0();
        HW(USB_HW_DMA_ARM) = 0x2;
    }

    if (st & 0x1) {                 /* attach / detach */
        if ((HW(USB_HW_STATUS) & 0xf) != 0) {
            /* attach */
            void *cfg;
            if (sceUsbbdAccessoryGetAuthStat() == 0)
                sub_8afc();
            cfg = (g_ctrl.unkE0 == 2) ? g_ctrl.unk100 : g_ctrl.fsConfigBuf;
            sub_302c(((struct UsbConfiguration *)cfg)->confDesc);
            g_ctrl.unkF0 = 2;
            sub_79c();
            sub_2234();
        } else if (g_ctrl.unkF0 == 2) {
            /* detach */
            sub_22b0();
            g_ctrl.unkF0 = 1;
            sub_79c();
            for (i = 0; i < 10; i++) {
                USB_EPRING(i).flags = 0;
                USB_EPRING(i).ctx->state = 255;
                USB_EPRING(i).r12 = 0;
            }
            USB_EP0_PKT = 0;
            USB_PKT_READY = 0;
            USB_CLEARFIFO_MASK = 0;
            USB_DMA_BUSY = 0;
            for (i = 0; i < g_ctrl.totalEndpoints; i++) {
                sub_26d4(i);
                sub_3c10(i);
            }
        }
        HW(USB_HW_DMA_ARM) = 0x1;
    }

    sceKernelCpuResumeIntr(intr);
    sub_4b60();
    return -1;
}

/*
 * sceUsbResume: bring the USB bus back from its suspended state. Restarts the
 * interrupt engine (sub_5a98) and re-latches the connection state, taking
 * unk190 from 0 (suspended) back to 1 (running). Fails in interrupt context or
 * if the bus is not currently suspended.
 */
s32 sceUsb_driver_46EA407B(void)
{
    s32 ret = 0;
    s32 oldState;

    if (sceKernelIsIntrContext())
        return 0x80020064;
    ret = sceKernelWaitSema(g_ctrl.sema, 1, 0);
    if (ret < 0)
        return ret;
    if (g_ctrl.unk190 == 1) {
        sceKernelSignalSema(g_ctrl.sema, 1);
        return (s32)0x80243001;
    }
    g_ctrl.unk190 = 1;
    if (g_ctrl.started == 1) {
        oldState = g_ctrl.unkE8;
        if (oldState == 512)
            g_ctrl.unkE8 = 256;
        ret = sub_5a98();
        if (ret < 0) {
            sub_79c();
            g_ctrl.unkE8 = oldState;
            g_ctrl.unk190 = 0;
            sceKernelSignalSema(g_ctrl.sema, 1);
            return ret;
        }
        if (oldState == 512) {
            s32 intr = sceKernelCpuSuspendIntr();
            sub_353c();
            sub_79c();
            g_ctrl.unkE8 = oldState;
            if (g_ctrl.unkEC == 32 && g_ctrl.unkE4 == 16)
                sub_5d88();
            sceKernelCpuResumeIntr(intr);
        }
    }
    sceKernelSignalSema(g_ctrl.sema, 1);
    return ret;
}

/*
 * sceUsbSuspend: put the USB bus into its low-power suspended state. Tears the
 * interrupt engine down (sub_5cb4) and records the pre-suspend bus state so
 * sceUsbResume can restore it, taking unk190 from 1 (running) to 0 (suspended).
 * Fails in interrupt context or if the bus is already suspended.
 */
s32 sceUsb_driver_1582F0A2(void)
{
    s32 ret = 0;
    s32 savedState;

    if (sceKernelIsIntrContext())
        return 0x80020064;
    ret = sceKernelWaitSema(g_ctrl.sema, 1, 0);
    if (ret < 0)
        return ret;
    if (g_ctrl.unk190 == 0) {
        sceKernelSignalSema(g_ctrl.sema, 1);
        return (s32)0x80243001;
    }
    savedState = g_ctrl.unkE8;
    if (savedState == 512) {
        s32 intr = sceKernelCpuSuspendIntr();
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
        sub_79c();
        /* Sony bug: retail 0x2b84/0x2b8c writes unkE8 = 512 then immediately
         * unkE8 = 256 (the 512 store is dead). Reproduced faithfully, not fixed. */
        g_ctrl.unkE8 = 512;
        g_ctrl.unkE8 = 256;
        sceKernelCpuResumeIntr(intr);
    }
    if (g_ctrl.started == 1)
        sub_5cb4();
    sub_79c();
    g_ctrl.unkE8 = savedState;
    g_ctrl.unk190 = 0;
    sceKernelSignalSema(g_ctrl.sema, 1);
    return ret;
}
