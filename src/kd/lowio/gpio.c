/* Copyright (C) 2011, 2012, 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, GPIO (0xBE240000). */

#include <common_imp.h>
#include <interruptman.h>
#include <lowio_gpio.h>
#include <lowio_sysreg.h>
#include <sysmem_kdebug.h>
#include <sysmem_sysevent.h>

#include "lowio_int.h"

#define HW_GPIO_PORT_MODE           HW(0xBE240000) /* bit set: output */
#define HW_GPIO_PORT_READ           HW(0xBE240004)
#define HW_GPIO_PORT_SET            HW(0xBE240008)
#define HW_GPIO_PORT_CLEAR          HW(0xBE24000C)
#define HW_GPIO_INTR_MODE_10        HW(0xBE240010)
#define HW_GPIO_INTR_MODE_14        HW(0xBE240014)
#define HW_GPIO_INTR_MODE_18        HW(0xBE240018)
#define HW_GPIO_INTR_ENABLE         HW(0xBE24001C)
#define HW_GPIO_INTR_STATUS         HW(0xBE240020)
#define HW_GPIO_INTR_ACK            HW(0xBE240024)
#define HW_GPIO_CAPTURE_PORT        HW(0xBE240030) /* 4 timer capture units, a port number per byte */
#define HW_GPIO_TIMER_CAPTURE       HW(0xBE240034)
#define HW_GPIO_INPUT_MODE          HW(0xBE240040) /* bit set: input */
#define HW_GPIO_BUSY                HW(0xBE240048)

typedef struct {
    u32 portMode;       /* 0x00: copy of 0xBE240000 */
    u32 reg10;          /* 0x04 */
    u32 reg14;          /* 0x08 */
    u32 reg18;          /* 0x0C */
    u32 intrEnabled;    /* 0x10: copy of 0xBE24001C */
    u32 capturePort;    /* 0x14: copy of 0xBE240030 */
    u32 timerCapture;   /* 0x18: copy of 0xBE240034 */
    u32 reg40;          /* 0x1C: copy of 0xBE240040 */
    u32 allowedMask;    /* 0x20 */
    u32 nextIntr;       /* 0x24 */
} SceGpio;

static s32 gpioSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static s32 gpioIntrHandler(s32 intrNum, void *arg, s32 arg2);
static s32 gpioSubIntrEnable(s32 intrNum, s32 subIntrNum);
static s32 gpioSubIntrDisable(s32 intrNum, s32 subIntrNum);
static s32 gpioSubIntrSuspend(s32 intrNum, s32 subIntrNum, s32 *state);
static s32 gpioSubIntrResume(s32 intrNum, s32 subIntrNum, s32 state);
static s32 gpioSubIntrIsOccurred(s32 intrNum, s32 subIntrNum);

/* 0xC230 */
static SceIntrCb g_gpioSubIntrCb = {
    sizeof(SceIntrCb), 0, NULL, NULL, NULL, gpioSubIntrDisable, gpioSubIntrEnable, gpioSubIntrDisable,
    gpioSubIntrSuspend, gpioSubIntrResume, gpioSubIntrIsOccurred
};

/* 0xC25C */
static SceIntrHandler g_gpioIntrOpt = { sizeof(SceIntrHandler), 32, &g_gpioSubIntrCb };

/* 0xC644 */
static SceSysEventHandler g_gpioSysEvent = {
    sizeof(SceSysEventHandler), "SceGpio", 0x00FFFF00, gpioSysEventHandler, 0, 0, NULL, { 0 }
};

static SceGpio g_gpio;  /* 0xC820 */

/* Subroutine gpioHwInit - Address 0x00002CFC */
static s32 gpioHwInit(void)
{
    u32 (**ops)(void);
    u32 mask = 0;

    ops = sceKernelSm1ReferOperations();
    if (ops != NULL)
        mask = ops[16]();

    g_gpio.allowedMask = mask;
    sceSysregGpioClkEnable();

    g_gpio.portMode = HW_GPIO_PORT_MODE;
    g_gpio.reg40 = HW_GPIO_INPUT_MODE;
    g_gpio.reg10 = HW_GPIO_INTR_MODE_10 & mask;
    g_gpio.reg14 = HW_GPIO_INTR_MODE_14 & mask;
    g_gpio.reg18 = HW_GPIO_INTR_MODE_18 & mask;
    g_gpio.intrEnabled = HW_GPIO_INTR_ENABLE & mask;
    g_gpio.nextIntr = 0;
    g_gpio.timerCapture = 0;
    g_gpio.capturePort = 0;

    HW_GPIO_INTR_MODE_10 = g_gpio.reg10;
    HW_GPIO_INTR_MODE_14 = g_gpio.reg14;
    HW_GPIO_INTR_MODE_18 = g_gpio.reg18;
    HW_GPIO_INTR_ENABLE = g_gpio.intrEnabled;
    HW_GPIO_CAPTURE_PORT = 0;
    HW_GPIO_TIMER_CAPTURE = 0;

    sceKernelRegisterIntrHandler(SCE_GPIO_INT, 2, gpioIntrHandler, 0, &g_gpioIntrOpt);
    sceKernelEnableIntr(SCE_GPIO_INT);
    sceKernelRegisterSysEventHandler(&g_gpioSysEvent);
    return 0;
}

