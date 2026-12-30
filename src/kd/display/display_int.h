/* Copyright (C) The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * uofw/src/kd/display/display_int.h
 *
 * Module-internal definitions for the display driver: the driver context,
 * the VBLANK book-keeping block, prototypes for the non-exported helpers and
 * declarations for the hardware-driver imports that do not yet have a uOFW
 * header (PWM, LCDC, DMACPLUS and the NID-only SYSREG entry points).
 */

#ifndef DISPLAY_INT_H
#define DISPLAY_INT_H

#include <common_imp.h>

/*
 * A single deferred framebuffer/display command. The user-visible setters queue
 * their request into one of these slots; the VBLANK worker later applies the
 * pending slot to the hardware. 20 bytes, four of them live at the top of the
 * driver context.
 */
typedef struct {
    /** Bit 1 marks the slot as holding a change still to be applied. */
    u32 flags; // 0
    /** Framebuffer address requested by the setter. */
    void *newFrameBuf; // 4
    /** Framebuffer address currently programmed into the hardware. */
    void *curFrameBuf; // 8
    /** Requested buffer width / line stride (in pixels). */
    s32 bufferWidth; // 12
    /** Requested command/pixel-format type (initialised to 3). */
    s32 type; // 16
} SceDisplayFbCmd;

/*
 * The display driver context. A single static instance, memset at init time.
 * Offsets that the reversed code touches directly are named; the remaining
 * ranges are kept as reserved padding so the structure keeps its retail size
 * (296 bytes) and field layout.
 */
typedef struct {
    SceDisplayFbCmd fbCmd[4]; // 0x00
    /* Shadow of the last framebuffer-programming request handed to the
     * hardware by programFrameBufToHw(). */
    s32 progWidth; // 0x50
    s32 progHeight; // 0x54
    s32 progSync; // 0x58
    s32 progPixelFormat; // 0x5C
    s32 initState; // 0x60
    s8 apitype; // 0x64 application/foreground level (foreground when == 2)
    s8 isHomebrew; // 0x65
    s8 enable; // 0x66
    s8 enableResume; // 0x67
    s8 onState; // 0x68
    s8 model; // 0x69
    s8 reserved0x6A; // 0x6A
    s8 pwmState; // 0x6B
    s8 hasPwmInfo; // 0x6C
    s8 reserved0x6D; // 0x6D
    s16 pwmFreq; // 0x6E
    u8 backlightSel; // 0x70
    u8 brightnessTable[101]; // 0x71 one entry per brightness level (sceDisplaySetBacklightSel)
    u8 reserved0xD6[2]; // 0xD6
    s32 brightness; // 0xD8
    s32 lastBrightness; // 0xDC
    s32 curModeIndex; // 0xE0
    s32 newModeIndex; // 0xE4
    s32 mode; // 0xE8
    s32 modePayload; // 0xEC
    s32 width; // 0xF0
    s32 height; // 0xF4
    s32 holdMode; // 0xF8
    s32 resumeMode; // 0xFC
    s32 switchDelay; // 0x100
    s32 gpioPendingState; // 0x104
    s32 reserved0x108; // 0x108
    s32 brightnessInhibit; // 0x10C when != 0, setters do not push brightness to the hardware
    s32 pendingMode; // 0x110
    s32 modeChangeFlags; // 0x114
    s32 reserved0x118; // 0x118
    s32 endRequested; // 0x11C
    s32 unk120; // 0x120 returned verbatim by sceDisplay_driver_996881D2
    void *sm1Operations; // 0x124
} SceDisplay;

/*
 * VBLANK state: interrupt book-keeping, the accumulated horizontal counter and
 * the event flag used to wake WaitVblank* callers. 60 bytes.
 */
typedef struct {
    s32 enabledSubIntrs; // 0x00 bitmask of enabled VBLANK sub-interrupts
    s32 vblankCount; // 0x04 raised by the VBLANK sub-interrupt dispatcher
    s32 hcountAdjust; // 0x08
    s32 accHcountLow; // 0x0C
    s32 accHcountHigh; // 0x10
    s32 hSyncStart; // 0x14
    s32 vSyncHeight; // 0x18
    s32 hcountPerFrame; // 0x1C
    s32 frameClock; // 0x20
    s32 isSetup; // 0x24
    s32 pseudoVsyncMode; // 0x28
    s32 pseudoField; // 0x2C
    s32 frameRateValid; // 0x30
    SceUID ktlsId; // 0x34
    SceUID eventFlagId; // 0x38
} SceDisplayVblank;

/*
 * One textured sprite made of two vertices (top-left, bottom-right), in the
 * GE "texture u16 + colour 8888 + position u16" vertex format. Eight of these
 * tile the 480x272 screen in 64-pixel columns; clearScreen() draws them with a
 * colour that the VBLANK worker fades down to black. 16 bytes per vertex.
 */
