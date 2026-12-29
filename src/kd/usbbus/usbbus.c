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
#include <threadman_kernel.h>
#include <usbbus.h>

SCE_MODULE_INFO("sceUSB_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                                 | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
                                 | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 10);
SCE_SDK_VERSION(SDK_VERSION);

/* uOFW note: exact SCE names unknown, values verified from the usb.prx disassembly. */
#define SCE_ERROR_USB_INVALID_ARGUMENT        0x80243002
#define SCE_ERROR_USB_BUS_DRIVER_NOT_STARTED  0x80243007
#define SCE_ERROR_USB_WAIT_TIMEOUT            0x80243008
#define SCE_ERROR_USB_WAIT_CANCELED           0x80243009

/*
 * The USB bus driver's global control block. A single instance lives in the
 * module's .data/.bss. Fields are named as they are identified; offsets that
 * are not yet understood are kept as reserved padding so that every known
 * field keeps the exact offset it has in the retail module.
 */
typedef struct {
    u8  reserved_0[0xDC];
    /* 0x0DC */ s32 started;                 /* non-zero once the bus driver is started */
    u8  reserved_e0[0xE8 - 0xE0];
    /* 0x0E8 */ s32 unkE8;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0EC */ s32 unkEC;                    /* USB state word, OR'd by sceUsbGetState */
    /* 0x0F0 */ s32 unkF0;                    /* USB state word, OR'd by sceUsbGetState */
    u8  reserved_f4[0x170 - 0xF4];
    /* 0x170 */ SceUID sema;                 /* "SceUsb" semaphore */
    /* 0x174 */ SceUID evFlag;               /* USB state event flag */
    u8  reserved_178[0x190 - 0x178];
    /* 0x190 */ s32 unk190;                  /* set to 1 at module start */
    u8  reserved_194[0x198 - 0x194];
    /* 0x198 */ s32 unk198;                  /* set to -1 at module start */
    u8  reserved_19c[0x640 - 0x19c];
    /* 0x640 */ s32 unk640;                  /* cleared by usbAccReset */
    /* 0x644 */ s32 accUseHostPower;         /* accessory host-power request flag */
    /* 0x648 */ void *acc648;
    /* 0x64c */ s32 accHostPowerStat;
    /* 0x650 */ s32 accAuthStat;             /* accessory authentication status */
    u8  reserved_654[0x6c4 - 0x654];
} UsbBusCtrl;

static UsbBusCtrl g_ctrl;

/* Empty reserved hook invoked at module start (retail: returns 0, no side effects).
   noipa keeps the (otherwise side-effect-free) call from being optimised away so the
   built code keeps the jal that retail emits. */
static s32 sub_5eb0(void) __attribute__((noipa));
/* Clears the accessory control word (retail sub_873c). */
static s32 sub_873c(void) __attribute__((noinline));

// Subroutine module_start - Address 0x00002D48
s32 module_start(SceSize args __attribute__((unused)), void *argp __attribute__((unused)))
{
    SceUID sema = sceKernelCreateSema("SceUsb", 1, 1, 1, NULL);
    if (sema < 0)
        return 1;
    g_ctrl.sema = sema;
    g_ctrl.unk198 = -1;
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
    g_ctrl.unk640 = 0;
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