/* Subroutine sceGpioSetPortMode - Address 0x00002E24 */
s32 sceGpioSetPortMode(s32 port, s32 mode)
{
    s32 oldIntr;
    s32 oldMode;
    u32 outputBit;
    u32 inputBit;

    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    switch (mode) {
    case 0:
        outputBit = 1;
        inputBit = 0;
        break;
    case 1:
        outputBit = 0;
        inputBit = 1;
        break;
    case 2:
        outputBit = 0;
        inputBit = 0;
        break;
    default:
        return SCE_ERROR_INVALID_MODE;
    }

    oldIntr = sceKernelCpuSuspendIntr();

    oldMode = 0;
    if (!(g_gpio.portMode & (1 << port))) {
        oldMode = 1;
        if (!(g_gpio.reg40 & (1 << port)))
            oldMode = 2;
    }

    g_gpio.portMode = (g_gpio.portMode & ~(1 << port)) | (outputBit << port);
    g_gpio.reg40 = (g_gpio.reg40 & ~(1 << port)) | (inputBit << port);
    HW_GPIO_PORT_MODE = g_gpio.portMode;
    HW_GPIO_INPUT_MODE = g_gpio.reg40;

    if (mode == 2)
        sceSysregGpioIoDisable(port);
    else
        sceSysregGpioIoEnable(port);

    sceKernelCpuResumeIntr(oldIntr);
    return oldMode;
}

/* Subroutine sceGpioGetPortMode - Address 0x00002F80 */
s32 sceGpioGetPortMode(s32 port)
{
    s32 mode;

    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    mode = 0;
    if (!(g_gpio.portMode & (1 << port))) {
        mode = 1;
        if (!(g_gpio.reg40 & (1 << port)))
            mode = 2;
    }
    return mode;
}

/* Subroutine sceGpioSetIntrMode - Address 0x00002FD0 */
s32 sceGpioSetIntrMode(s32 port, s32 mode)
{
    s32 oldIntr;
    u32 bit10;
    u32 bit14;
    u32 bit18;

    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    switch (mode) {
    case 0:
        bit10 = 1;
        bit14 = 1;
        bit18 = 0;
        break;
    case 1:
        bit10 = 1;
        bit14 = 0;
        bit18 = 1;
        break;
    case 2:
        bit10 = 0;
        bit14 = 1;
        bit18 = 0;
        break;
    case 3:
        bit10 = 0;
        bit14 = 0;
        bit18 = 1;
        break;
    case 4:
        bit10 = 0;
        bit14 = 1;
        bit18 = 1;
        break;
    default:
        return SCE_ERROR_INVALID_MODE;
    }

    oldIntr = sceKernelCpuSuspendIntr();

    g_gpio.reg10 = (g_gpio.reg10 & ~(1 << port)) | (bit10 << port);
    g_gpio.reg14 = (g_gpio.reg14 & ~(1 << port)) | (bit14 << port);
    g_gpio.reg18 = (g_gpio.reg18 & ~(1 << port)) | (bit18 << port);

    while (HW_GPIO_BUSY & 3)
        ;

    HW_GPIO_INTR_MODE_10 = (HW_GPIO_INTR_MODE_10 & g_gpio.allowedMask) | g_gpio.reg10;
    HW_GPIO_INTR_MODE_14 = (HW_GPIO_INTR_MODE_14 & g_gpio.allowedMask) | g_gpio.reg14;
    HW_GPIO_INTR_MODE_18 = (HW_GPIO_INTR_MODE_18 & g_gpio.allowedMask) | g_gpio.reg18;
    HW_GPIO_INTR_ACK = 1 << port;

    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine sceGpioGetIntrMode - Address 0x00003164 */
s32 sceGpioGetIntrMode(s32 port)
{
    u32 bit10 = (g_gpio.reg10 >> port) & 1;
    u32 bit14 = (g_gpio.reg14 >> port) & 1;
    u32 bit18 = (g_gpio.reg18 >> port) & 1;

    if (bit10)
        return bit14 == 0;
    if (bit14 & bit18)
        return 4;
    return bit14 ? 2 : 3;
}

/* Subroutine gpioInit - Address 0x000031B8 */
s32 gpioInit(void)
{
    gpioHwInit();
    return 0;
}

/* Subroutine gpioEnd - Address 0x000031D8 */
s32 gpioEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_gpioSysEvent);
    sceKernelReleaseIntrHandler(SCE_GPIO_INT);
    return 0;
}

