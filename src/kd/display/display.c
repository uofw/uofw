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
#include <common/hardware.h>

#include <interruptman.h>
#include <modulemgr_init.h>
#include <sysmem_kdebug.h>
#include <sysmem_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <sysmem_utils_kernel.h>
#include <threadman_kernel.h>
#include <lowio_gpio.h>
#include <ge_kernel.h>
#include <idstorage.h>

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
static void setBrightnessInternal(s32 level);
static s32 readFrameClock(void);
static s32 waitVblankStartCore(s32 count, s32 allowCallback);
static s32 waitVblankCore(s32 allowCallback);
static s32 setPseudoVsyncAlarm(s32 mode);
static s32 teardownVblank(void);
static s32 frameClockReset(s32 resumeOnly);
static void resetApbTimer1(void);
static s32 readLcdcTimings(void);
static s32 suspendFrameClock(void);
static s32 programFrameBufToHw(s32 topAddr, s32 width, s32 height, s32 sync, s32 pixelFormat);
static void togglePowerInternal(void);
static s32 geClearStep(void);
static s32 vblankSetup(void);
static s32 vblankSubIntrHandler(void);
static s32 vblankIntrHandler(s32 intrNum);
static s32 intr50Handler(void);
static s32 vblankIntrEnable(s32 intrNum, s32 subIntrNum);
static s32 vblankIntrDisable(s32 intrNum, s32 subIntrNum);
static s32 vblankIntrSuspend(s32 intrNum, s32 subIntrNum, s32 *state);
static s32 vblankIntrResume(s32 intrNum, s32 subIntrNum, s32 state);
static s32 clearScreen(s32 mode, s32 bufferWidth, s32 framesLeft, s32 fadeStep);
static s32 geBuildClearList(s32 texAddr, s32 fbAddr, s32 bufferWidth, s32 mode,
                            s32 width, s32 height, s32 color);
static s32 geFinalize(void);
static s32 displayInitCallback(void *data, s32 arg, void *opt);
static s32 applyBacklightPwm(s32 level);
s32 sceDisplayEnd(void);
s32 sceDisplay_driver_3E17FE8D(s32 slot, s32 topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync);

s32 sceDisplayGetFrameBuf(void **topAddr, s32 *bufferWidth, s32 *pixelFormat, s32 sync);
s32 sceDisplaySetFrameBuf(void *topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync);
s32 sceDisplayIsVsync(void);
s32 sceDisplay_driver_8475E040(void);

/* .data - the system-event handler, registered while the driver is resident. */
SceSysEventHandler g_displaySysEvent = {
    .size = sizeof(SceSysEventHandler),
    .name = "SceDisplay",
    .typeMask = 0x00FFFF00, /* the power/suspend/resume event range */
    .handler = displaySysEventHandler,
    .gp = 0,
    .busy = SCE_FALSE,
    .next = NULL,
    .reserved = { 0 }
};

/*
 * Sub-interrupt management callbacks handed to the interrupt manager when the
 * VBLANK interrupt handler is registered. They turn individual VBLANK
 * sub-interrupts on and off in g_vblank.enabledSubIntrs.
 */
static SceIntrCb g_vblankIntrCb = {
    sizeof(SceIntrCb), /* size */
    0,                 /* u4 */
    NULL,              /* cbRegBefore */
    NULL,              /* cbRegAfter */
    NULL,              /* cbRelBefore */
    vblankIntrDisable, /* cbRelAfter */
    vblankIntrEnable,  /* cbEnable */
    vblankIntrDisable, /* cbDisable */
    vblankIntrSuspend, /* cbSuspend */
    vblankIntrResume,  /* cbResume */
    NULL               /* cbIsOccured */
};

/* Interrupt-handler descriptor (arg5 of sceKernelRegisterIntrHandler). */
static SceIntrHandler g_vblankIntrHandlerInfo = {
    sizeof(SceIntrHandler), /* size */
    0x20,                   /* attr */
    &g_vblankIntrCb         /* cb */
};

/*
 * 0x00003ACC - the order in which the VBLANK interrupt handler walks the 32
 * sub-interrupt slots. The GE-sync (0x10..0x13) and callback (0x14..0x17) slots
 * run ahead of the general-purpose ones so the frame is composited before user
 * callbacks observe it.
 */
static const u8 g_vblankPriority[32] = {
    0x10, 0x11, 0x12, 0x13, 0x00, 0x01, 0x02, 0x03,
    0x14, 0x15, 0x16, 0x17, 0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0A, 0x0B, 0x18, 0x19, 0x1A, 0x1B,
    0x0C, 0x0D, 0x0E, 0x0F, 0x1C, 0x1D, 0x1E, 0x1F
};

/* .bss */
static SceDisplay g_display;
static SceDisplayVblank g_vblank;
static SceDisplayGeClear g_geClear;

/* Pack a GE command word: command byte in the top 8 bits, 24-bit argument. */
#define GE_CMD(cmd, arg) (((u32)(cmd) << 24) | ((u32)(arg) & 0x00FFFFFF))

/*
 * GE display-list template for the screen clear. clearScreen() copies these 24
 * command words into the EDRAM list buffer, then geBuildClearList() patches the
 * framebuffer/texture addresses, pixel format and screen size into the slots
 * marked below before appending the sprite vertices. The list textures the old
 * screen onto a scratch buffer as eight sprites, so the fade keeps the picture
 * while dimming it.
 */
static const u32 g_geClearTemplate[24] = {
    GE_CMD(SCE_GE_CMD_FBP, 0),           /* 0x00 patched: dst framebuffer low  */
    GE_CMD(SCE_GE_CMD_FBW, 0),           /* 0x04 patched: dst stride + addr hi  */
    GE_CMD(SCE_GE_CMD_FPF, 3),           /* 0x08 patched: framebuffer pixel fmt */
    GE_CMD(SCE_GE_CMD_SCISSOR1, 0),      /* 0x0C scissor top-left (0,0)         */
    GE_CMD(SCE_GE_CMD_SCISSOR2, 0),      /* 0x10 patched: scissor bottom-right  */
    GE_CMD(SCE_GE_CMD_REGION1, 0),       /* 0x14 drawing region top-left        */
    GE_CMD(SCE_GE_CMD_REGION2, 0),       /* 0x18 patched: drawing region size   */
    GE_CMD(SCE_GE_CMD_OFFSETX, 0),       /* 0x1C offset x = 0                   */
    GE_CMD(SCE_GE_CMD_OFFSETY, 0),       /* 0x20 offset y = 0                   */
    GE_CMD(SCE_GE_CMD_TMODE, 0),         /* 0x24 texture mode                   */
    GE_CMD(SCE_GE_CMD_TBP0, 0),          /* 0x28 patched: texture address low   */
    GE_CMD(SCE_GE_CMD_TBW0, 0),          /* 0x2C patched: texture stride + hi   */
    GE_CMD(SCE_GE_CMD_TSIZE0, 0x0909),   /* 0x30 texture size 512x512           */
    GE_CMD(SCE_GE_CMD_TPF, 3),           /* 0x34 patched: texture pixel format  */
    GE_CMD(SCE_GE_CMD_TWRAP, 0x0101),    /* 0x38 texture wrap = clamp/clamp     */
    GE_CMD(SCE_GE_CMD_TFUNC, 0),         /* 0x3C texture function = modulate    */
    GE_CMD(SCE_GE_CMD_TME, 1),           /* 0x40 texture mapping enable         */
    GE_CMD(SCE_GE_CMD_OFFSET, 0),        /* 0x44 vertex-address offset base     */
    GE_CMD(SCE_GE_CMD_VTYPE, 0x80011E),  /* 0x48 vertex type: tex u16+c8888+xyz */
    GE_CMD(SCE_GE_CMD_BASE, 0),          /* 0x4C patched: vertex address base   */
    GE_CMD(SCE_GE_CMD_VADR, 0),          /* 0x50 patched: vertex address low    */
    GE_CMD(SCE_GE_CMD_PRIM, 0x060010),   /* 0x54 draw 16 sprite vertices        */
    GE_CMD(SCE_GE_CMD_FINISH, 0),        /* 0x58 finish                         */
    GE_CMD(SCE_GE_CMD_END, 0)            /* 0x5C end                            */
};

/*
 * GE "reset" display list used by geFinalize() when a new program takes over.
 * Every command carries a zero argument, so it clears the framebuffer, texture
 * and vertex state and draws nothing. Submitted verbatim - no slots are patched.
 */
static const u32 g_geFinalizeTemplate[20] = {
    GE_CMD(SCE_GE_CMD_FBP, 0),
    GE_CMD(SCE_GE_CMD_FBW, 0),
    GE_CMD(SCE_GE_CMD_FPF, 0),
    GE_CMD(SCE_GE_CMD_SCISSOR2, 0),
    GE_CMD(SCE_GE_CMD_REGION2, 0),
    GE_CMD(SCE_GE_CMD_TMODE, 0),
    GE_CMD(SCE_GE_CMD_TBP0, 0),
    GE_CMD(SCE_GE_CMD_TBW0, 0),
    GE_CMD(SCE_GE_CMD_TSIZE0, 0),
    GE_CMD(SCE_GE_CMD_TPF, 0),
    GE_CMD(SCE_GE_CMD_TWRAP, 0),
    GE_CMD(SCE_GE_CMD_TFUNC, 0),
    GE_CMD(SCE_GE_CMD_TME, 0),
    GE_CMD(SCE_GE_CMD_OFFSET, 0),
    GE_CMD(SCE_GE_CMD_VTYPE, 0),
    GE_CMD(SCE_GE_CMD_BASE, 0),
    GE_CMD(SCE_GE_CMD_VADR, 0),
    GE_CMD(SCE_GE_CMD_PRIM, 0),
    GE_CMD(SCE_GE_CMD_FINISH, 0),
    GE_CMD(SCE_GE_CMD_END, 0)
};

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