typedef struct {
    u16 u; // 0x00 texture u coordinate
    u16 v; // 0x02 texture v coordinate
    u32 color; // 0x04
    u16 x; // 0x08 screen x
    u16 y; // 0x0A screen y
    u16 z; // 0x0C
    u16 reserved0x0E; // 0x0E
} SceDisplayClearVertex;

/*
 * Work area for the GE screen-clear/fade. clearScreen() fills it in, builds two
 * GE display lists (one per scratch framebuffer) into the EDRAM list buffer and
 * kicks them off; the VBLANK worker then steps the fade one frame at a time by
 * lowering intensity and re-drawing. 36 bytes, a single static instance.
 */
typedef struct {
    s32 mode; // 0x00 pixel-format / command mode
    s32 bufferWidth; // 0x04 line stride in pixels
    s32 framesLeft; // 0x08 remaining fade frames
    s32 fadeStep; // 0x0C intensity decrement per frame
    s32 intensity; // 0x10 current fade intensity (starts at 255)
    s32 bufIndex; // 0x14 which scratch framebuffer is next (0/1)
    s32 fb[2]; // 0x18 the two scratch framebuffers (EDRAM addresses)
    s32 listBuf; // 0x20 GE display-list buffer (EDRAM address)
} SceDisplayGeClear;

/* ----- Display-controller MMIO registers (accessed through HW()). ----- */

/*
 * Frame-sync counter block. Two free-running counters are sampled (with a
 * debounce read) to work out how far into the current frame the scan-out is.
 */
#define DISPLAY_SYNC_TIMER      0xBE740000
#define DISPLAY_SYNC_HCOUNT     0xBE740004
#define DISPLAY_SYNC_CLOCK      0xBE740008
/* +0x20 is the timer's busy/status word (polled bit-per-register while a
 * programming write drains); +0x24 latches the new configuration. */
#define DISPLAY_SYNC_STATUS     0xBE740020

/*
 * APB timer 2. Programmed as the pseudo-VSYNC source: it raises interrupt 50
 * once per simulated field when the LCD has no real VSYNC line.
 */
#define DISPLAY_PSEUDO_TIMER    0xBE780000

/* ----- Hardware-driver imports lacking a uOFW header. ----- */

/* scePwm_driver */
/* Reports the backlight PWM period/duty as adjacent 16-bit counts. */
s32 scePwm_driver_12CCFDDD(s32 timer, u16 *pPeriod, u16 *pDuty);
/* The scePwm_driver argument layout is inferred from the retail register usage. */
s32 scePwm_driver_14FB5CD9(s32 timer, s32 arg1, s32 arg2, s32 duty);
s32 scePwm_driver_94552DD4(s32 timer, s32 freq, s32 arg2, s32 duty);
s32 scePwm_driver_B99A9B50(s32 timer);

/* sceLcdc_driver. 2D80BB2E takes five register arguments in retail (the fifth
 * in $t0 under the internal ABI); uOFW passes it on the stack per the standard
 * ABI, an accepted calling-convention divergence. arg2 is always passed 0. */
s32 sceLcdc_driver_2D80BB2E(s32 *pHSyncStart, s32 *pVSyncHeight, s32 arg2, s32 *pFrameClock, s32 *pHcountPerFrame);
s32 sceLcdc_driver_9D4FB8B1(void);
/* Hands the LCD controller the new/old framebuffer addresses across a display
 * transition (both args observed in the VBLANK worker's pending-mode path). */
s32 sceLcdc_driver_C004BBE0(s32 newFrameBuf, s32 curFrameBuf);
s32 sceLcdc_driver_BAF165CE(s32 modeIndex, s32 width, s32 height, s32 arg3);
/* The LCDC/DMACPLUS framebuffer-program argument layouts are inferred from the
 * retail register usage in programFrameBufToHw(). */
s32 sceLcdc_driver_E9DBD35F(s32 topAddr, s32 width, s32 height, s32 pixelFormat);

/* sceDmacplus_driver */
/* arg0 is an optional output pointer (NULL when the caller does not want it);
 * module_reboot_before() passes 0, sceDisplayInit() passes a real buffer. */
s32 sceDmacplus_driver_33CD36DD(s32 *pOut0, s32 *pReg0, s32 *pReg1);
s32 sceDmacplus_driver_88ACB6F1(s32 width, s32 sync, s32 pixelFormat);
s32 sceDmacplus_driver_A3AA8D00(s32 arg0);
s32 sceDmacplus_driver_CCCF6069(s32 arg0);
s32 sceDmacplus_driver_E9B746F9(void);
s32 sceDmacplus_driver_ED849260(void);

/* sceSysreg_driver (NID-only exports). */
s32 sceSysreg_driver_4841B2D2(s32 arg0);
s32 sceSysreg_driver_4E5C86AA(s32 arg0);

/* sceSysreg APB-timer clock control (friendly names, no header yet). */
s32 sceSysregApbTimerClkEnable(s32 timer);
s32 sceSysregApbTimerClkSelect(s32 timer, s32 sel);
s32 sceSysregApbTimerClkDisable(s32 timer);

#endif /* DISPLAY_INT_H */