/* Subroutine sceGpioPortRead - Address 0x00003204 */
s32 sceGpioPortRead(void)
{
    return HW_GPIO_PORT_READ;
}

/* Subroutine sceGpioPortSet - Address 0x00003214 */
void sceGpioPortSet(s32 mask)
{
    HW_GPIO_PORT_SET = mask;
    pspSync();
}

/* Subroutine sceGpioPortClear - Address 0x0000322C */
void sceGpioPortClear(s32 mask)
{
    HW_GPIO_PORT_CLEAR = mask;
    pspSync();
}

/* Subroutine sceGpioPortInvert - Address 0x00003244 */
u32 sceGpioPortInvert(u32 mask)
{
    s32 oldIntr;
    u32 data;

    oldIntr = sceKernelCpuSuspendIntr();
    data = HW_GPIO_PORT_READ;
    HW_GPIO_PORT_CLEAR = data & mask;
    HW_GPIO_PORT_SET = ~data & mask;
    sceKernelCpuResumeIntr(oldIntr);
    return data;
}

/* Subroutine sceGpioEnableIntr - Address 0x000032AC */
s32 sceGpioEnableIntr(s32 port)
{
    s32 oldIntr;
    u32 oldEnabled;

    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    oldEnabled = g_gpio.intrEnabled;
    g_gpio.intrEnabled = oldEnabled | (1 << port);
    HW_GPIO_INTR_ENABLE = (HW_GPIO_INTR_ENABLE & g_gpio.allowedMask) | g_gpio.intrEnabled;
    sceKernelCpuResumeIntr(oldIntr);
    return (oldEnabled >> port) & 1;
}

/* Subroutine sceGpioDisableIntr - Address 0x00003338 */
s32 sceGpioDisableIntr(s32 port)
{
    s32 oldIntr;
    u32 oldEnabled;

    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    oldEnabled = g_gpio.intrEnabled;
    g_gpio.intrEnabled = oldEnabled & ~(1 << port);
    HW_GPIO_INTR_ENABLE = (HW_GPIO_INTR_ENABLE & g_gpio.allowedMask) | g_gpio.intrEnabled;
    sceKernelCpuResumeIntr(oldIntr);
    return (oldEnabled >> port) & 1;
}

/* Subroutine sceGpioQueryIntr - Address 0x000033C8 */
s32 sceGpioQueryIntr(s32 port)
{
    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    return ((u32)HW_GPIO_INTR_STATUS >> port) & 1;
}