/*
 * 0x00000000
 *
 * Firmware-reboot teardown. Depending on the active panel mode, the running
 * application type and the hardware model, it decides which DMACPLUS display
 * engine is live (engineSel) and whether the framebuffer must be preserved
 * across the reboot (geomSel), then either clears the display slots, hands the
 * framebuffer off to the next firmware, or copies it into eDRAM and rebinds the
 * controller to that copy. Every path ends by resuming interrupts and calling
 * sceDisplayEnd().
 */
s32 module_reboot_before(SceSize args, void *argp)
{
    SceDisplay *ctx = &g_display;
    s32 oldIntr;
    s32 engineSel = 0; /* which DMACPLUS display engine is active (0..3) */
    s32 geomSel = 0;   /* framebuffer-preservation geometry (0..2) */
    s32 mode;
    s32 fbIndex = 0;
    s32 edramAddr;
    s32 cfb;
    s32 ccc;
    s32 reg0 = 0;
    s32 reg1 = 0;
    s32 i;
    s32 lineBytes;
    s32 srcStride;
    s32 destStride;
    s32 pixCode;
    s32 (*sm1op)(s32);

    (void)args;
    (void)argp;

    oldIntr = sceKernelCpuSuspendIntr();
    if (ctx->holdMode != 0) {
        geomSel = 1;
        engineSel = 1;
    }
    mode = ctx->mode;

    if (mode == 0x6D1 || mode == 0 || mode == 2001 || mode == 722
        || mode == 978 || mode == 738) {
        /* A known panel mode is live: decide from the active framebuffer. */
        ccc = sceDmacplus_driver_CCCF6069(mode);
        cfb = (s32)ctx->fbCmd[2].curFrameBuf;
        if (cfb == ccc) {
            /* The controller already points at our framebuffer: keep the
               hold-mode geomSel/engineSel defaults for a supported format,
               otherwise drop both. */
            if (((cfb >> 23) & 0x3F) != 8
                || ((53 >> ((cfb >> 29) & 7)) & 1) == 0) {
                geomSel = 0;
                engineSel = 0;
            }
        } else if (ccc == 0) {
            geomSel = 0;
            engineSel = 0;
        } else if (ctx->holdMode != 2) {
            engineSel = 0;              /* geomSel keeps its hold-mode value */
        } else {
            geomSel = 0;
            /* engineSel stays at the hold-mode default for a supported live
               format, otherwise the framebuffer must be copied (engineSel 2). */
            if (((ccc >> 23) & 0x3F) != 8
                || ((53 >> ((ccc >> 29) & 7)) & 1) == 0)
                engineSel = 2;
            /* On model 0, panels 722/978/738 force the engine off. */
            if (sceKernelGetModel() == 0) {
                mode = ctx->mode;
                if (mode == 722 || mode == 978 || mode == 738)
                    engineSel = 0;
            }
        }
    } else if (sceKernelApplicationType() == 256 && (u32)(ctx->mode - 465) < 2) {
        geomSel = 2;
        engineSel = 1;
    } else if (sceKernelApplicationType() == 768) {
        /* Probe the live DMACPLUS format. */
        ccc = sceDmacplus_driver_CCCF6069(0);
        if (ccc == 0) {
            geomSel = 2;
            engineSel = 1;
        } else {
            ccc = sceDmacplus_driver_CCCF6069(0);
            geomSel = 0;
            if (((ccc >> 23) & 0x3F) == 8
                && ((53 >> ((ccc >> 29) & 7)) & 1) != 0) {
                geomSel = 2;
                engineSel = 1;
            } else {
                engineSel = 0;
            }
        }
    } else {
        geomSel = 0;
        engineSel = 0;
    }

    /* Tear the current engine down (shared by every selection). */
    if (engineSel == 0 || engineSel == 3) {
        for (i = 0; i < 4; i++)
            sceDisplay_driver_3E17FE8D(i, 0, 0, 3, 1);
        sceKernelCpuResumeIntr(oldIntr);
        sceDisplayWaitVblankStart();
        oldIntr = sceKernelCpuSuspendIntr();
        sceDmacplus_driver_A3AA8D00(0);
    }

    if (engineSel == 0) {
        /* Reprogram the framebuffer for the mode we keep. */
        if (ctx->endRequested == 0) {
            fbIndex = ctx->newModeIndex;
        } else {
            mode = ctx->mode;
            if (mode == 0 || mode == 0x6D1 || mode == 2001 || mode == 722
                || mode == 978 || mode == 738)
                fbIndex = ctx->newModeIndex;
            else
                fbIndex = 0;
        }
        if (sceKernelGetModel() == 0 && ctx->holdMode == 2)
            fbIndex = 0;
        programFrameBufToHw(fbIndex, 480, 272, 0, 3);
        if (ctx->sm1Operations != NULL && fbIndex == 0) {
            sm1op = *(s32 (**)(s32))((u8 *)ctx->sm1Operations + 0x24);
            sm1op(3);
        }
    }

    /* eDRAM housekeeping, common to every engine selection. */
    edramAddr = sceGeEdramGetAddr();
    if (geomSel == 0) {
        s32 hw = sceGeEdramGetHwSize();
        sceGeEdramSetSize(hw);
        sceGeEdramSetAddrTranslation(1024);
        sceKernelMemset32((void *)edramAddr, 0, hw);
        sceKernelDcacheWritebackAll();
        sceGeEdramSetSize(0x200000);
    } else if (geomSel == 1) {
        edramAddr += 0x1E0000;
        sceKernelMemset32((void *)edramAddr, 0, 0x20000);
        sceKernelDcacheWritebackAll();
    }

    if (engineSel == 0 || engineSel == 3) {
        sceKernelDisableSubIntr(SCE_VBLANK_INT, 0x12);
        sceDmacplus_driver_A3AA8D00(edramAddr);
    } else if (engineSel == 2) {
        /* engineSel == 2: snapshot the live framebuffer into eDRAM. */
        sceDmacplus_driver_33CD36DD(0, &reg0, &reg1);
        ccc = sceDmacplus_driver_CCCF6069(0);
        edramAddr = sceGeEdramGetAddr();
        if (reg1 != 0) {
            lineBytes = 960;
            destStride = 1024;
            srcStride = reg0 << 1;
        } else {
            lineBytes = 1920;
            destStride = 2048;
            srcStride = reg0 << 2;
        }
        {
            s32 src = ccc;
            s32 dst = edramAddr;
            for (i = 271; i >= 0; i--) {
                memcpy((void *)dst, (void *)src, lineBytes);
                src += srcStride;
                dst += destStride;
            }
        }
        sceKernelDcacheWritebackAll();
        edramAddr = sceGeEdramGetAddr();
        if ((u32)reg1 < 4)
            pixCode = (147 >> (reg1 * 2)) & 3;
        else
            pixCode = (s32)0x80000108;
        sceDisplay_driver_3E17FE8D(0, edramAddr, 512, pixCode, 1);
        sceKernelCpuResumeIntr(oldIntr);
        sceDisplayWaitVblankStart();
        oldIntr = sceKernelCpuSuspendIntr();
    }
    /* engineSel == 1: nothing more to tear down. */

    sceKernelCpuResumeIntr(oldIntr);
    sceDisplayEnd();
    return SCE_ERROR_OK;
}

/*
 * 0x00001378
 *
 * Push one framebuffer configuration straight to the hardware: translate the
 * pixel format to the LCDC code, remember the request in the driver context,
 * then program the LCDC and DMACPLUS. Used by the reboot and resume paths that
 * bypass the usual VBLANK-deferred command queue.
 */
static s32 programFrameBufToHw(s32 topAddr, s32 width, s32 height, s32 sync, s32 pixelFormat)
{
    s32 lcdcPixfmt;

    if ((u32)pixelFormat < 4)
        lcdcPixfmt = (57 >> (pixelFormat * 2)) & 3;
    else
        lcdcPixfmt = (s32)0x80000108;

    g_display.progWidth = width;
    g_display.progHeight = height;
    g_display.progSync = sync;
    g_display.progPixelFormat = pixelFormat;

    sceLcdc_driver_E9DBD35F(topAddr, width, height, lcdcPixfmt);
    sceDmacplus_driver_E9B746F9();
    sceDmacplus_driver_88ACB6F1(width, sync, lcdcPixfmt);
    sceDmacplus_driver_ED849260();
    return SCE_ERROR_OK;
}

/*
 * 0x00000BFC
 *
 * System-event handler. Services the power/suspend/resume events the power
 * manager broadcasts: it parks or restores the frame-sync clock, drives the
 * GPIO/PWM backlight and DMACPLUS, and stashes the framebuffer across suspend.
 * `param` points at the broadcast argument block; its word at +0x14 is the
 * save area the suspend/resume events read and write.
 */
