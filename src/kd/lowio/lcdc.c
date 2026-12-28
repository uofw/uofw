/* Copyright (C) 2011, 2012, 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, LCD controller (0xBE140000). */

#include <common_imp.h>
#include <interruptman.h>
#include <lowio_sysreg.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <threadman_kernel.h>

#include "lowio_int.h"

typedef struct {
    s32 id;             /* 0x00 */
    f32 pixelClock;     /* 0x04 */
    u8 clk[2];          /* 0x08 */
    u8 syncDiff;        /* 0x0A */
    u8 flags;           /* 0x0B */
    u16 x[4];           /* 0x0C: front porch, sync, back porch, resolution */
    u16 y[4];           /* 0x14 */
} SceLcdcDispMode;

typedef struct {
    s32 id;             /* 0x0 */
    u16 unk4[6];        /* 0x4 */
} SceLcdcTvParam;

typedef struct {
    s32 ioEnabled;          /* 0x00 */
    s32 tachyon;            /* 0x04 */
    s32 unk8;               /* 0x08 */
    s32 scale;              /* 0x0C */
    s32 dispId;             /* 0x10 */
    s32 scaledXres;         /* 0x14 */
    s32 yres;               /* 0x18 */
    s32 unk1C;              /* 0x1C */
    vu32 *hw;               /* 0x20 */
    SceLcdcDispMode mode;   /* 0x24 */
    s32 unk40;              /* 0x40 */
    s32 unk44;              /* 0x44 */
    s32 unk48;              /* 0x48 */
    s32 unk4C;              /* 0x4C */
    s32 unk50;              /* 0x50 */
    s32 unk54;              /* 0x54 */
    s32 unk58;              /* 0x58 */
    s32 hwData[7];          /* 0x5C: registers 0xBE140180-0xBE140198 */
} SceLcdc;

s32 sceLcdc_driver_5DF2F52A(void);
s32 sceLcdc_driver_BAF165CE(s32 dispId, s32 xres, s32 yres, u32 format);

static s32 lcdcSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static s32 lcdcResetApbTimer(void);

/* 0xC2B4: id, pixel clock, clock ctrl, syncDiff, flags, x[], y[] */
static SceLcdcDispMode g_lcdcDispModes[13] = {
    { 0, 9000000.0f, { 0, 3 }, 0, 0, { 2, 41, 2, 480 }, { 10, 2, 2, 272 } },
    { 1, 27000000.0f, { 0, 1 }, 1, 0, { 16, 61, 61, 720 }, { 9, 6, 30, 480 } },
    { 2, 25175000.0f, { 1, 1 }, 1, 0, { 32, 96, 32, 640 }, { 10, 2, 33, 480 } },
    { 3, 27000000.0f, { 0, 1 }, 1, 0, { 61, 96, 61, 640 }, { 10, 2, 33, 480 } },
    { 4, 13500000.0f, { 0, 2 }, 1, 0, { 16, 61, 61, 720 }, { 5, 3, 14, 240 } },
    { 5, 13500000.0f, { 0, 2 }, 1, 0, { 16, 61, 61, 720 }, { 6, 3, 14, 240 } },
    { 6, 13500000.0f, { 0, 2 }, 1, 0, { 16, 61, 61, 720 }, { 3, 3, 14, 505 } },
    { 11, 9000000.0f, { 0, 3 }, 0, 0, { 3, 41, 2, 480 }, { 10, 2, 2, 272 } },
    { 12, 27000000.0f, { 0, 1 }, 1, 0, { 16, 61, 61, 720 }, { 10, 6, 30, 480 } },
    { 14, 9000000.0f, { 0, 2 }, 0, 0, { 10, 51, 4, 320 }, { 5, 5, 5, 180 } },
    { 15, 18000000.0f, { 1, 1 }, 0, 0, { 2, 41, 2, 480 }, { 10, 2, 2, 272 } },
    { 16, 18000000.0f, { 1, 1 }, 0, 0, { 3, 41, 2, 480 }, { 10, 2, 2, 272 } },
    { 17, 13500000.0f, { 2, 4 }, 1, 7, { 16, 61, 61, 720 }, { 10, 6, 30, 479 } }
};

