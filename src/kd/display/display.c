/* Copyright (C) The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * uofw/src/kd/display/display.c
 *
 * Display Service - kernel driver for the PSP LCD.
 *
 * The display driver owns the on-screen framebuffer and the LCD controller. It
 * exposes the APIs an application uses to pick a display mode, hand the hardware
 * the framebuffer to scan out, control the backlight brightness and synchronise
 * with the vertical blanking interval.
 *
 * Reverse engineered from the retail 6.60 module (sceDisplay_Service,
 * display_01g.prx). Addresses in comments are the retail virtual addresses.
 */

#include <common_imp.h>

#include <interruptman.h>
#include <modulemgr_init.h>
#include <sysmem_kdebug.h>
#include <sysmem_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <sysmem_utils_kernel.h>
#include <threadman_kernel.h>

#include <display.h>

#include "display_int.h"

SCE_MODULE_INFO(
    "sceDisplay_Service",
    SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP | SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START,
    1, 13);
SCE_SDK_VERSION(SDK_VERSION);

/** Recognised LCD mode identifiers reported to user-mode callers of sceDisplayGetMode(). */
#define SCE_DISPLAY_MODE_LCD_A      0x6D1
#define SCE_DISPLAY_MODE_LCD_B      0x7D1
#define SCE_DISPLAY_MODE_LCD_C      0x2D2
#define SCE_DISPLAY_MODE_LCD_D      0x3D2
#define SCE_DISPLAY_MODE_LCD_E      0x2E2

/** Highest accepted backlight-brightness level (exclusive upper bound). */
#define SCE_DISPLAY_BRIGHTNESS_LEVELS   101

/* ------------------------------------------------------------------------- */
/* Driver state                                                              */
/* ------------------------------------------------------------------------- */

s32 sceDisplayInit(void);

static s32 displaySysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static void setBrightnessInternal(void);

/* .data - the system-event handler, registered while the driver is resident. */
SceSysEventHandler g_displaySysEvent = {
    .size = sizeof(SceSysEventHandler),
    .name = "SceDisplay",
    .typeMask = 0x00FFFF00, /* TODO: confirm mask (suspend + resume events). */
    .handler = displaySysEventHandler,
    .gp = 0,
    .busy = SCE_FALSE,
    .next = NULL,
    .reserved = { 0 }
};

/* .bss */
static SceDisplay g_display;
static SceDisplayVblank g_vblank;

/* ------------------------------------------------------------------------- */
/* Module entry points                                                       */
/* ------------------------------------------------------------------------- */

/* 0x00001CC8 */
s32 module_start(SceSize args, void *argp)
{
    (void)args;
    (void)argp;

    return sceDisplayInit() < 0;
}

/* 0x00000000 - TODO: reverse (suspend/teardown path). */
s32 module_reboot_before(SceSize args, void *argp)
{
    (void)args;
    (void)argp;

    sceKernelUnregisterSysEventHandler(&g_displaySysEvent);
    return SCE_ERROR_OK;
}

/* System-event handler - TODO: reverse (DMACPLUS/EDRAM save & restore). */
static s32 displaySysEventHandler(s32 eventId, char *eventName, void *param, s32 *result)
{
    (void)eventId;
    (void)eventName;
    (void)param;
    (void)result;

    return SCE_ERROR_OK;
}

/* ------------------------------------------------------------------------- */
/* Initialisation / teardown                                                 */
/* ------------------------------------------------------------------------- */

/* 0x000004EC - TODO: reverse (full LCD/PWM/GPIO/DMACPLUS/LCDC bring-up). */
s32 sceDisplayInit(void)
{
    memset(&g_display, 0, sizeof(g_display));
    sceKernelRegisterSysEventHandler(&g_displaySysEvent);
    return SCE_ERROR_OK;
}

/* 0x00000AD0 - TODO: reverse (teardown). */
s32 sceDisplayEnd(void)
{
    return SCE_ERROR_OK;
}

/* ------------------------------------------------------------------------- */
/* Enable / foreground state                                                 */
/* ------------------------------------------------------------------------- */

/* 0x00001CE8 */
s32 sceDisplayEnable(void)
{
    s32 prev = g_display.enable;

    g_display.enable = 1;
    g_display.enableResume = 1;
    return prev;
}

/* 0x00001D04 */
s32 sceDisplayDisable(void)
{
    s32 prev = g_display.enable;

    g_display.enableResume = 0;
    g_display.enable = 0;
    return prev;
}

/* 0x00001E3C */
s32 sceDisplayIsForeground(void)
{
    return g_display.apitype == 2;
}

/* 0x00001E50 */
s32 sceDisplayGetForegroundLevel(void)
{
    return g_display.apitype;
}

/* ------------------------------------------------------------------------- */
/* Hold / resume mode                                                        */
/* ------------------------------------------------------------------------- */