static s32 displaySysEventHandler(s32 eventId, char *eventName, void *param, s32 *result)
{
    s32 *args = (s32 *)param;
    u8 *save;

    (void)eventName;
    (void)result;

    switch (eventId) {
    case 0x400A: /* save framebuffer and park the panel before suspend */
        save = (u8 *)args[5];
        *(s32 *)(save + 0x5C) = g_display.modePayload;
        sceDisplayGetFrameBuf((void **)(save + 0x38), (s32 *)(save + 0x3C),
                              (s32 *)(save + 0x40), 1);
        if (args[1] != 2) {
            if (g_display.model == 0) {
                scePwm_driver_B99A9B50(1);
                scePwm_driver_B99A9B50(0);
                sceGpioPortClear(1);
            }
            suspendFrameClock();
        }
        return SCE_ERROR_OK;

    case 1024: /* entering suspend: remember the backlight level */
        save = (u8 *)args[5];
        *(s32 *)(save + 0x50) = g_display.lastBrightness;
        g_display.switchDelay = 10;
        return SCE_ERROR_OK;

    case 1026: /* query: is a display transition still in flight? */
        if (g_display.onState != g_display.enableResume)
            return eventId;
        if (g_display.switchDelay > 0)
            return -1;
        if (g_display.modeChangeFlags != 0)
            return -1;
        if (g_display.reserved0x118 != 0)
            return -1;
        return SCE_ERROR_OK;

    case 0x1000A: /* resume: re-queue the current mode and restart the clock */
        if (g_display.resumeMode != 0) {
            g_display.fbCmd[2].flags = 1;
            g_display.fbCmd[2].newFrameBuf = NULL;
            if (g_display.apitype == 2)
                g_display.apitype = -1;
            else
                g_display.fbCmd[2].curFrameBuf = NULL;
        }
        if (g_display.model == 0) {
            sceGpioSetPortMode(0, 0);
            g_display.onState = -1;
        }
        frameClockReset(0);
        readLcdcTimings();
        return SCE_ERROR_OK;

    case 0x1000F: /* resume the display: wait a field boundary, power it back on */
        while (sceDisplayIsVblank() == 1)
            ;
        while (sceDisplayIsVblank() == 0)
            ;
        if (g_display.model == 0) {
            if (g_display.enableResume != 0) {
                g_display.gpioPendingState = 0;
                sceGpioPortSet(1);
                sceDmacplus_driver_ED849260();
            } else {
                sceGpioPortClear(1);
                sceDmacplus_driver_E9B746F9();
            }
            g_display.onState = g_display.enableResume;
            if (g_display.hasPwmInfo)
                scePwm_driver_94552DD4(0, g_display.pwmFreq, 25, 24);
            else
                scePwm_driver_94552DD4(0, g_display.pwmFreq, 25, 1);
        }
        g_display.lastBrightness = 0;
        return SCE_ERROR_OK;

    case 0x40000: /* resume the frame-sync clock only */
        frameClockReset(1);
        return SCE_ERROR_OK;

    default:
        return SCE_ERROR_OK;
    }
}

/* ------------------------------------------------------------------------- */
/* Initialisation / teardown                                                 */
/* ------------------------------------------------------------------------- */

/*
 * 0x000004EC
 *
 * Bring the LCD, backlight and VBLANK subsystem up. This driver (display_01g)
 * only supports hardware model 0; any other model is rejected. The per-panel
 * backlight calibration is read from ID-storage key 8 (falling back to a built
 * in table), the VBLANK interrupt handler is installed, and - unless a later
 * boot stage already left a framebuffer running - the initial 480x272 buffer is
 * pushed to the hardware. On model 0 the current backlight duty is recovered
 * from the PWM block so the brightness level survives the handoff.
 */
s32 sceDisplayInit(void)
{
    u16 idStorage[256];     /* ID-storage key 8 record (512 bytes). */
    u16 pwmInfo[2];         /* scePwm_12CCFDDD period/duty (model 0 only). */
    s32 dmacOut0 = 0;       /* 33CD36DD outputs (0 unused, strideSel, pixSel). */
    s32 dmacStrideSel = 0;
    s32 dmacPixSel = 0;
    void *sm1;
    SceGameInfo *gameInfo;
    SceDisplayFbCmd *cmd;
    s32 i;
    s32 brightnessPct;

    memset(&g_display, 0, sizeof(g_display));

    /* Model guard: byte is seeded to -1, cleared to 0 only for model 0. */
    g_display.model = -1;
    if (sceKernelGetModel() == 0)
        g_display.model = 0;
    if (g_display.model < 0)
        return (s32)0x80000004;

    /* Built-in backlight calibration, overridden by ID-storage key 8. */
    g_display.pwmFreq = 24;
    g_display.brightnessTable[0] = 0;
    g_display.brightnessTable[1] = 24;
    g_display.brightnessTable[2] = 40;
    g_display.brightnessTable[3] = 72;
    g_display.brightnessTable[4] = 100;
    g_display.backlightSel = 0;

    if (sceIdStorageLookup(8, 0, idStorage, sizeof(idStorage)) < 0)
        memset(idStorage, 0, sizeof(idStorage));

    if (*(const u32 *)idStorage == 0x4C434470) {
        /* Valid calibration record: recover the PWM frequency selector and the
         * per-step brightness percentages from the stored raw counts. */
        u16 flags = idStorage[8];
        s32 divisor;

        g_display.pwmFreq = (s16)((flags & 1 ? 0 : 8) | ((flags << 3) & 0x30));
        divisor = idStorage[9];
        if (flags & 8) {
            g_display.hasPwmInfo = 1;
            if (divisor != 0) {
                g_display.brightnessTable[1] = (u8)((divisor - idStorage[10]) * 100 / divisor);
                g_display.brightnessTable[2] = (u8)((divisor - idStorage[11]) * 100 / divisor);
                g_display.brightnessTable[3] = (u8)((divisor - idStorage[12]) * 100 / divisor);
                g_display.brightnessTable[4] = (u8)((divisor - idStorage[13]) * 100 / divisor);
            }
        } else if (divisor != 0) {
            g_display.brightnessTable[1] = (u8)(idStorage[10] * 100 / divisor);
            g_display.brightnessTable[2] = (u8)(idStorage[11] * 100 / divisor);
            g_display.brightnessTable[3] = (u8)(idStorage[12] * 100 / divisor);
            g_display.brightnessTable[4] = (u8)(idStorage[13] * 100 / divisor);
        }
    }

    vblankSetup();

    /* Reset the four deferred framebuffer-command slots. */
    for (i = 0, cmd = &g_display.fbCmd[0]; i < 4; i++, cmd++) {
        cmd->flags = 0;
        cmd->newFrameBuf = NULL;
        cmd->curFrameBuf = NULL;
        cmd->bufferWidth = 0;
        cmd->type = 3;
    }
    g_display.width = 480;
    g_display.height = 272;
    g_display.curModeIndex = 0;
    g_display.newModeIndex = 0;
    g_display.mode = 0;
    g_display.modePayload = 0;
    g_display.pendingMode = 0;

    if (g_display.model == 0) {
        /* Sample the LCD-present GPIO to decide the initial power state. */
        s32 on;
        sceGpioSetPortMode(0, 0);
        on = sceGpioPortRead();
        if ((on & 1) != 0) {
            g_display.onState = 1;
            g_display.enable = 1;
            g_display.enableResume = 1;
        }
    }

    g_display.pwmState = 0;
    sm1 = sceKernelSm1ReferOperations();
    g_display.sm1Operations = sm1;
    if (sm1 != NULL) {
        if ((*(s32 (**)(void))((u8 *)sm1 + 0x10))() != 0x534D)
            g_display.sm1Operations = NULL;
    }
    if (g_display.sm1Operations != NULL) {
        if (sceKernelApplicationType() == 512)
            g_display.unk120 = 0x200000A;
    }

    sceDmacplus_driver_33CD36DD(&dmacOut0, &dmacStrideSel, &dmacPixSel);

    if (dmacStrideSel != 0) {
        /* A framebuffer is already scanning out (chain-loaded): adopt it. */
        s32 ccc = sceDmacplus_driver_CCCF6069(0);
        s32 pixCode = ((u32)dmacPixSel < 4) ? ((147 >> (dmacPixSel * 2)) & 3)
                                            : (s32)0x80000108;
        g_display.fbCmd[2].type = pixCode;
        g_display.fbCmd[2].curFrameBuf = (void *)ccc;
        g_display.fbCmd[2].newFrameBuf = (void *)ccc;
        g_display.fbCmd[2].bufferWidth = dmacStrideSel;
        dmacPixSel = pixCode;
    }

    g_display.apitype = -2;
    g_display.progWidth = -1;
    g_display.progHeight = -1;
    g_display.progSync = -1;
    g_display.progPixelFormat = -1;

    if (dmacStrideSel == 512) {
        /* Retail dispatches the apitype through a jump table indexed by
         * (apitype - 0x120); the disc/MS/EF/usbwlan launch types clear the
         * screen before handing over (accepted codegen divergence). */
        s32 at = sceKernelInitApitype();
        if ((at >= 0x120 && at <= 0x126) || (at >= 0x130 && at <= 0x133) ||
            (at >= 0x140 && at <= 0x145) || (at >= 0x150 && at <= 0x156) ||
            at == 0x160) {
            g_display.initState = 1;
            clearScreen(dmacPixSel, dmacStrideSel, 240, 4);
        }
    }

    if (g_display.model == 0) {
        /* Recover the current backlight duty from the PWM block so the level
         * survives the handoff from the boot loader. */
        s32 pwmRet = scePwm_driver_12CCFDDD(0, &pwmInfo[0], &pwmInfo[1]);
        if (pwmRet != 0) {
            if (g_display.hasPwmInfo != 0)
                pwmInfo[1] = (u16)(pwmInfo[0] - pwmInfo[1]);
            if (pwmInfo[0] != 0) {
                brightnessPct = pwmInfo[1] * 100 / pwmInfo[0];
                g_display.lastBrightness = brightnessPct;
                if (g_display.hasPwmInfo != 0) {
                    /* Map the measured percentage onto the highest table step
                     * at or below it. */
                    for (i = 4; i >= 0; i--) {
                        if (g_display.brightnessTable[i] < brightnessPct)
                            break;
                    }
                    g_display.backlightSel = (u8)i;
                } else {
                    g_display.brightness = brightnessPct;
                    for (i = 0; i < 5; i++) {
                        if (g_display.brightnessTable[i] >= brightnessPct)
                            break;
                    }
                    g_display.backlightSel = (u8)i;
                }
            }
        } else if (pwmInfo[0] != 25) {
            /* pwmRet == 0 here: the retail beqzl reloads v0 with pwmInfo[0]
             * (the PWM period) in its delay slot, so this guard tests the
             * period, not the return value. */
            g_display.backlightSel = 1;
            applyBacklightPwm(g_display.brightnessTable[1]);
            g_display.brightness = g_display.brightnessTable[1];
        }
    }

    readLcdcTimings();
    sceKernelRegisterSubIntrHandler(SCE_VBLANK_INT, 0x12,
                                    (void *)vblankSubIntrHandler, NULL);
    sceKernelEnableSubIntr(SCE_VBLANK_INT, 0x12);
    sceKernelRegisterSysEventHandler(&g_displaySysEvent);

    gameInfo = sceKernelGetGameInfo();
    if (gameInfo != NULL &&
        strcmp((char *)gameInfo->param_product_string, "ULJM05007") == 0)
        g_display.isHomebrew = 1;

    if (g_display.fbCmd[2].curFrameBuf == NULL) {
        if (g_display.enable != 0) {
            sceDisplayWaitVblankStart();
            sceDmacplus_driver_A3AA8D00(0);
            sceDisplayWaitVblankStart();
        } else {
            sceDmacplus_driver_A3AA8D00(0);
            programFrameBufToHw(0, 480, 272, 512, 3);
            if (g_display.sm1Operations != NULL) {
                s32 (*sm1op)(s32) =
                    *(s32 (**)(s32))((u8 *)g_display.sm1Operations + 0x24);
                sm1op(3);
            }
            g_display.enable = 1;
            g_display.enableResume = 1;
            sceDisplayWaitVblankStart();
        }
    }

    sceKernelSetInitCallback((SceKernelBootCallbackFunction)displayInitCallback,
                             2, NULL);
    return SCE_ERROR_OK;
}