/* 0xC420 */
static SceLcdcTvParam g_lcdcTvTable[8] = {
    { 1, { 698, 2812, 1408, 360, 3096, 1548 } },
    { 2, { 664, 2960, 1480, 342, 3256, 1628 } },
    { 3, { 628, 3124, 1564, 324, 3440, 1720 } },
    { 4, { 593, 3308, 1656, 306, 3640, 1820 } },
    { 5, { 698, 2812, 1408, 480, 2320, 1160 } },
    { 6, { 664, 2960, 1480, 456, 2444, 1220 } },
    { 7, { 628, 3124, 1564, 432, 2580, 1288 } },
    { 8, { 593, 3308, 1656, 408, 2732, 1364 } }
};

/* 0xC744 */
static SceSysEventHandler g_lcdcSysEvent = {
    sizeof(SceSysEventHandler), "SceLcdc", 0x00FFFF00, lcdcSysEventHandler, 0, 0, NULL, { 0 }
};

static SceLcdc g_lcdc;  /* 0xD94C */

static inline SceLcdcDispMode *lcdcFindDispMode(s32 dispId)
{
    s32 i;

    for (i = 0; i < 13; i++) {
        if (g_lcdcDispModes[i].id == dispId)
            return &g_lcdcDispModes[i];
    }
    return NULL;
}

/* The part of the register setup shared by lcdcHwResume and sceLcdc_driver_E9DBD35F. */
static inline void lcdcSetRegs(vu32 *hw)
{
    hw[1] = g_lcdc.mode.syncDiff;
    if (g_lcdc.tachyon > 0x7FFFFF) {
        if (!(HW(0xBE1401A0) & 1) && (g_lcdc.mode.flags & 1))
            lcdcResetApbTimer();
        HW(0xBE1401A0) = g_lcdc.mode.flags & ~1;
        HW(0xBE140180) = g_lcdc.hwData[0];
        HW(0xBE140184) = g_lcdc.hwData[1];
        HW(0xBE140188) = g_lcdc.hwData[2];
        HW(0xBE14018C) = g_lcdc.hwData[3];
        HW(0xBE140190) = g_lcdc.hwData[4];
        HW(0xBE140194) = g_lcdc.hwData[5];
        HW(0xBE140198) = g_lcdc.hwData[6];
    }
    hw[2] = g_lcdc.unk1C;
    hw[4] = g_lcdc.mode.x[1];
    hw[5] = g_lcdc.mode.x[2];
    hw[6] = g_lcdc.mode.x[0];
    hw[7] = g_lcdc.mode.x[3];
    hw[8] = g_lcdc.mode.y[1];
    hw[9] = g_lcdc.mode.y[2];
    hw[10] = g_lcdc.mode.y[0];
    hw[11] = g_lcdc.mode.y[3];
    hw[16] = g_lcdc.unk48;
    hw[17] = g_lcdc.unk44;
    hw[18] = g_lcdc.unk4C;
    hw[19] = g_lcdc.unk50;
    if (g_lcdc.tachyon > 0x7FFFFF)
        HW(0xBE1401A0) = g_lcdc.mode.flags;
}