/* 0x00001D7C */
s32 sceDisplaySetHoldMode(s32 mode)
{
    if (pspK1IsUserMode())
        mode = (mode != 0);

    g_display.holdMode = mode;
    return SCE_ERROR_OK;
}

/* 0x00001DA4 */
s32 sceDisplaySetResumeMode(s32 mode)
{
    g_display.resumeMode = mode;
    return SCE_ERROR_OK;
}

/* 0x00001DB4 */
s32 sceDisplayGetResumeMode(s32 *pMode)
{
    s32 oldK1 = pspShiftK1();

    if (!pspK1PtrOk(pMode)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    *pMode = g_display.resumeMode;
    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/* ------------------------------------------------------------------------- */
/* Display mode                                                              */
/* ------------------------------------------------------------------------- */

/* 0x00001418 - TODO: reverse (queue mode change, program LCD timings). */
s32 sceDisplaySetMode(s32 mode, s32 width, s32 height)
{
    (void)mode;
    (void)width;
    (void)height;

    return SCE_ERROR_OK;
}

/* 0x00001704 */
s32 sceDisplayGetMode(s32 *pMode, s32 *pWidth, s32 *pHeight)
{
    s32 oldK1 = pspShiftK1();
    s32 oldIntr;

    if (!pspK1PtrOk(pMode) || !pspK1PtrOk(pWidth) || !pspK1PtrOk(pHeight)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    oldIntr = sceKernelCpuSuspendIntr();

    if (pMode != NULL) {
        s32 mode = g_display.mode;

        /* Only report a recognised LCD mode id to user-mode callers. */
        if (pspK1IsUserMode()
            && mode != SCE_DISPLAY_MODE_LCD_A && mode != SCE_DISPLAY_MODE_LCD_B
            && mode != SCE_DISPLAY_MODE_LCD_C && mode != SCE_DISPLAY_MODE_LCD_D
            && mode != SCE_DISPLAY_MODE_LCD_E)
            mode = 0;

        *pMode = mode;
    }
    if (pWidth != NULL)
        *pWidth = g_display.width;
    if (pHeight != NULL)
        *pHeight = g_display.height;

    sceKernelCpuResumeIntr(oldIntr);
    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/* ------------------------------------------------------------------------- */
/* Framebuffer                                                               */
/* ------------------------------------------------------------------------- */

/* 0x00001814 - TODO: reverse (deferred framebuffer command engine). */
s32 sceDisplay_driver_3E17FE8D(s32 cmd, s32 topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync)
{
    (void)cmd;
    (void)topAddr;
    (void)bufferWidth;
    (void)pixelFormat;
    (void)sync;

    return SCE_ERROR_OK;
}

/* 0x00001A24 - TODO: reverse (framebuffer query engine). */
s32 sceDisplay_driver_F338AAE0(s32 cmd, s32 topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync)
{
    (void)cmd;
    (void)topAddr;
    (void)bufferWidth;
    (void)pixelFormat;
    (void)sync;

    return SCE_ERROR_OK;
}

/* 0x00001E08 */
s32 sceDisplaySetFrameBuf(void *topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync)
{
    return sceDisplay_driver_3E17FE8D(2, (s32)topAddr, bufferWidth, pixelFormat, sync);
}

/* 0x00001B94 */
s32 sceDisplayGetFrameBuf(void *topAddr, s32 *bufferWidth, s32 *pixelFormat, s32 sync)
{
    return sceDisplay_driver_F338AAE0(2, (s32)topAddr, (s32)bufferWidth, (s32)pixelFormat, sync);
}

/* ------------------------------------------------------------------------- */
/* Brightness / backlight                                                    */
/* ------------------------------------------------------------------------- */

/* 0x000012A8 - TODO: reverse (push brightness to the PWM backlight). */
static void setBrightnessInternal(void)
{
}

/* 0x00001C18 - sceDisplay_driver_60112E07 */
s32 sceDisplaySetBrightness(s32 level, s32 arg1)
{
    if ((u32)level >= SCE_DISPLAY_BRIGHTNESS_LEVELS)
        return SCE_ERROR_INVALID_ARGUMENT;
    if ((u32)arg1 >= 2)
        return SCE_ERROR_INVALID_MODE;

    g_display.brightness = level;
    if (g_display.brightnessInhibit == 0)
        setBrightnessInternal();

    return SCE_ERROR_OK;
}

/* 0x00001C78 */
s32 sceDisplayGetBrightness(s32 *pLevel, s32 *pUnk)
{
    s32 oldK1 = pspShiftK1();

    if (!pspK1PtrOk(pLevel) || !pspK1PtrOk(pUnk)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    if (pLevel != NULL)
        *pLevel = g_display.brightness;
    if (pUnk != NULL)
        *pUnk = 0;

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/* 0x00001E5C */
s32 sceDisplaySetBacklightSel(s32 sel, s32 arg1)
{
    if ((u32)sel >= SCE_DISPLAY_BRIGHTNESS_LEVELS)
        return SCE_ERROR_INVALID_ARGUMENT;

    g_display.backlightSel = sel;
    return sceDisplaySetBrightness(g_display.brightnessTable[sel], arg1);
}

/* 0x00001BC8 */
s32 sceDisplayGetBacklightSel(s32 *pSel, s32 *pUnk)
{
    s32 oldK1 = pspShiftK1();

    if (!pspK1PtrOk(pSel) || !pspK1PtrOk(pUnk)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    if (pSel != NULL)
        *pSel = g_display.backlightSel;
    if (pUnk != NULL)
        *pUnk = 0;

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/* ------------------------------------------------------------------------- */
/* Frame rate                                                                */
/* ------------------------------------------------------------------------- */

/* 0x00001DEC */
s32 sceDisplayGetFramePerSec(void)
{
    return sceLcdc_driver_9D4FB8B1();
}

/* ------------------------------------------------------------------------- */
/* VBLANK / hcount                                                           */
/* ------------------------------------------------------------------------- */

/* 0x0000229C - TODO: reverse. */
int sceDisplayAdjustAccumulatedHcount(int arg0)
{
    (void)arg0;

    return SCE_ERROR_OK;
}

/* 0x00002338 - TODO: reverse. */
int sceDisplayGetAccumulatedHcount(void)
{
    return 0;
}

/* 0x00002554 - TODO: reverse. */
int sceDisplayGetCurrentHcount(void)
{
    return 0;
}

/* 0x00002788 */
s32 sceDisplayGetVcount(void)
{
    return g_vblank.vblankCount & 0x7FFFFFFF;
}

/* 0x00002798 - TODO: reverse. */
int sceDisplayIsVblank(void)
{
    return 0;
}

/* 0x000027B8 - TODO: reverse. */
s32 sceDisplayGetVblankRest(void)
{
    return 0;
}

/* 0x000027E4 - TODO: reverse (sceDisplay_driver_8475E040). */
s32 sceDisplay_driver_8475E040(void)
{
    return SCE_ERROR_OK;
}

/* 0x0000281C - TODO: reverse. */
s32 sceDisplayIsVsync(void)
{
    return 0;
}

/* 0x00002860 - TODO: reverse. */
s32 sceDisplayWaitVblank(void)
{
    return SCE_ERROR_OK;
}

/* 0x0000287C - TODO: reverse. */
s32 sceDisplayWaitVblankCB(void)
{
    return SCE_ERROR_OK;
}

/* 0x00002898 - TODO: reverse. */
int sceDisplayWaitVblankStart(void)
{
    return SCE_ERROR_OK;
}

/* 0x000028B8 - TODO: reverse. */
s32 sceDisplayWaitVblankStartCB(void)
{
    return SCE_ERROR_OK;
}

/* 0x000028D8 - TODO: reverse (sceDisplay_driver_A70066A1). */
s32 sceDisplayWaitVblankStartMulti(s32 count)
{
    (void)count;

    return SCE_ERROR_OK;
}

/* 0x000028F4 - TODO: reverse (sceDisplay_driver_113958AE). */
s32 sceDisplayWaitVblankStartMultiCB(s32 count)
{
    (void)count;

    return SCE_ERROR_OK;
}

/* 0x00002910 - TODO: reverse (sceDisplay_driver_CE8A328E). */
int sceDisplay_driver_CE8A328E(void)
{
    return SCE_ERROR_OK;
}

/* 0x0000295C - TODO: reverse. */
s32 sceDisplaySetPseudoVsync(s32 mode)
{
    (void)mode;

    return SCE_ERROR_OK;
}

/* 0x00002998 */
s32 sceDisplayIsPseudoField(void)
{
    return g_vblank.pseudoField != 0;
}

/* ------------------------------------------------------------------------- */
/* Unsupported driver entry points (return SCE_ERROR_NOT_SUPPORTED).         */
/* ------------------------------------------------------------------------- */

/* 0x00001D1C */
s32 sceDisplay_driver_BA3ADBF0(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D28 */
s32 sceDisplay_driver_78AF29C6(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D34 */
s32 sceDisplay_driver_9B18DDDD(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D40 */
s32 sceDisplay_driver_AF2E6CDC(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D4C */
s32 sceDisplay_driver_F455917F(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D58 */
s32 sceDisplay_driver_401450A6(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D64 */
s32 sceDisplay_driver_D94EB277(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001D70 */
s32 sceDisplay_driver_7DF044BA(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* 0x00001DE0 */
s32 sceDisplay_driver_996881D2(void)
{
    return g_display.unk120;
}