/* ------------------------------------------------------------------------- */
/* The VBLANK machinery and the per-frame display worker set up by            */
/* sceDisplayInit: interrupt bring-up, the dispatch handlers and the worker.  */
/* ------------------------------------------------------------------------- */

/*
 * 0x000025AC
 *
 * Bring up the VBLANK machinery: allocate the per-thread storage and the event
 * flag that WaitVblank* callers block on, start the frame-sync APB timer, and
 * register the VBLANK (30) and pseudo-vsync (50) interrupt handlers. All 16
 * VBLANK sub-interrupts are made acceptable from user mode before the interrupt
 * is enabled.
 */
static s32 vblankSetup(void)
{
    s32 i;

    memset(&g_vblank, 0, sizeof(g_vblank));
    g_vblank.pseudoVsyncMode = -1;
    g_vblank.isSetup = 0;
    g_vblank.ktlsId = sceKernelAllocateKTLS(32, NULL, NULL);
    g_vblank.eventFlagId = sceKernelCreateEventFlag("SceDisplayVblank", 513, 0, NULL);
    sceSysreg_driver_4841B2D2(1);
    resetApbTimer1();
    sceKernelRegisterIntrHandler(SCE_VBLANK_INT, 1, (void *)vblankIntrHandler,
                                 NULL, &g_vblankIntrHandlerInfo);
    sceKernelRegisterIntrHandler(50, 2, (void *)intr50Handler, NULL, NULL);
    for (i = 0; i < 16; i++)
        sceKernelSetUserModeIntrHanlerAcceptable(SCE_VBLANK_INT, i, 1);
    sceKernelEnableIntr(SCE_VBLANK_INT);
    return SCE_ERROR_OK;
}

/* 0x000029A8 - enable one VBLANK sub-interrupt. */
static s32 vblankIntrEnable(s32 intrNum, s32 subIntrNum)
{
    (void)intrNum;
    g_vblank.enabledSubIntrs |= (1 << subIntrNum);
    return SCE_ERROR_OK;
}

/* 0x000029C8 - disable one VBLANK sub-interrupt (also used on release). */
static s32 vblankIntrDisable(s32 intrNum, s32 subIntrNum)
{
    (void)intrNum;
    g_vblank.enabledSubIntrs &= ~(1 << subIntrNum);
    return SCE_ERROR_OK;
}

/* 0x000029EC - report a sub-interrupt's enabled state, then disable it. */
static s32 vblankIntrSuspend(s32 intrNum, s32 subIntrNum, s32 *state)
{
    (void)intrNum;
    if (state != NULL)
        *state = (g_vblank.enabledSubIntrs >> subIntrNum) & 1;
    g_vblank.enabledSubIntrs &= ~(1 << subIntrNum);
    return SCE_ERROR_OK;
}

/* 0x00002A24 - restore a sub-interrupt's enabled state. */
static s32 vblankIntrResume(s32 intrNum, s32 subIntrNum, s32 state)
{
    (void)intrNum;
    g_vblank.enabledSubIntrs |= (state << subIntrNum);
    return SCE_ERROR_OK;
}

/*
 * 0x00001EF4 - VBLANK interrupt handler. Bumps the frame counter, advances the
 * pseudo-vsync field state, dispatches every enabled sub-interrupt in priority
 * order, then pulses the event flag that the WaitVblank* services block on.
 */
static s32 vblankIntrHandler(s32 intrNum)
{
    s32 i;

    g_vblank.vblankCount++;

    if (g_vblank.isSetup != 0 && g_vblank.pseudoVsyncMode >= 0) {
        if (readFrameClock() < g_vblank.frameClock)
            g_vblank.pseudoField = 0;
        else if (g_vblank.pseudoField != 0)
            g_vblank.pseudoField--;
    } else {
        g_vblank.pseudoField = 0;
    }

    for (i = 0; i < 32; i++) {
        s32 sub = g_vblankPriority[i];
        if ((g_vblank.enabledSubIntrs & (1 << sub)) != 0)
            sceKernelCallSubIntrHandler(intrNum, sub, sub, 0);
    }

    sceKernelSetEventFlag(g_vblank.eventFlagId,
                          (u32)g_vblank.vblankCount | 0x80000000);
    sceKernelClearEventFlag(g_vblank.eventFlagId, 0);
    return -1;
}

/* 0x00002A40 - pseudo-vsync (interrupt 50) handler. */
static s32 intr50Handler(void)
{
    HW(DISPLAY_PSEUDO_TIMER + 0x1C) = HW(DISPLAY_PSEUDO_TIMER + 0x18);
    g_vblank.pseudoField = 2;
    sceSysreg_driver_4E5C86AA(DISPLAY_PSEUDO_TIMER);
    return -1;
}

/*
 * 0x00001204
 *
 * Bring the LCD panel's power rail in line with the requested state. When the
 * current on-state already matches the request nothing happens; otherwise the
 * panel is switched on (GPIO set + DMACPLUS kick, unless a scan-out is in
 * progress) or off (GPIO clear, with a short switch delay queued). Called from
 * the VBLANK worker for the panels that gate power through GPIO (model 0).
 */
static void togglePowerInternal(void)
{
    s32 oldIntr;

    if (g_display.onState == g_display.enableResume)
        return;

    if (g_display.enableResume == 0) {
        /* 0x1288: power the panel off. */
        g_display.gpioPendingState = 2;
        g_display.onState = g_display.enableResume;
        sceGpioPortClear(1);
        g_display.switchDelay = 11;
        return;
    }

    /* 0x1234: power the panel on, but not in the middle of a scan-out. */
    oldIntr = sceKernelCpuSuspendIntr();
    if (sceDisplayIsVsync() == 0) {
        g_display.gpioPendingState = 0;
        g_display.onState = g_display.enableResume;
        sceGpioPortSet(1);
        sceDmacplus_driver_ED849260();
    }
    sceKernelCpuResumeIntr(oldIntr);
}

/*
 * 0x00000E94
 *
 * The VBLANK display sub-interrupt handler: the per-frame worker that drives the
 * whole display pipeline. Each VBLANK it advances the start-up clear/fade, then
 * (with interrupts held) either applies a pending mode/framebuffer transition or
 * drains the deferred framebuffer-command queue, programming the LCDC/DMACPLUS
 * as needed. Finally it services the panel power sequencing, the GPIO/backlight
 * switch delay and the brightness push. Registered as sub-interrupt 0x10 of the
 * VBLANK line by sceDisplayInit; always returns -1 so the dispatcher keeps it.
 */