/* Subroutine sceGpioAcquireIntr - Address 0x000033F4 */
s32 sceGpioAcquireIntr(s32 port)
{
    s32 oldIntr;
    u32 status;

    if ((u32)port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    status = ((u32)HW_GPIO_INTR_STATUS >> port) & 1;
    HW_GPIO_INTR_ACK = status << port;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return status;
}

/* Subroutine sceGpioGetCapturePort - Address 0x0000345C */
s32 sceGpioGetCapturePort(s32 no)
{
    if ((u32)no >= 4)
        return SCE_ERROR_INVALID_INDEX;

    return (g_gpio.capturePort >> (no << 3)) & 0x1F;
}

/* Subroutine sceGpioSetCapturePort - Address 0x00003488 */
s32 sceGpioSetCapturePort(s32 no, s32 port)
{
    s32 oldIntr;
    u32 oldCapture;

    if ((u32)no >= 4 || port < 0 || port >= 32)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    oldCapture = g_gpio.capturePort;
    g_gpio.capturePort = (oldCapture & ~(0x1F << (no << 3))) | (port << (no << 3));
    HW_GPIO_CAPTURE_PORT = g_gpio.capturePort;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return (oldCapture >> (no << 3)) & 0x1F;
}

/* Subroutine sceGpioEnableTimerCapture - Address 0x00003538 */
s32 sceGpioEnableTimerCapture(s32 no)
{
    s32 oldIntr;
    u32 oldCapture;

    if ((u32)no >= 4)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    oldCapture = g_gpio.timerCapture;
    g_gpio.timerCapture = oldCapture | (1 << no);
    HW_GPIO_TIMER_CAPTURE = g_gpio.timerCapture;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return (oldCapture >> no) & 1;
}

/* Subroutine sceGpioDisableTimerCapture - Address 0x000035AC */
s32 sceGpioDisableTimerCapture(s32 no)
{
    s32 oldIntr;
    u32 oldCapture;

    if ((u32)no >= 4)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    oldCapture = g_gpio.timerCapture;
    g_gpio.timerCapture = oldCapture & ~(1 << no);
    HW_GPIO_TIMER_CAPTURE = g_gpio.timerCapture;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return (oldCapture >> no) & 1;
}

/* Subroutine gpioSysEventHandler - Address 0x00003628 */
static s32 gpioSysEventHandler(s32 eventId, char *eventName __attribute__((unused)),
                               void *param __attribute__((unused)), s32 *result __attribute__((unused)))
{
    switch (eventId) {
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_2:
        break;
    case SCE_SYSTEM_RESUME_EVENT_PHASE0_2:
        sceSysregGpioClkEnable();
        g_gpio.portMode = HW_GPIO_PORT_MODE;
        g_gpio.reg40 = HW_GPIO_INPUT_MODE;
        g_gpio.timerCapture = 0;
        g_gpio.intrEnabled = 0;
        g_gpio.reg10 = 0;
        g_gpio.reg14 = 0;
        g_gpio.reg18 = 0;
        g_gpio.capturePort = 0;
        HW_GPIO_INTR_ENABLE = 0;
        break;
    }
    return 0;
}

/* Subroutine gpioIntrHandler - Address 0x000036A8 */
static s32 gpioIntrHandler(s32 intrNum, void *arg __attribute__((unused)), s32 arg2)
{
    u32 pending = HW_GPIO_INTR_ENABLE & HW_GPIO_INTR_STATUS & ~g_gpio.allowedMask;

    if (pending != 0) {
        /* Start the search at the sub interrupt following the last one handled. */
        u32 next = g_gpio.nextIntr;
        u32 rotated = (pending >> next) | (pending << (32 - next));
        s32 subIntrNum = (next - pspClz(rotated) + 31) & 0x1F;

        g_gpio.nextIntr = (next + 1) & 0x1F;
        HW_GPIO_INTR_ACK = 1 << subIntrNum;
        sceKernelCallSubIntrHandler(intrNum, subIntrNum, subIntrNum, arg2);
    }
    return -1;
}

/* Subroutine gpioSubIntrEnable - Address 0x00003738 */
static s32 gpioSubIntrEnable(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    g_gpio.intrEnabled |= 1 << subIntrNum;
    HW_GPIO_INTR_ENABLE = (HW_GPIO_INTR_ENABLE & g_gpio.allowedMask) | g_gpio.intrEnabled;
    return 0;
}

/* Subroutine gpioSubIntrDisable - Address 0x00003778 */
static s32 gpioSubIntrDisable(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    g_gpio.intrEnabled &= ~(1 << subIntrNum);
    HW_GPIO_INTR_ENABLE = (HW_GPIO_INTR_ENABLE & g_gpio.allowedMask) | g_gpio.intrEnabled;
    return 0;
}

/* Subroutine gpioSubIntrSuspend - Address 0x000037BC */
static s32 gpioSubIntrSuspend(s32 intrNum __attribute__((unused)), s32 subIntrNum, s32 *state)
{
    if (state != NULL)
        *state = (g_gpio.intrEnabled >> subIntrNum) & 1;

    g_gpio.intrEnabled &= ~(1 << subIntrNum);
    HW_GPIO_INTR_ENABLE = (HW_GPIO_INTR_ENABLE & g_gpio.allowedMask) | g_gpio.intrEnabled;
    return 0;
}

/* Subroutine gpioSubIntrResume - Address 0x00003818 */
static s32 gpioSubIntrResume(s32 intrNum __attribute__((unused)), s32 subIntrNum, s32 state)
{
    g_gpio.intrEnabled |= state << subIntrNum;
    HW_GPIO_INTR_ENABLE = (HW_GPIO_INTR_ENABLE & g_gpio.allowedMask) | g_gpio.intrEnabled;
    return 0;
}

/* Subroutine gpioSubIntrIsOccurred - Address 0x00003854 */
static s32 gpioSubIntrIsOccurred(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    return ((u32)HW_GPIO_INTR_STATUS >> subIntrNum) & 1;
}