/* Subroutine lcdcHwInit - Address 0x000075F0 */
static s32 lcdcHwInit(void)
{
    vu32 *hw;
    s32 clkWasSet;

    memset(&g_lcdc, 0, sizeof(g_lcdc));
    g_lcdc.ioEnabled = 1;
    clkWasSet = sysregLcdcClkEnable();
    sysregLcdcIoEnable();
    g_lcdc.tachyon = sceSysregGetTachyonVersion();
    hw = (vu32 *)0xBE140000;
    if (g_lcdc.tachyon <= 0x4FFFFF) {
        g_lcdc.scale = 1;
    } else if (g_lcdc.tachyon <= 0x7FFFFF) {
        g_lcdc.scale = 3;
        g_lcdc.unk8 = 1;
        g_lcdcDispModes[3].id = -1;
        g_lcdcDispModes[8].clk[1] = 1;
        HW(0xBE140070) = 1;
        g_lcdcDispModes[0].clk[1] = 1;
        g_lcdcDispModes[1].clk[0] = 1;
        g_lcdcDispModes[1].clk[1] = 1;
        g_lcdcDispModes[2].id = -1;
        g_lcdcDispModes[4].clk[0] = 1;
        g_lcdcDispModes[4].clk[1] = 1;
        g_lcdcDispModes[5].clk[0] = 1;
        g_lcdcDispModes[5].clk[1] = 1;
        g_lcdcDispModes[6].clk[0] = 1;
        g_lcdcDispModes[6].clk[1] = 1;
        g_lcdcDispModes[7].clk[1] = 1;
        g_lcdcDispModes[8].clk[0] = 1;
    } else {
        if (clkWasSet == 0) {
            HW(0xBE140000) = 0;
            HW(0xBE140200) = 1;
        }
        hw = (vu32 *)0xBE140100;
        g_lcdcDispModes[8].clk[1] = 2;
        g_lcdc.unk8 = 1;
        g_lcdcDispModes[3].id = -1;
        g_lcdcDispModes[6].clk[1] = 4;
        g_lcdc.scale = 1;
        g_lcdcDispModes[1].clk[0] = 2;
        g_lcdcDispModes[1].clk[1] = 2;
        g_lcdcDispModes[2].id = -1;
        g_lcdcDispModes[4].clk[0] = 2;
        g_lcdcDispModes[4].clk[1] = 4;
        g_lcdcDispModes[5].clk[0] = 2;
        g_lcdcDispModes[5].clk[1] = 4;
        g_lcdcDispModes[6].clk[0] = 2;
        g_lcdcDispModes[8].clk[0] = 2;
        HW(0xBE140170) = 1;
    }
    g_lcdc.hw = hw;
    sceLcdc_driver_5DF2F52A();
    *hw |= 3;
    sceKernelRegisterSysEventHandler(&g_lcdcSysEvent);
    return 0;
}