static s32 vblankSubIntrHandler(void)
{
    s32 oldIntr;
    s32 slot;      /* lowest queue slot holding a live framebuffer, else -1 */
    s32 fb;        /* that slot's framebuffer address */
    s32 bw, type;  /* the stride and pixel-format being committed */
    s32 active;    /* currently-programmed slot index (seeded from apitype) */
    s32 inhibit;   /* brightness-inhibit countdown, shared across two sources */
    s32 i;
    SceDisplayFbCmd *cmd;

    /* 0x11E8: step the start-up clear/fade; mark it done when it completes. */
    if (g_display.initState == 1) {
        if (geClearStep() != 0)
            g_display.initState = 2;
    }

    /* 0xECC */
    oldIntr = sceKernelCpuSuspendIntr();

    if (g_display.curModeIndex != g_display.newModeIndex) {
        /* A framebuffer/mode transition is in flight. */
        s32 pending = g_display.pendingMode;

        if (pending >= 2) {
            /* 0x1084: still counting down to the switch point. */
            g_display.pendingMode = pending - 1;
            sceDmacplus_driver_A3AA8D00(0);
        } else if (pending == 1) {
            /* 0x1024: commit the new framebuffer to the hardware. */
            programFrameBufToHw(g_display.newModeIndex, g_display.width,
                                g_display.height, g_display.progSync,
                                g_display.progPixelFormat);
            g_display.pendingMode = 0;
            readLcdcTimings();
            if (g_display.sm1Operations != NULL) {
                s32 (*op)(s32) =
                    *(s32 (**)(s32))((u8 *)g_display.sm1Operations + 0x24);
                s32 m = g_display.newModeIndex;
                op((m == 0 || m == 0xB) ? 3 : 0);
            }
        } else {
            /* 0xEFC: hand the controller the new/old buffers and latch it. */
            sceLcdc_driver_C004BBE0(g_display.newModeIndex,
                                    g_display.curModeIndex);
            g_display.curModeIndex = g_display.newModeIndex;
        }
    } else {
        /* 0x10A0: no transition - apply the deferred command queue. */
        slot = -1;
        fb = 0;
        for (i = 0, cmd = &g_display.fbCmd[0]; i < 4; i++, cmd++) {
            if (cmd->flags != 0) {
                cmd->flags = 0;
                cmd->curFrameBuf = cmd->newFrameBuf;
            }
            if (slot < 0 && cmd->curFrameBuf != NULL) {
                fb = (s32)cmd->curFrameBuf;
                slot = i;
            }
        }

        if (slot >= 0) {
            cmd = &g_display.fbCmd[slot];
            bw = cmd->bufferWidth;
            type = cmd->type;
        } else {
            /* 0x11C4: nothing queued - compare against what is live. */
            bw = 0;
            type = g_display.progPixelFormat;
        }

        if (g_display.progPixelFormat == type && g_display.progSync == bw) {
            /* 0x11B4: identical to what is already programmed. */
            g_display.apitype = (s8)slot;
            sceDmacplus_driver_A3AA8D00(fb);
        } else if (sceDisplay_driver_8475E040() < 2) {
            /* 0x1154: too late in the frame - requeue and retry next VBLANK. */
            if (slot >= 0) {
                cmd = &g_display.fbCmd[slot];
                cmd->flags = 2;
                cmd->newFrameBuf = cmd->curFrameBuf;
            }
            active = g_display.apitype;
            if (active != -2) {
                fb = (active < 0) ? 0 : (s32)g_display.fbCmd[active].curFrameBuf;
                sceDmacplus_driver_A3AA8D00(fb);
            }
        } else {
            /* 0x1124: enough lines left - program it now. */
            sceDmacplus_driver_A3AA8D00(fb);
            g_display.apitype = (s8)slot;
            programFrameBufToHw(g_display.newModeIndex, g_display.width,
                                g_display.height, bw, type);
        }
    }

    /* 0xF10: release the lock and service the panel. */
    sceKernelCpuResumeIntr(oldIntr);

    if (g_display.model == 0)
        togglePowerInternal();

    /* 0xF28: tick down the mode-switch settle delay. */
    if (g_display.switchDelay > 0)
        g_display.switchDelay--;

    /* 0xF34: tick down the GPIO change, flushing DMACPLUS when it lands. */
    {
        s32 gpio = g_display.gpioPendingState;
        if (gpio > 0) {
            g_display.gpioPendingState = gpio - 1;
            if (gpio - 1 == 0 && g_display.enable == 0)
                /* Retail jumps into the shared tail with v0 still holding
                 * E9B746F9's return, so that return feeds the inhibit
                 * countdown below in place of brightnessInhibit; verbatim. */
                inhibit = sceDmacplus_driver_E9B746F9();
            else
                inhibit = g_display.brightnessInhibit;
        } else {
            inhibit = g_display.brightnessInhibit;
        }
        if (inhibit > 0)
            g_display.brightnessInhibit = inhibit - 1;
    }

    /* 0xF68: push the backlight once the panel is on and settled. */
    if (g_display.onState == 1) {
        if (g_display.brightnessInhibit != 0)
            return -1;
        if (g_display.model != 0)
            return -1;
        if (g_display.lastBrightness != g_display.brightness)
            applyBacklightPwm(g_display.brightness);
        if (g_display.pwmState == 2) {
            g_display.pwmState = g_display.onState;
            return -1;
        }
        if (g_display.pwmState != g_display.onState)
            return -1;
        g_display.pwmState = 0;
        scePwm_driver_94552DD4(1, 24, 25, 25);
    }

    return -1;
}

/*
 * 0x00002E1C
 *
 * Build one screen-clear GE display list in the EDRAM list buffer and queue it.
 * The static command template is copied in, then the destination framebuffer
 * (fbAddr), the source texture (texAddr, the picture being faded) and the
 * screen geometry are patched into their command slots. Eight textured sprites
 * tile the 480x272 screen in 64-pixel columns. Returns the GE queue id.
 */
static s32 geBuildClearList(s32 texAddr, s32 fbAddr, s32 bufferWidth, s32 mode,
                            s32 width, s32 height, s32 color)
{
    u32 *list = (u32 *)g_geClear.listBuf;
    s32 vtxAddr = g_geClear.listBuf + 0x60;
    SceDisplayClearVertex *vtx = (SceDisplayClearVertex *)vtxAddr;
    s32 i;

    for (i = 0; i < 24; i++)
        list[i] = g_geClearTemplate[i];

    /* Destination framebuffer: low 24 bits of the address, then stride plus
     * the high nibble of the address. */
    list[0] = GE_CMD(SCE_GE_CMD_FBP, (u32)fbAddr);
    list[1] = GE_CMD(SCE_GE_CMD_FBW, ((((u32)fbAddr >> 24) & 0xF) << 16) | (u32)bufferWidth);
    list[2] = GE_CMD(SCE_GE_CMD_FPF, mode);
    /* Scissor and drawing region cover the whole (width x height) screen. */
    list[4] = GE_CMD(SCE_GE_CMD_SCISSOR2, ((u32)(height - 1) << 10) | (u32)(width - 1));
    list[6] = GE_CMD(SCE_GE_CMD_REGION2, ((u32)(height - 1) << 10) | (u32)(width - 1));
    /* Source texture: the picture being faded. */
    list[10] = GE_CMD(SCE_GE_CMD_TBP0, (u32)texAddr);
    list[11] = GE_CMD(SCE_GE_CMD_TBW0, ((((u32)texAddr >> 24) & 0xF) << 16) | (u32)bufferWidth);
    list[13] = GE_CMD(SCE_GE_CMD_TPF, mode);
    /* Vertex array address (high nibble in BASE, low 24 bits in VADR). */
    list[19] = GE_CMD(SCE_GE_CMD_BASE, (((u32)vtxAddr >> 24) & 0xF) << 16);
    list[20] = GE_CMD(SCE_GE_CMD_VADR, (u32)vtxAddr);

    for (i = 0; i < 8; i++) {
        s32 x1 = i * 64;
        s32 x2 = x1 + 64;
        vtx[0].u = (u16)x1;
        vtx[0].v = 0;
        vtx[0].color = (u32)color;
        vtx[0].x = (u16)x1;
        vtx[0].y = 0;
        vtx[0].z = 0;
        vtx[1].u = (u16)x2;
        vtx[1].v = (u16)height;
        vtx[1].color = (u32)color;
        vtx[1].x = (u16)x2;
        vtx[1].y = (u16)height;
        vtx[1].z = 0;
        vtx += 2;
    }

    sceKernelDcacheWritebackRange((void *)g_geClear.listBuf, 352);
    return sceGeListEnQueue((void *)g_geClear.listBuf, NULL, -1, NULL);
}

/*
 * 0x00002BCC
 *
 * Start a fade-to-black screen clear. The current picture is captured as a
 * texture and re-drawn into two scratch framebuffers at full intensity; the
 * VBLANK worker then lowers the intensity by fadeStep each frame, for up to
 * framesLeft frames. mode selects the pixel format (0..2 are 16bpp, 3 is
 * 32bpp), which sets how far past the visible framebuffer the two scratch
 * buffers sit.
 */
static s32 clearScreen(s32 mode, s32 bufferWidth, s32 framesLeft, s32 fadeStep)
{
    s32 edramAddr;
    s32 listId;

    edramAddr = sceGeEdramGetAddr();
    g_geClear.framesLeft = framesLeft;
    g_geClear.fadeStep = fadeStep;
    g_geClear.intensity = 255;
    g_geClear.mode = mode;
    g_geClear.bufferWidth = bufferWidth;
    g_geClear.bufIndex = 0;

    if (mode >= 0) {
        s32 frameSize = bufferWidth * 17; /* bytesPerPixel * 272, factored */

        if (mode < 3) {
            /* 16bpp: one and two frames past the visible buffer. */
            g_geClear.fb[0] = edramAddr + (frameSize << 5);
            g_geClear.fb[1] = edramAddr + (frameSize << 6);
        } else if (mode == 3) {
            /* 32bpp: twice the stride. */
            g_geClear.fb[0] = edramAddr + (frameSize << 6);
            g_geClear.fb[1] = edramAddr + (frameSize << 7);
        }
    }

    g_geClear.listBuf = edramAddr + bufferWidth * 3264;

    listId = geBuildClearList(sceGeEdramGetAddr(), g_geClear.fb[0],
                              bufferWidth, mode, 480, 272, 0x00FFFFFF);
    sceGeListSync(listId, 0);
    /* Retail passes the first list id back in as the second build's texAddr
     * argument (not the EDRAM base); reproduced verbatim. */
    listId = geBuildClearList(listId, g_geClear.fb[1],
                              bufferWidth, mode, 480, 272, 0x00FFFFFF);
    sceGeListSync(listId, 0);
    return SCE_ERROR_OK;
}

/*
 * 0x00002D08
 *
 * Advance the start-up clear/fade by one frame. The picture is shown for the
 * requested number of frames, then faded to black by stepping the intensity
 * down by fadeStep each VBLANK. Each call flips the double-buffered scratch
 * framebuffer, shows the one just filled, and rebuilds the clear list (a grey
 * sprite whose colour is the current intensity) into the other. Returns a
 * non-zero value once the intensity reaches zero and the fade is complete.
 */
static s32 geClearStep(void)
{
    s32 edram;
    s32 idx;
    s32 color;

    if (g_geClear.intensity == 0)
        return 1;

    idx = g_geClear.bufIndex;
    sceDisplaySetFrameBuf((void *)g_geClear.fb[idx], g_geClear.bufferWidth,
                          g_geClear.mode, 0);
    g_geClear.bufIndex = idx ^ 1;
    edram = sceGeEdramGetAddr();

    if (g_geClear.framesLeft > 0) {
        g_geClear.framesLeft--;
    } else {
        s32 level = g_geClear.intensity - g_geClear.fadeStep;
        g_geClear.intensity = (level >= 0) ? level : 0;
    }

    color = (g_geClear.intensity << 16) | (g_geClear.intensity << 8)
            | g_geClear.intensity;
    sceGeDrawSync(1);
    geBuildClearList(edram, g_geClear.fb[idx ^ 1], g_geClear.bufferWidth,
                     g_geClear.mode, 480, 272, color);
    return 0;
}

/*
 * 0x00002FE0
 *
 * Flush the GE and submit the fixed "reset" list, so the GE is left in a clean
 * state after a screen-clear fade and before another program takes the display.
 */
static s32 geFinalize(void)
{
    u32 *list = (u32 *)g_geClear.listBuf;
    s32 i;

    sceGeDrawSync(0);
    for (i = 0; i < 20; i++)
        list[i] = g_geFinalizeTemplate[i];
    sceKernelDcacheWritebackRange((void *)g_geClear.listBuf, 80);
    sceGeListEnQueue((void *)g_geClear.listBuf, NULL, -1, NULL);
    sceGeDrawSync(0);
    return SCE_ERROR_OK;
}

/*
 * 0x00000B08
 *
 * Boot init callback. If a clear/fade is still running, ask it to stop, wait
 * for it to finish and flush the GE. Then, unless this is a game eboot being
 * launched (apitype 0x110..0x119, which keeps its framebuffer), wipe the whole
 * of EDRAM so the next program starts from a clean display memory.
 */
static s32 displayInitCallback(void *data, s32 arg, void *opt)
{
    s32 apitype;
    s32 hwSize;

    (void)data;
    (void)arg;
    (void)opt;

    if (g_display.initState != 0) {
        g_display.endRequested = 1;
        while (g_display.initState == 1)
            sceDisplayWaitVblankStart();
        geFinalize();
    }

    apitype = sceKernelInitApitype();
    if ((u32)(apitype - 0x110) < 10)
        return SCE_ERROR_OK;

    sceDisplay_driver_3E17FE8D(2, 0, 0, 3, 1);
    sceDisplayWaitVblankStart();
    sceGeEdramSetAddrTranslation(1024);
    hwSize = sceGeEdramGetHwSize();
    sceGeEdramSetSize(hwSize);
    sceKernelMemset32((void *)sceGeEdramGetAddr(), 0, hwSize);
    sceKernelDcacheWritebackAll();
    sceGeEdramSetSize(0x200000);
    return SCE_ERROR_OK;
}

/*
 * 0x000012A8
 *
 * Push a brightness level (0..100) to the backlight PWM. The duty is level/4
 * (0..25), floored to 1 for any non-zero level, and inverted against 25 on
 * panels whose PWM is active-low. The on/off transition is derived from the
 * previously programmed level so the PWM channel is only started or stopped
 * when the backlight actually turns on or off.
 */
static s32 applyBacklightPwm(s32 level)
{
    s32 duty;
    s32 wasOn;

    duty = level / 4;
    if (duty == 0 && level != 0)
        duty = 1;
    if (g_display.hasPwmInfo != 0)
        duty = 25 - duty;
    duty &= 0xFFFF;

    wasOn = g_display.lastBrightness;
    g_display.lastBrightness = level;

    if (wasOn == 0 && level != 0) {
        scePwm_driver_94552DD4(0, g_display.pwmFreq, 25, duty);
        g_display.pwmState = 2;
    } else if (wasOn != 0 && level == 0) {
        scePwm_driver_B99A9B50(1);
        g_display.pwmState = 0;
        scePwm_driver_B99A9B50(0);
    } else {
        scePwm_driver_14FB5CD9(0, 25, duty, duty);
    }
    return SCE_ERROR_OK;
}

/*
 * 0x00000AD0
 *
 * Tear the driver down: drop the system-event handler and the VBLANK display
 * sub-interrupt, then release the VBLANK interrupt subsystem.
 */
s32 sceDisplayEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_displaySysEvent);
    sceKernelReleaseSubIntrHandler(SCE_VBLANK_INT, 0x12);
    teardownVblank();
    return SCE_ERROR_OK;
}

/*
 * 0x000026A0
 *
 * Release everything vblankSetup() installed: stop the frame-sync APB timer,
 * release the VBLANK and display interrupt handlers, and free the event flag
 * and per-thread KTLS slice used by the WaitVblank* calls.
 */
static s32 teardownVblank(void)
{
    sceSysregApbTimerClkDisable(1);
    sceKernelReleaseIntrHandler(SCE_VBLANK_INT);
    sceKernelReleaseIntrHandler(50); /* display controller / pseudo-VSYNC field */
    sceKernelDeleteEventFlag(g_vblank.eventFlagId);
    sceKernelFreeKTLS(g_vblank.ktlsId);
    return SCE_ERROR_OK;
}

/*
 * 0x00002018
 *
 * Re-initialise frame-sync APB timer 1. Each configuration register is written
 * while its busy bit in the status word (+0x20) is clear: stop the timer, zero
 * the counters, load the free-running reload (-1) and the compare registers,
 * then latch the running configuration (0x00020201) and re-enable the clock.
 */
static void resetApbTimer1(void)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();

    sceSysregApbTimerClkDisable(1);
    sceSysregApbTimerClkSelect(1, 4);
    sceSysregApbTimerClkEnable(1);

    while (HW(DISPLAY_SYNC_STATUS) & 0x4)
        ;
    HW(DISPLAY_SYNC_TIMER) = 0;
    while (HW(DISPLAY_SYNC_STATUS) & 0x4)
        ;
    while (HW(DISPLAY_SYNC_STATUS) & 0x2)
        ;
    HW(DISPLAY_SYNC_HCOUNT) = 0;
    while (HW(DISPLAY_SYNC_STATUS) & 0x8)
        ;
    HW(DISPLAY_SYNC_TIMER + 0x0C) = -1;
    while (HW(DISPLAY_SYNC_STATUS) & 0x10)
        ;
    HW(DISPLAY_SYNC_TIMER + 0x10) = 0;
    while (HW(DISPLAY_SYNC_STATUS) & 0x20)
        ;
    HW(DISPLAY_SYNC_TIMER + 0x14) = 0;
    while (HW(DISPLAY_SYNC_STATUS) & 0x3A)
        ;
    HW(DISPLAY_SYNC_TIMER) = 0x00020201;
    while (HW(DISPLAY_SYNC_STATUS) & 0x4)
        ;

    sceSysregApbTimerClkDisable(1);
    sceSysregApbTimerClkSelect(1, 7);
    sceSysregApbTimerClkEnable(1);
    HW(DISPLAY_SYNC_TIMER + 0x24) = 1;

    sceKernelCpuResumeIntrWithSync(oldIntr);
}

/*
 * 0x00001EA4
 *
 * Restart the frame-sync clock. When resuming only, just re-enable the VBLANK
 * interrupt. Otherwise toggle the SYSREG display reset, reprogram APB timer 1
 * and spin until the free-running clock counter advances so callers return in
 * step with the scan-out.
 */
static s32 frameClockReset(s32 resumeOnly)
{
    s32 clock;

    if (resumeOnly != 0) {
        sceKernelEnableIntr(SCE_VBLANK_INT);
        return SCE_ERROR_OK;
    }

    sceSysreg_driver_4841B2D2(1);
    resetApbTimer1();
    clock = HW(DISPLAY_SYNC_CLOCK);
    while (HW(DISPLAY_SYNC_CLOCK) == clock)
        ;
    return SCE_ERROR_OK;
}

/*
 * 0x00002718
 *
 * Read the panel scan-out timings from the LCD controller and cache them in the
 * VBLANK block: the hsync start, vsync height, free-running frame clock and the
 * hcount-per-frame the WaitVblank and hcount maths rely on.
 */
static s32 readLcdcTimings(void)
{
    s32 oldIntr;
    s32 hSyncStart;
    s32 vSyncHeight;
    s32 frameClock;
    s32 hcountPerFrame;

    oldIntr = sceKernelCpuSuspendIntr();
    sceLcdc_driver_2D80BB2E(&hSyncStart, &vSyncHeight, 0, &frameClock, &hcountPerFrame);
    g_vblank.frameClock = frameClock;
    g_vblank.hSyncStart = hSyncStart;
    g_vblank.vSyncHeight = vSyncHeight;
    g_vblank.hcountPerFrame = hcountPerFrame;
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_OK;
}

/*
 * 0x000026F0
 *
 * Park the frame-sync clock for suspend: stop APB timer 1 and mask the VBLANK
 * interrupt. frameClockReset() undoes this on resume.
 */