/* Subroutine lcdcHwResume - Address 0x00007788 */
static s32 lcdcHwResume(void)
{
    vu32 *hw;

    sysregLcdcClkDisable();
    sceSysreg_driver_9746F3B2(0, g_lcdcDispModes[0].clk[1]);
    sysregLcdcClkEnable();
    if (g_lcdc.tachyon > 0x7FFFFF) {
        HW(0xBE140000) = 0;
        HW(0xBE140200) = 1;
    }
    hw = g_lcdc.hw;
    lcdcSetRegs(hw);
    hw[0] |= 3;
    if (g_lcdc.unk8 != 0)
        hw[28] = 1;
    sysregLcdcClkDisable();
    if (g_lcdc.tachyon <= 0x7FFFFF) {
        sceSysreg_driver_9746F3B2(g_lcdc.mode.clk[0], g_lcdc.mode.clk[1]);
    } else {
        sceSysreg_driver_9746F3B2(g_lcdc.mode.clk[0], 1);
        HW(0xBE1401B0) = g_lcdc.mode.clk[1] - 1;
    }
    sysregLcdcClkEnable();
    if (g_lcdc.ioEnabled != 0)
        sysregLcdcIoEnable();
    return 0;
}
/* Subroutine sceLcdc_driver_5DF2F52A - Address 0x000079D4 */
s32 sceLcdc_driver_5DF2F52A(void)
{
    vu32 *hw = g_lcdc.hw;
    SceLcdcDispMode *mode;
    u32 reg;
    s32 i;

    g_lcdc.mode.syncDiff = hw[1];
    if (g_lcdc.tachyon > 0x7FFFFF) {
        g_lcdc.mode.flags = HW(0xBE1401A0);
        g_lcdc.hwData[0] = HW(0xBE140180);
        g_lcdc.hwData[1] = HW(0xBE140184);
        g_lcdc.hwData[2] = HW(0xBE140188);
        g_lcdc.hwData[3] = HW(0xBE14018C);
        g_lcdc.hwData[4] = HW(0xBE140190);
        g_lcdc.hwData[5] = HW(0xBE140194);
        g_lcdc.hwData[6] = HW(0xBE140198);
    }
    g_lcdc.unk1C = hw[2];
    g_lcdc.mode.x[1] = hw[4];
    g_lcdc.mode.x[2] = hw[5];
    g_lcdc.mode.x[0] = hw[6];
    g_lcdc.mode.x[3] = hw[7];
    g_lcdc.mode.y[1] = hw[8];
    g_lcdc.mode.y[2] = hw[9];
    g_lcdc.mode.y[0] = hw[10];
    g_lcdc.mode.y[3] = hw[11];
    g_lcdc.unk48 = hw[16];
    g_lcdc.unk44 = hw[17];
    g_lcdc.unk4C = hw[18];
    g_lcdc.unk50 = hw[19];
    g_lcdc.mode.pixelClock = 9000000.0f;
    if (g_lcdc.mode.syncDiff == 0) {
        g_lcdc.scaledXres = g_lcdc.mode.x[3];
        g_lcdc.yres = g_lcdc.mode.y[3];
    } else if (g_lcdc.hwData[0] == 1) {
        g_lcdc.scaledXres = g_lcdc.hwData[1];
        g_lcdc.yres = g_lcdc.hwData[2];
    } else {
        g_lcdc.scaledXres = g_lcdc.unk4C;
        g_lcdc.yres = g_lcdc.unk50;
    }

    reg = HW(0xBC100060);
    g_lcdc.mode.clk[0] = (reg >> 22) & 1;
    switch (reg & 0x300000) {
    case 0:
        g_lcdc.mode.clk[1] = 3;
        break;
    case 0x100000:
        g_lcdc.mode.clk[1] = 1;
        break;
    case 0x200000:
        g_lcdc.mode.clk[1] = 2;
        break;
    case 0x300000:
        g_lcdc.mode.clk[1] = 1;
        g_lcdc.mode.clk[0] = 2;
        break;
    }
    if (g_lcdc.tachyon > 0x7FFFFF)
        g_lcdc.mode.clk[1] *= HW(0xBE1401B0) + 1;

    for (i = 0; i < 13; i++) {
        mode = &g_lcdcDispModes[i];
        if ((mode->x[0] + mode->x[1] + mode->x[2] + mode->x[3]) * g_lcdc.scale
                == g_lcdc.mode.x[0] + g_lcdc.mode.x[1] + g_lcdc.mode.x[2] + g_lcdc.mode.x[3]
            && mode->y[0] + mode->y[1] + mode->y[2] + mode->y[3]
                == g_lcdc.mode.y[0] + g_lcdc.mode.y[1] + g_lcdc.mode.y[2] + g_lcdc.mode.y[3]
            && g_lcdc.mode.y[1] == mode->y[1]
            && (g_lcdc.mode.flags & 7) == mode->flags) {
            g_lcdc.mode.pixelClock = mode->pixelClock;
            g_lcdc.dispId = mode->id;
            if (g_lcdc.dispId != 0 && g_lcdc.mode.syncDiff == 0)
                g_lcdc.unk40 = g_lcdc.mode.x[2] / g_lcdc.scale - mode->x[2];
            break;
        }
    }

    g_lcdc.unk58 = 0;
    g_lcdc.unk54 = 0;
    if (g_lcdc.hwData[0] == 1) {
        for (i = 0; i < 8; i++) {
            if (g_lcdc.hwData[6] == g_lcdcTvTable[i].unk4[4]) {
                g_lcdc.unk54 = g_lcdcTvTable[i].id;
                break;
            }
        }
        if (g_lcdc.unk54 == 0)
            g_lcdc.unk58 = 2;
    } else if (g_lcdc.mode.flags & 0x20) {
        g_lcdc.unk58 = 1;
    }
    return 0;
}
/* Subroutine lcdcSysEventHandler - Address 0x00007D50 */
static s32 lcdcSysEventHandler(s32 eventId, char *eventName __attribute__((unused)), void *param,
    s32 *result __attribute__((unused)))
{
    switch (eventId) {
    case 0x10004:
        if ((u32)((s32 **)param)[1][1] != 0x80000000)
            lcdcHwResume();
        else
            sceLcdc_driver_5DF2F52A();
        break;
    case 0x4004:
        if (((s32 *)param)[1] != 2) {
            sysregLcdcIoDisable();
            sysregLcdcClkDisable();
        }
        break;
    }
    return 0;
}