static s32 suspendFrameClock(void)
{
    sceSysregApbTimerClkDisable(1);
    sceKernelDisableIntr(SCE_VBLANK_INT);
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

/*
 * 0x00001418
 *
 * Validate (mode, width, height), map it to an LCD controller index and queue
 * the switch. mode 0 re-applies the current panel mode (and, in user context,
 * is only accepted for a recognised stored mode id); a non-zero mode names a
 * specific panel config and, in user context, requires the SM1 operations table
 * to be present. Width must be a multiple of 8. The change is handed to the
 * VBLANK worker through newModeIndex/pendingMode and this call spins on
 * WaitVblankStart until the worker reports it live.
 */
s32 sceDisplaySetMode(s32 mode, s32 width, s32 height)
{
    s32 oldK1 = pspShiftK1();
    s32 modeIndex;
    s32 effMode = mode;
    s32 ret;
    s32 oldIntr;
    s32 curIdx;

    if (mode == 0) {
        if (pspK1IsUserMode()) {
            s32 cur = g_display.mode;
            if (cur == 0x6D1 || cur == 0x7D1 || cur == 722 || cur == 978) {
                effMode = cur;
                modeIndex = 1;
            } else if (cur == 738) {
                effMode = 738;
                modeIndex = 12;
            } else {
                modeIndex = 0;
                effMode = 0;
            }
            if (modeIndex != 0) {
                /* Recognised stored mode: pre-validate against the base index. */
                ret = sceLcdc_driver_BAF165CE(0, width, height, 0);
                if (ret < 0) {
                    pspSetK1(oldK1);
                    return ret;
                }
                if ((width & 7) != 0) {
                    pspSetK1(oldK1);
                    return SCE_ERROR_INVALID_SIZE;
                }
            }
        } else {
            modeIndex = 0;
            effMode = 0;
        }
    } else {
        if (pspK1IsUserMode() && g_display.sm1Operations == NULL) {
            pspSetK1(oldK1);
            return SCE_ERROR_INVALID_MODE;
        }
        switch (mode) {
        case 210:
        case 722:
            modeIndex = 1;
            break;
        case 26:
            modeIndex = 2;
            break;
        case 96:
            modeIndex = 3;
            break;
        case 224:
            modeIndex = 11;
            break;
        default:
            pspSetK1(oldK1);
            return SCE_ERROR_INVALID_MODE;
        }
    }

    ret = sceLcdc_driver_BAF165CE(modeIndex, width, height, 0);
    if (ret < 0) {
        pspSetK1(oldK1);
        return ret;
    }
    if ((width & 7) != 0) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_SIZE;
    }

    oldIntr = sceKernelCpuSuspendIntr();
    if (!pspK1IsUserMode()) {
        g_display.modeChangeFlags |= 2;
    } else {
        if ((g_display.modeChangeFlags & 2) != 0) {
            sceKernelCpuResumeIntr(oldIntr);
            pspSetK1(oldK1);
            return SCE_ERROR_OK;
        }
        g_display.modeChangeFlags |= 1;
    }
    sceKernelCpuResumeIntr(oldIntr);

    if (g_display.curModeIndex != modeIndex && g_display.sm1Operations != NULL) {
        s32 (*op)(s32) = *(s32 (**)(s32))((u8 *)g_display.sm1Operations + 0x24);
        op(1);
    }

    oldIntr = sceKernelCpuSuspendIntr();
    curIdx = g_display.curModeIndex;
    g_display.width = width;
    g_display.height = height;
    g_display.modePayload = effMode;
    if (curIdx == modeIndex) {
        readLcdcTimings();
    } else {
        g_display.newModeIndex = modeIndex;
        if (curIdx == 0 && modeIndex == 11) {
            g_display.pendingMode = 1;
        } else {
            g_display.fbCmd[2].flags = 1;
            if (curIdx == 11 && modeIndex == 0)
                g_display.pendingMode = 1;
            else
                g_display.pendingMode = 10;
        }
    }

    do {
        sceKernelCpuResumeIntr(oldIntr);
        sceDisplayWaitVblankStart();
        oldIntr = sceKernelCpuSuspendIntr();
    } while (g_display.curModeIndex != modeIndex);

    if (!pspK1IsUserMode()) {
        g_display.modeChangeFlags &= ~2;
    } else {
        g_display.mode = effMode;
        g_display.modeChangeFlags &= ~1;
    }
    sceKernelCpuResumeIntr(oldIntr);
    pspSetK1(oldK1);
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

/*
 * 0x00001814
 *
 * The framebuffer command engine behind sceDisplaySetFrameBuf(). It validates
 * the requested framebuffer address, stride and pixel format, then records the
 * request in one of the four deferred command slots. With sync != 0 the change
 * is queued (flag bit 1) for the VBLANK worker to apply; with sync == 0 the new
 * address is handed to DMACPLUS immediately, but only when it keeps the pixel
 * format and stride already programmed into that slot.
 *
 * (The retail build passes the fifth argument in $t0; uOFW uses the ordinary
 * calling convention, so both this function and its caller agree on the stack.)
 */
s32 sceDisplay_driver_3E17FE8D(s32 slot, s32 topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync)
{
    s32 oldK1;
    s32 oldIntr;
    SceDisplayFbCmd *cmd;

    if ((u32)slot >= 4)
        return SCE_ERROR_INVALID_INDEX;
    if ((u32)sync >= 2)
        return SCE_ERROR_INVALID_MODE;

    if (topAddr != 0) {
        u32 addr = (u32)topAddr;
        s32 valid;

        if ((addr & 0xF) != 0)
            return SCE_ERROR_INVALID_POINTER;
        /* The framebuffer must live in an addressable VRAM/RAM window. */
        if (((addr >> 23) & 0x3F) == 8 && ((53 >> ((addr >> 29) & 7)) & 1))
            valid = 1;
        else
            valid = (0x220202 >> ((addr >> 27) & 0x1F)) & 1;
        if (!valid)
            return SCE_ERROR_INVALID_POINTER;
        if ((bufferWidth & 0x3F) != 0 || bufferWidth == 0)
            return SCE_ERROR_INVALID_SIZE;
    } else if ((bufferWidth & 0x3F) != 0) {
        return SCE_ERROR_INVALID_SIZE;
    }

    if ((u32)pixelFormat >= 4)
        return SCE_ERROR_INVALID_FORMAT;

    oldK1 = pspShiftK1();
    oldIntr = sceKernelCpuSuspendIntr();
    cmd = &g_display.fbCmd[slot];

    if (sync != 0) {
        cmd->newFrameBuf = (void *)topAddr;
        if (cmd->bufferWidth != bufferWidth || cmd->type != pixelFormat)
            cmd->flags |= 2;
        else
            cmd->flags |= 1;
        cmd->type = pixelFormat;
        cmd->bufferWidth = bufferWidth;
    } else {
        if (cmd->type != pixelFormat || cmd->bufferWidth != bufferWidth) {
            sceKernelCpuResumeIntr(oldIntr);
            pspSetK1(oldK1);
            return SCE_ERROR_INVALID_MODE;
        }
        cmd->curFrameBuf = (void *)topAddr;
        if ((cmd->flags & 2) == 0) {
            cmd->newFrameBuf = (void *)topAddr;
            if (g_display.apitype == slot)
                sceDmacplus_driver_A3AA8D00(topAddr);
        }
    }

    sceKernelCpuResumeIntr(oldIntr);
    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/*
 * 0x00001A24
 *
 * The query engine behind sceDisplayGetFrameBuf(). It reports the framebuffer
 * address, stride and pixel format recorded in a command slot. With sync == 1
 * and a change pending it returns the queued (new) address; otherwise it
 * returns the address currently scanned out, except for homebrew callers which
 * always see the queued address.
 */
s32 sceDisplay_driver_F338AAE0(s32 slot, void **pTopAddr, s32 *pBufferWidth, s32 *pPixelFormat, s32 sync)
{
    s32 oldK1;
    s32 oldIntr;
    SceDisplayFbCmd *cmd;

    if ((u32)slot >= 4)
        return SCE_ERROR_INVALID_INDEX;

    oldK1 = pspShiftK1();
    if (!pspK1PtrOk(pTopAddr) || !pspK1PtrOk(pBufferWidth) || !pspK1PtrOk(pPixelFormat)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }
    if (pTopAddr == NULL) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_POINTER;
    }

    oldIntr = sceKernelCpuSuspendIntr();
    cmd = &g_display.fbCmd[slot];

    if (sync == 1 && cmd->flags != 0) {
        *pTopAddr = cmd->newFrameBuf;
    } else {
        *pTopAddr = cmd->curFrameBuf;
        if (g_display.isHomebrew)
            *pTopAddr = cmd->newFrameBuf;
    }
    if (pBufferWidth != NULL)
        *pBufferWidth = cmd->bufferWidth;
    if (pPixelFormat != NULL)
        *pPixelFormat = cmd->type;

    sceKernelCpuResumeIntr(oldIntr);
    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/* 0x00001E08 */
s32 sceDisplaySetFrameBuf(void *topAddr, s32 bufferWidth, s32 pixelFormat, s32 sync)
{
    return sceDisplay_driver_3E17FE8D(2, (s32)topAddr, bufferWidth, pixelFormat, sync);
}

/* 0x00001B94 */
s32 sceDisplayGetFrameBuf(void **topAddr, s32 *bufferWidth, s32 *pixelFormat, s32 sync)
{
    return sceDisplay_driver_F338AAE0(2, topAddr, bufferWidth, pixelFormat, sync);
}

/* ------------------------------------------------------------------------- */
/* Brightness / backlight                                                    */
/* ------------------------------------------------------------------------- */

/*
 * 0x000012A8
 *
 * Push a brightness level (0..100) to the PWM backlight channel. The level is
 * scaled to a 0..25 duty step; on panels that report PWM info the duty is
 * inverted. A transition to or from zero starts or stops the PWM channel,
 * otherwise only the duty cycle is refreshed. (The scePwm_driver argument
 * layout is inferred from the retail register usage.)
 */
static void setBrightnessInternal(s32 level)
{
    s32 duty;
    s32 prevLevel;

    duty = level / 4;
    if (duty == 0 && level != 0)
        duty = 1;
    if (g_display.hasPwmInfo)
        duty = 25 - duty;
    duty &= 0xFFFF;

    prevLevel = g_display.lastBrightness;
    g_display.lastBrightness = level;

    if (prevLevel == 0 && level != 0) {
        scePwm_driver_94552DD4(0, g_display.pwmFreq, 25, duty);
        g_display.pwmState = 2;
    } else if (prevLevel != 0 && level == 0) {
        g_display.pwmState = 0;
        scePwm_driver_B99A9B50(1);
        scePwm_driver_B99A9B50(0);
    } else {
        scePwm_driver_14FB5CD9(0, 1, duty, duty);
    }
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
        setBrightnessInternal(level);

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

/*
 * 0x00002468
 *
 * Sample the frame-sync counters and return how far the scan-out is into the
 * current frame, expressed in LCD horizontal-line units. The two hardware
 * counters are read with a debounce (re-read until two successive reads agree)
 * so a value that updates mid-read is never used; the read is bracketed by an
 * interrupt-disabled window. The raw difference is masked to 27 bits and
 * biased by 4, then, once the VBLANK book-keeping has been set up, folded back
 * into a single frame and (in pseudo-VSYNC mode) into a single field.
 */
static s32 readFrameClock(void)
{
    s32 oldIntr;
    s32 hcount;
    s32 clock;
    s32 clk;
    s32 hcountPerFrame;
    s32 i;

    oldIntr = sceKernelCpuSuspendIntr();
    for (i = 1; i < 4; i++) {
        clock = HW(DISPLAY_SYNC_CLOCK);
        hcount = HW(DISPLAY_SYNC_HCOUNT);
        if (HW(DISPLAY_SYNC_HCOUNT) != hcount)
            continue;
        if (clock != HW(DISPLAY_SYNC_CLOCK))
            continue;
        break;
    }
    if (i >= 4) {
        sceKernelCpuResumeIntr(oldIntr);
        return SCE_ERROR_KERNEL_ERROR;
    }
    sceKernelCpuResumeIntr(oldIntr);

    clk = (((hcount - clock) - 1) & 0x07FFFFFF) + 4;
    hcountPerFrame = g_vblank.hcountPerFrame;
    if (g_vblank.isSetup) {
        if (clk >= hcountPerFrame)
            clk -= hcountPerFrame;
        if (g_vblank.pseudoVsyncMode > 0) {
            s32 halfFrame = hcountPerFrame / 2;

            if (clk > halfFrame)
                clk = clk - halfFrame - 1;
        }
    }
    return clk;
}

/* 0x0000229C */
int sceDisplayAdjustAccumulatedHcount(int hcount)
{
    s32 oldIntr;
    s32 cur;
    s32 i;

    if (hcount < 0)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    for (i = 1; i < 4; i++) {
        cur = HW(DISPLAY_SYNC_HCOUNT);
        if (HW(DISPLAY_SYNC_HCOUNT) == cur)
            break;
    }
    if (i >= 4) {
        sceKernelCpuResumeIntr(oldIntr);
        return SCE_ERROR_KERNEL_ERROR;
    }

    g_vblank.accHcountHigh = hcount;
    g_vblank.hcountAdjust = hcount - cur;
    g_vblank.accHcountLow = cur;
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_OK;
}

/* 0x00002338 */
int sceDisplayGetAccumulatedHcount(void)
{
    s32 oldIntr;
    s32 hcount;
    s32 rel;
    s32 hcountPerFrame;
    s32 result;
    s32 i;

    oldIntr = sceKernelCpuSuspendIntr();
    for (i = 1; i < 4; i++) {
        hcount = HW(DISPLAY_SYNC_HCOUNT);
        if (HW(DISPLAY_SYNC_HCOUNT) == hcount)
            break;
    }
    if (i >= 4) {
        sceKernelCpuResumeIntr(oldIntr);
        return SCE_ERROR_KERNEL_ERROR;
    }

    if (g_vblank.frameRateValid == 0) {
        result = hcount + g_vblank.hcountAdjust;
        sceKernelCpuResumeIntr(oldIntr);
        return result & 0x7FFFFFFF;
    }

    hcountPerFrame = g_vblank.hcountPerFrame;
    rel = hcount - g_vblank.accHcountLow;
    if (rel >= hcountPerFrame) {
        s32 frames = (rel >= hcountPerFrame * 2) ? (rel / hcountPerFrame) : 1;
        s32 wholeHcount = frames * hcountPerFrame;

        g_vblank.accHcountLow += wholeHcount;
        g_vblank.accHcountHigh += frames * 286;
        rel -= wholeHcount;
    }
    result = g_vblank.accHcountHigh + rel * 286 / hcountPerFrame;
    sceKernelCpuResumeIntr(oldIntr);
    return result & 0x7FFFFFFF;
}

/* 0x00002554 */
int sceDisplayGetCurrentHcount(void)
{
    s32 hcount = readFrameClock();

    if (g_vblank.frameRateValid == 0)
        return hcount;

    return hcount * 286 / g_vblank.hcountPerFrame;
}

/* 0x00002788 */
s32 sceDisplayGetVcount(void)
{
    return g_vblank.vblankCount & 0x7FFFFFFF;
}

/* 0x00002798 */
int sceDisplayIsVblank(void)
{
    return sceDisplayGetCurrentHcount() < 14;
}

/* 0x000027B8 */
s32 sceDisplayGetVblankRest(void)
{
    s32 rest = 14 - sceDisplayGetCurrentHcount();

    return (rest < -1) ? -1 : rest;
}

/* 0x000027E4 - sceDisplay_driver_8475E040: lines left before the HSYNC window. */
s32 sceDisplay_driver_8475E040(void)
{
    s32 rest = g_vblank.hSyncStart - readFrameClock();

    return (rest < -1) ? -1 : rest;
}

/* 0x0000281C */
s32 sceDisplayIsVsync(void)
{
    s32 clk = readFrameClock();

    if (clk < g_vblank.hSyncStart)
        return 0;

    return clk < g_vblank.hSyncStart + g_vblank.vSyncHeight;
}

/*
 * 0x00002150
 *
 * Block the caller until at least `count` VBLANKs have elapsed by waiting on
 * the VBLANK event flag. The per-thread KTLS slice keeps a small stack of the
 * VBLANK counts seen at each nesting level so a wait started from inside a
 * VBLANK callback still measures its interval from the right starting point.
 */
static s32 waitVblankStartCore(s32 count, s32 allowCallback)
{
    s32 oldK1;
    s32 *ktls;
    s32 level;
    s32 startCount;
    s32 lastCount;
    u32 bits;
    s32 ret;

    if (count <= 0)
        return SCE_ERROR_INVALID_VALUE;

    oldK1 = pspShiftK1();
    if (sceKernelIsIntrContext()) {
        pspSetK1(oldK1);
        return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT;
    }
    ktls = sceKernelGetKTLS(g_vblank.ktlsId);
    if (ktls == NULL) {
        pspSetK1(oldK1);
        return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT;
    }

    lastCount = g_vblank.vblankCount & 0x7FFFFFFF;
    level = ktls[0];
    startCount = ktls[level + 1];
    ktls[0] = level + 1;
    if (level + 1 < 7)
        ktls[level + 2] = startCount;

    for (;;) {
        if (allowCallback)
            ret = sceKernelWaitEventFlagCB(g_vblank.eventFlagId, 0xFFFFFFFF, SCE_KERNEL_EW_OR, &bits, NULL);
        else
            ret = sceKernelWaitEventFlag(g_vblank.eventFlagId, 0xFFFFFFFF, SCE_KERNEL_EW_OR, &bits, NULL);
        if (ret < 0)
            break;
        lastCount = (s32)(bits & 0x7FFFFFFF);
        if (((u32)(lastCount - startCount) & 0x7FFFFFFF) >= (u32)count)
            break;
    }

    level = ktls[0];
    ktls[level] = lastCount;
    ktls[0] = level - 1;

    pspSetK1(oldK1);
    return (ret < 0) ? ret : SCE_ERROR_OK;
}

/*
 * 0x00002A74
 *
 * Wait for the next VBLANK. If the scan-out is already inside the VBLANK
 * window this returns immediately after recording the current count; otherwise
 * it defers to waitVblankStartCore() for a single VBLANK.
 */
static s32 waitVblankCore(s32 allowCallback)
{
    s32 oldK1;
    s32 result;

    oldK1 = pspShiftK1();
    if (sceDisplayGetCurrentHcount() >= 14) {
        result = waitVblankStartCore(1, allowCallback);
    } else {
        s32 *ktls = sceKernelGetKTLS(g_vblank.ktlsId);

        result = 1;
        if (ktls != NULL) {
            s32 level = ktls[0];

            if (level < 7)
                ktls[level + 1] = g_vblank.vblankCount & 0x7FFFFFFF;
        }
    }
    pspSetK1(oldK1);
    return result;
}

/* 0x00002860 */
s32 sceDisplayWaitVblank(void)
{
    return waitVblankCore(0);
}

/* 0x0000287C */
s32 sceDisplayWaitVblankCB(void)
{
    return waitVblankCore(1);
}

/* 0x00002898 */
int sceDisplayWaitVblankStart(void)
{
    return waitVblankStartCore(1, 0);
}

/* 0x000028B8 */
s32 sceDisplayWaitVblankStartCB(void)
{
    return waitVblankStartCore(1, 1);
}

/* 0x000028D8 - sceDisplay_driver_A70066A1 */
s32 sceDisplayWaitVblankStartMulti(s32 count)
{
    return waitVblankStartCore(count, 0);
}

/* 0x000028F4 - sceDisplay_driver_113958AE */
s32 sceDisplayWaitVblankStartMultiCB(s32 count)
{
    return waitVblankStartCore(count, 1);
}

/* 0x00002910 - sceDisplay_driver_CE8A328E: scan-out position in 286-line units. */
int sceDisplay_driver_CE8A328E(void)
{
    s32 clk = readFrameClock();

    if (g_vblank.hcountPerFrame == 286)
        return clk;

    return clk * 286 / g_vblank.hcountPerFrame;
}

/*
 * 0x00002B14
 *
 * Arm or disarm APB timer 2, which drives the pseudo-VSYNC field interrupt
 * used when the panel exposes no real VSYNC. A negative mode tears the timer
 * down; otherwise the timer is clocked, loaded and its interrupt enabled.
 */
static s32 setPseudoVsyncAlarm(s32 mode)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();

    if (mode >= 0) {
        sceSysregApbTimerClkDisable(2);
        sceSysregApbTimerClkSelect(2, 4);
        sceSysregApbTimerClkEnable(2);
        HW(DISPLAY_PSEUDO_TIMER + 0x00) = 2212;
        HW(DISPLAY_PSEUDO_TIMER + 0x1C) = 1;
        HW(DISPLAY_PSEUDO_TIMER + 0x04) = 0;
        HW(DISPLAY_PSEUDO_TIMER + 0x10) = mode;
        HW(DISPLAY_PSEUDO_TIMER + 0x24) = 1;
        sceKernelEnableIntr(50);
    } else {
        HW(DISPLAY_PSEUDO_TIMER + 0x00) = 0;
        HW(DISPLAY_PSEUDO_TIMER + 0x1C) = 1;
        sceKernelDisableIntr(50);
        sceSysregApbTimerClkDisable(2);
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_OK;
}

/* 0x0000295C */
s32 sceDisplaySetPseudoVsync(s32 mode)
{
    g_vblank.pseudoVsyncMode = mode;
    if (g_vblank.isSetup)
        setPseudoVsyncAlarm(mode);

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