/* Subroutine lcdcResetApbTimer - Address 0x00007DD8 */
static s32 lcdcResetApbTimer(void)
{
    sceSysregApbTimerClkDisable(0);
    sceSysregApbTimerClkSelect(0, 4);
    sceSysregApbTimerClkEnable(0);
    while (HW(0xBE700020) & 4)
        ;
    HW(0xBE700000) = 0;
    while (HW(0xBE700020) & 4)
        ;
    while (HW(0xBE700020) & 2)
        ;
    HW(0xBE700004) = 0;
    while (HW(0xBE700020) & 8)
        ;
    HW(0xBE70000C) = 0xFFFFFFFF;
    while (HW(0xBE700020) & 0x10)
        ;
    HW(0xBE700010) = 0;
    while (HW(0xBE700020) & 0x20)
        ;
    HW(0xBE700014) = 0;
    while (HW(0xBE700020) & 0x3A)
        ;
    HW(0xBE700000) = 1;
    while (HW(0xBE700020) & 4)
        ;
    sceSysregApbTimerClkDisable(0);
    sceSysregApbTimerClkSelect(0, 6);
    sceSysregApbTimerClkEnable(0);
    HW(0xBE700024) = 1;
    return 0;
}
/* Subroutine sceLcdc_driver_BAF165CE - Address 0x00007EF8 */
s32 sceLcdc_driver_BAF165CE(s32 dispId, s32 xres, s32 yres, u32 format)
{
    SceLcdcDispMode *mode;

    if (format >= 4)
        return SCE_ERROR_INVALID_FORMAT;
    mode = lcdcFindDispMode(dispId);
    if (mode == NULL)
        return SCE_ERROR_INVALID_MODE;
    if (xres < 480) {
        if (mode->x[3] >= 480)
            return SCE_ERROR_INVALID_SIZE;
    } else if (xres > mode->x[3]) {
        return SCE_ERROR_INVALID_SIZE;
    }
    if (xres & 3)
        return SCE_ERROR_INVALID_SIZE;
    if (yres < 272) {
        if (mode->y[3] >= 272)
            return SCE_ERROR_INVALID_SIZE;
    } else if (yres > mode->y[3]) {
        return SCE_ERROR_INVALID_SIZE;
    }
    return 0;
}
/* Subroutine sceLcdc_driver_E9DBD35F - Address 0x00007FD8 */
s32 sceLcdc_driver_E9DBD35F(s32 dispId, s32 xres, s32 yres, u32 format)
{
    SceLcdcDispMode *mode;
    vu32 *hw;
    s32 scaledXres;
    s32 intr;
    s32 ret;

    ret = sceLcdc_driver_BAF165CE(dispId, xres, yres, format);
    if (ret < 0)
        return ret;
    scaledXres = xres * g_lcdc.scale;
    mode = lcdcFindDispMode(dispId);
    intr = sceKernelCpuSuspendIntr();
    g_lcdc.scaledXres = scaledXres;
    g_lcdc.yres = yres;
    g_lcdc.unk1C = format;
    g_lcdc.dispId = dispId;
    /* Both clock bytes are compared at once. */
    if (*(u16 *)g_lcdc.mode.clk != *(u16 *)mode->clk) {
        sysregLcdcClkDisable();
        if (g_lcdc.tachyon <= 0x7FFFFF) {
            sceSysreg_driver_9746F3B2(mode->clk[0], mode->clk[1]);
        } else {
            sceSysreg_driver_9746F3B2(mode->clk[0], 1);
            HW(0xBE1401B0) = mode->clk[1] - 1;
        }
        sysregLcdcClkEnable();
    }
    g_lcdc.mode = *mode;
    if (g_lcdc.scale != 1) {
        g_lcdc.mode.x[1] *= g_lcdc.scale;
        g_lcdc.mode.x[3] *= g_lcdc.scale;
        g_lcdc.mode.x[2] *= g_lcdc.scale;
        g_lcdc.mode.x[0] *= g_lcdc.scale;
    }
    if (g_lcdc.mode.syncDiff == 1 && g_lcdc.mode.x[3] == g_lcdc.scaledXres)
        g_lcdc.mode.syncDiff = 0;
    if (g_lcdc.unk58 == 1 && (g_lcdc.mode.flags & 1))
        g_lcdc.mode.flags |= 0x20;
    g_lcdc.hwData[0] = 0;

    if (g_lcdc.mode.syncDiff == 0) {
        s32 offset;

        g_lcdc.unk48 = 0;
        g_lcdc.unk44 = 0;
        offset = 0;
        if (g_lcdc.dispId != 0)
            offset = g_lcdc.unk40 * g_lcdc.scale;
        g_lcdc.mode.x[2] += offset;
        g_lcdc.mode.x[0] -= offset;
        if (g_lcdc.yres < g_lcdc.mode.y[3]) {
            s32 diff = g_lcdc.mode.y[3] - g_lcdc.yres;

            g_lcdc.mode.y[3] = g_lcdc.yres;
            g_lcdc.mode.y[0] += diff;
        }
    } else if (g_lcdc.mode.x[3] > 480 && g_lcdc.unk54 != 0) {
        SceLcdcTvParam *tv = &g_lcdcTvTable[g_lcdc.unk54 - 1];

        g_lcdc.unk48 = (g_lcdc.mode.y[3] - tv->unk4[3]) / 2;
        g_lcdc.unk44 = (g_lcdc.mode.x[3] - tv->unk4[0]) / 2;
        g_lcdc.unk4C = tv->unk4[0];
        g_lcdc.unk50 = tv->unk4[3];
        g_lcdc.hwData[0] = 1;
        g_lcdc.hwData[1] = g_lcdc.scaledXres;
        g_lcdc.hwData[2] = g_lcdc.yres;
        g_lcdc.hwData[3] = tv->unk4[2];
        g_lcdc.hwData[4] = tv->unk4[5];
        g_lcdc.hwData[5] = tv->unk4[1];
        g_lcdc.hwData[6] = tv->unk4[4];
    } else if (g_lcdc.unk58 != 2) {
        s32 vOffset = (g_lcdc.mode.y[3] - g_lcdc.yres) / 2;
        s32 hOffset = (g_lcdc.mode.x[3] - g_lcdc.scaledXres) / 2;

        if (dispId == 6)
            vOffset = 0;
        if (vOffset == 0) {
            s32 lines = (g_lcdc.mode.flags & 1) ? 2 : 1;

            vOffset = 1;
            g_lcdc.mode.y[2] -= lines;
            g_lcdc.mode.y[3] += lines;
        }
        hOffset = hOffset / (g_lcdc.scale * 8) * (g_lcdc.scale * 8);
        if (hOffset >= 240) {
            s32 diff = hOffset - 240;

            g_lcdc.mode.x[2] += diff;
            g_lcdc.mode.x[3] -= diff;
            hOffset = 240;
            if (g_lcdc.mode.x[2] > 255) {
                s32 over = g_lcdc.mode.x[2] - 255;

                g_lcdc.mode.x[2] = 255;
                if (g_lcdc.tachyon > 0x4FFFFF) {
                    g_lcdc.mode.x[1] += over;
                    over = 0;
                }
                g_lcdc.mode.x[3] += over;
            }
        }
        g_lcdc.unk48 = vOffset;
        g_lcdc.unk50 = g_lcdc.yres;
        g_lcdc.unk44 = hOffset;
        g_lcdc.unk4C = g_lcdc.scaledXres;
    } else {
        g_lcdc.unk48 = (g_lcdc.mode.y[3] - g_lcdc.yres) / 2;
        g_lcdc.unk44 = (g_lcdc.mode.x[3] - g_lcdc.scaledXres) / 2;
        g_lcdc.unk4C = g_lcdc.scaledXres;
        g_lcdc.unk50 = g_lcdc.yres;
        g_lcdc.hwData[0] = 1;
        g_lcdc.hwData[1] = g_lcdc.scaledXres;
        g_lcdc.hwData[2] = g_lcdc.yres;
        g_lcdc.hwData[3] = 0x800;
        g_lcdc.hwData[4] = 0x800;
        g_lcdc.hwData[5] = 0x1000;
        g_lcdc.hwData[6] = 0x1000;
    }

    hw = g_lcdc.hw;
    lcdcSetRegs(hw);
    if (dispId == 14) {
        g_lcdc.unk8 = 0;
        hw[28] = 0;
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}
/* Subroutine sceLcdc_driver_88C3D167 - Address 0x00008618 */
s32 sceLcdc_driver_88C3D167(s32 *dispId, s32 *xres, s32 *yres, s32 *format)
{
    if (dispId != NULL)
        *dispId = g_lcdc.dispId;
    if (xres != NULL)
        *xres = g_lcdc.scaledXres / g_lcdc.scale;
    if (yres != NULL)
        *yres = g_lcdc.yres;
    if (format != NULL)
        *format = g_lcdc.unk1C;
    return 0;
}

/* Subroutine sceLcdc_driver_C004BBE0 - Address 0x0000867C */
s32 sceLcdc_driver_C004BBE0(void)
{
    vu32 *hw;
    u32 ctrl;
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    hw = g_lcdc.hw;
    ctrl = hw[0];
    hw[0] = ctrl & ~1;
    if (g_lcdc.tachyon > 0x7FFFFF) {
        u32 start = sceKernelGetSystemTimeLow();

        while (sceKernelGetSystemTimeLow() - start < 64)
            ;
    }
    hw[0] = ctrl;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceLcdc_driver_2D80BB2E - Address 0x00008728 */
s32 sceLcdc_driver_2D80BB2E(s32 *y0, s32 *y1, s32 *y2, s32 *sum3, s32 *sum4)
{
    if (y0 != NULL)
        *y0 = g_lcdc.mode.y[0];
    if (y1 != NULL)
        *y1 = g_lcdc.mode.y[1];
    if (y2 != NULL)
        *y2 = g_lcdc.mode.y[2];
    if (sum3 != NULL)
        *sum3 = g_lcdc.mode.y[0] + g_lcdc.mode.y[1] + g_lcdc.mode.y[2];
    if (sum4 != NULL)
        *sum4 = g_lcdc.mode.y[0] + g_lcdc.mode.y[1] + g_lcdc.mode.y[2] + g_lcdc.mode.y[3];
    return 0;
}

/* Subroutine sceLcdc_driver_525E7EB1 - Address 0x000087B4 */
s32 sceLcdc_driver_525E7EB1(void)
{
    vu32 *hw = g_lcdc.hw;
    s32 intr;
    s32 ret;
    s32 i;

    intr = sceKernelCpuSuspendIntr();
    ret = -1;
    for (i = 0; i < 100; i++) {
        s32 val = hw[12];

        if (val == (s32)hw[12]) {
            ret = val;
            break;
        }
    }
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* Subroutine sceLcdc_driver_35F45B50 - Address 0x00008818 */
s32 sceLcdc_driver_35F45B50(void)
{
    vu32 *hw = g_lcdc.hw;
    s32 intr;
    s32 ret;
    s32 i;

    intr = sceKernelCpuSuspendIntr();
    ret = -1;
    for (i = 0; i < 3; i++) {
        s32 val = hw[13];

        if (val == (s32)hw[13]) {
            ret = val;
            break;
        }
    }
    sceKernelCpuResumeIntr(intr);
    return ret;
}
/* Subroutine lcdcInit - Address 0x0000887C */
s32 lcdcInit(void)
{
    lcdcHwInit();
    return 0;
}

/* Subroutine lcdcEnd - Address 0x0000889C */
s32 lcdcEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_lcdcSysEvent);
    return 0;
}
/* Subroutine sceLcdc_driver_0BFF31C5 - Address 0x000088C0 */
s32 sceLcdc_driver_0BFF31C5(void)
{
    sysregLcdcIoEnable();
    g_lcdc.ioEnabled = 1;
    return 0;
}

/* Subroutine sceLcdc_driver_3EDBFCB9 - Address 0x000088EC */
s32 sceLcdc_driver_3EDBFCB9(void)
{
    sysregLcdcIoDisable();
    g_lcdc.ioEnabled = 0;
    return 0;
}

/* Subroutine sceLcdc_driver_451FE1A1 - Address 0x00008914 */
s32 sceLcdc_driver_451FE1A1(u32 tvMode)
{
    if (tvMode >= 9)
        return SCE_ERROR_INVALID_MODE;
    g_lcdc.unk54 = tvMode;
    return 0;
}

/* Subroutine sceLcdc_driver_A3DCEF64 - Address 0x00008938 */
s32 sceLcdc_driver_A3DCEF64(u32 mode)
{
    if (mode >= 3)
        return SCE_ERROR_INVALID_MODE;
    g_lcdc.unk58 = mode;
    return 0;
}

/* Subroutine sceLcdc_driver_94F83F74 - Address 0x0000895C */
s32 sceLcdc_driver_94F83F74(s32 arg0 __attribute__((unused)), s32 offset)
{
    s32 intr;
    s32 diff;

    intr = sceKernelCpuSuspendIntr();
    diff = offset - g_lcdc.unk40;
    g_lcdc.unk40 = offset;
    if (g_lcdc.dispId != 0 && g_lcdc.mode.syncDiff == 0) {
        s32 shift = diff * g_lcdc.scale;

        g_lcdc.mode.x[0] -= shift;
        g_lcdc.mode.x[2] += shift;
        g_lcdc.hw[6] = g_lcdc.mode.x[0];
        g_lcdc.hw[7] = g_lcdc.mode.x[3];
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceLcdc_driver_1F01BD08 - Address 0x000089F0 */
f32 sceLcdc_driver_1F01BD08(void)
{
    return g_lcdc.mode.pixelClock * g_lcdc.scale;
}

/* Subroutine sceLcdc_driver_BB839185 - Address 0x00008A0C */
s32 sceLcdc_driver_BB839185(void)
{
    return g_lcdc.scale;
}

/* Subroutine sceLcdc_driver_56307DBC - Address 0x00008A18 */
f32 sceLcdc_driver_56307DBC(void)
{
    return g_lcdc.mode.pixelClock;
}

/* Subroutine sceLcdc_driver_C943B9A2 - Address 0x00008A24 */
f32 sceLcdc_driver_C943B9A2(void)
{
    return g_lcdc.mode.pixelClock * g_lcdc.scale
        / (g_lcdc.mode.x[0] + g_lcdc.mode.x[1] + g_lcdc.mode.x[2] + g_lcdc.mode.x[3]);
}

/* Subroutine sceLcdc_driver_9D4FB8B1 - Address 0x00008A68 */
f32 sceLcdc_driver_9D4FB8B1(void)
{
    u32 width = g_lcdc.mode.x[0] + g_lcdc.mode.x[1] + g_lcdc.mode.x[2] + g_lcdc.mode.x[3];

    if ((g_lcdc.mode.flags & 5) == 5)
        width >>= 1;
    return g_lcdc.mode.pixelClock * g_lcdc.scale
        / (s32)(width * (g_lcdc.mode.y[0] + g_lcdc.mode.y[1] + g_lcdc.mode.y[2] + g_lcdc.mode.y[3]));
}

/* Subroutine sceLcdc_driver_75C4DA9A - Address 0x00008AE4 */
s32 sceLcdc_driver_75C4DA9A(void)
{
    s32 val = g_lcdc.hw[20];

    if (val == 1)
        g_lcdc.hw[20] = val;
    return val;
}

/* Subroutine sceLcdc_driver_90AA786C - Address 0x00008B10 */
s32 sceLcdc_driver_90AA786C(void)
{
    s32 val;

    /* Read until two successive reads agree. */
    do {
        val = HW(0xBE700004);
    } while (val != HW(0xBE700004));
    return (val ^ 1) & 1;
}
