/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, DMACplus (0xBC800000): LCDC, AVC, SC2ME, ME2SC and SC128 channels, and sceDmacMemcpy. */

#include <common_imp.h>
#include <interruptman.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <threadman_kernel.h>

#include "lowio_int.h"

typedef struct {
    s32 unk0;           /* 0x00 */
    s32 unk4;           /* 0x04 */
    u32 addr;           /* 0x08 */
    u32 unkC;           /* 0x0C */
    u32 unk10;          /* 0x10 */
    u32 unk14;          /* 0x14 */
} SceDmacplusLcdc;

typedef struct {
    SceUID eventId;     /* 0x00 */
    u32 errRegs[12];    /* 0x04 */
    u32 savedRegs[4];   /* 0x34 */
    u32 unk44[2];       /* 0x44 */
} SceDmacplusAvc;

typedef struct {
    SceUID eventId;     /* 0x00 */
    u32 errRegs[4];     /* 0x04 */
} SceDmacplusMeChannel;

typedef struct {
    SceUID semaId;      /* 0x00 */
    SceUID eventId;     /* 0x04 */
    u32 errRegs[4];     /* 0x08 */
} SceDmacplusSc128;

typedef struct {
    u16 subIntrEnabled; /* 0x0 */
    u16 flags;          /* 0x2 */
} SceDmacplusStatus;

typedef struct {
    u32 unk0;           /* 0x00 */
    u32 unk4;           /* 0x04 */
    u32 unk8;           /* 0x08 */
    u32 unkC;           /* 0x0C */
    u32 addr[8];        /* 0x10 */
} SceDmacplusAvcParam;

typedef struct {
    u16 coef[9];        /* 0x00: 10-bit coefficients, 3x3 */
    u8 unk12;           /* 0x12 */
    u16 unk14;          /* 0x14 */
} SceDmacplusAvcMatrix;

/* A DMA linked-list item. */
typedef struct {
    u32 src;            /* 0x0 */
    u32 dst;            /* 0x4 */
    u32 next;           /* 0x8 */
    u32 ctrl;           /* 0xC */
} SceDmacplusLli;

inline static u32 pspBitrev(u32 value)
{
    u32 ret;

    asm ("bitrev %0, %1" : "=r" (ret) : "r" (value));
    return ret;
}

/* CP0 register $24; if bit 0 is set the data cache writeback has to be forwarded to the "L2" cache. */
inline static u32 pspGetCop0Reg24(void)
{
    u32 ret;

    asm __volatile__ ("mfc0 %0, $24" : "=r" (ret));
    return ret;
}

/* Address checks: the segments allowed are KU0, KU1 (0x35 mask over the top 3 bits) and K0, K1. */
#define IS_VRAM_ADDR(a)         ((((u32)(a) & 0x1FFFFFFF) >> 23) == 8 && ((0x35 >> ((u32)(a) >> 29)) & 1))
#define IS_RAM_ADDR(a)          ((0x220202 >> ((u32)(a) >> 27)) & 1)
#define IS_SCRATCHPAD_ADDR(a)   ((((u32)(a) & 0x1FFFFFFF) >> 14) == 4 && ((0x35 >> ((u32)(a) >> 29)) & 1))

static SceDmacplusLcdc g_dmacplusLcdc;                                                  /* 0xC86C */
static u8 g_dmacplusLcdcBuf[0x1000] __attribute__((aligned(64)));                       /* 0xC8C0 */
static SceDmacplusAvc g_dmacplusAvc;                                                    /* 0xD8C0 */
static SceDmacplusMeChannel g_dmacplusSc2Me;                                            /* 0xD90C */
static SceDmacplusMeChannel g_dmacplusMe2Sc;                                            /* 0xD920 */
static SceDmacplusSc128 g_dmacplusSc128;                                                /* 0xD934 */
SceDmacplusStatus g_dmacplusStatus;                                                     /* 0xE03C */

static s32 dmacplusSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static s32 dmacplusIntrHandler(s32 intrNum, void *arg, s32 arg2);
static s32 dmacplusQuerySuspend(void);
static s32 dmacplusSubIntrEnable(s32 intrNum, s32 subIntrNum);
static s32 dmacplusSubIntrDisable(s32 intrNum, s32 subIntrNum);
static s32 dmacplusSc128GetIntrStatus(s32 intr);
static s32 dmacplusSc128AcquireIntr(s32 intr);
static s32 dmacplusLcdcInit(void);
static s32 dmacplusLcdcResume(s32 flag);
static s32 dmacplusLcdcEnd(void);
static s32 dmacplusLcdcQuerySuspend(void);
static s32 dmacplusLcdcSuspend(void);
static s32 dmacplusLcdcIntrHandler(void);
static s32 dmacplusAvcInit(void);
static s32 dmacplusAvcEnd(void);
static s32 dmacplusAvcQuerySuspend(void);
static s32 dmacplusAvcSuspend(void);
static s32 dmacplusAvcResume(void);
static s32 dmacplusAvcErrorIntrHandler(void);
static s32 dmacplusAvcEndIntrHandler(void);
static s32 dmacplusSc2MeInit(void);
static s32 dmacplusSc2MeEnd(void);
static s32 dmacplusSc2MeQuerySuspend(void);
static s32 dmacplusSc2MeSuspend(void);
static s32 dmacplusSc2MeResume(void);
static s32 dmacplusSc2MeErrorIntrHandler(void);
static s32 dmacplusSc2MeEndIntrHandler(void);
static s32 dmacplusMe2ScInit(void);
static s32 dmacplusMe2ScEnd(void);
static s32 dmacplusMe2ScQuerySuspend(void);
static s32 dmacplusMe2ScSuspend(void);
static s32 dmacplusMe2ScResume(void);
static s32 dmacplusMe2ScErrorIntrHandler(void);
static s32 dmacplusMe2ScEndIntrHandler(void);
static s32 dmacplusSc128Suspend(void);
static s32 dmacplusSc128EndIntrHandler(s32 subIntrNum, void *arg, s32 arg2);
static s32 dmacplusSc128ErrorIntrHandler(s32 subIntrNum, void *arg, s32 arg2);
static s32 dmacMemcpy(void *dst, const void *src, SceSize size, s32 nonBlock);
static s32 dmacplusSc128Init(void);
static s32 dmacplusSc128End(void);
static s32 dmacplusSc128QuerySuspend(void);
static s32 dmacplusSc128Resume(void);

s32 sceDmacplus_driver_A3AA8D00(u32 addr);
s32 sceDmacplus_driver_ED849260(void);
s32 sceDmacplus_driver_BF0DB45E(s32 mode, u32 *errRegs);

/* Exported under both names. */
s32 sceDmacMemcpy(void *dst, const void *src, SceSize size);
s32 sceDmacTryMemcpy(void *dst, const void *src, SceSize size);
s32 sceDmacplus_driver_2C5FC1E3(void *dst, const void *src, SceSize size) __attribute__((alias("sceDmacMemcpy")));
s32 sceDmacplus_driver_D57D5BC2(void *dst, const void *src, SceSize size) __attribute__((alias("sceDmacTryMemcpy")));

/* 0xC27C */
static SceIntrCb g_dmacplusSubIntrCb = {
    sizeof(SceIntrCb), 0, NULL, NULL, NULL, dmacplusSubIntrDisable, dmacplusSubIntrEnable, dmacplusSubIntrDisable,
    NULL, NULL, NULL
};

/* 0xC2A8 */
static SceIntrHandler g_dmacplusIntrOpt = { sizeof(SceIntrHandler), 10, &g_dmacplusSubIntrCb };

/* 0xC704 */
static SceSysEventHandler g_dmacplusSysEvent = {
    sizeof(SceSysEventHandler), "SceDmacplus", 0x00FFFF00, dmacplusSysEventHandler, 0, 0, NULL, { 0 }
};

/* Subroutine dmacplusSysEventHandler - Address 0x00004F50 */
static s32 dmacplusSysEventHandler(s32 eventId, char *eventName __attribute__((unused)), void *param,
    s32 *result __attribute__((unused)))
{
    s32 flag;

    switch (eventId) {
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE1_2:
        return dmacplusQuerySuspend();

    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_4:
        if (((s32 *)param)[1] != 2)
            dmacplusLcdcSuspend();
        dmacplusAvcSuspend();
        dmacplusSc2MeSuspend();
        dmacplusMe2ScSuspend();
        dmacplusSc128Suspend();
        break;

    case SCE_SYSTEM_RESUME_EVENT_PHASE0_4:
        flag = (((u32 **)param)[1][1] == 0x80000000);
        sysregDmacplusBusClockEnable();
        dmacplusLcdcResume(flag);
        dmacplusAvcResume();
        dmacplusSc2MeResume();
        dmacplusMe2ScResume();
        dmacplusSc128Resume();
        break;
    }

    return 0;
}

/* Subroutine dmacplusSc128GetIntrStatus - Address 0x00005034 */
static s32 dmacplusSc128GetIntrStatus(s32 intr)
{
    s32 ret = 0;

    if (intr != 0) {
        ret = SCE_ERROR_INVALID_INDEX;
        if (intr < 10) {
            if ((intr & 1) == 0)
                ret = ((u32)HW(0xBC800014) >> (intr / 2)) & 1;
            else
                ret = ((u32)HW(0xBC800018) >> (intr / 2)) & 1;
        }
    }

    return ret;
}

/* Subroutine dmacplusSc128AcquireIntr - Address 0x0000508C */
static s32 dmacplusSc128AcquireIntr(s32 intr)
{
    s32 ret = 0;
    s32 oldIntr;

    if (intr != 0) {
        ret = SCE_ERROR_INVALID_INDEX;
        if ((u32)intr < 10) {
            oldIntr = sceKernelCpuSuspendIntr();
            if ((intr & 1) == 0) {
                ret = ((u32)HW(0xBC800004) >> (intr / 2)) & 1;
                HW(0xBC800008) = ret << (intr / 2);
            } else {
                ret = ((u32)HW(0xBC80000C) >> (intr / 2)) & 1;
                HW(0xBC800010) = ret << (intr / 2);
            }
            sceKernelCpuResumeIntrWithSync(oldIntr);
        }
    }

    return ret;
}

/* Subroutine dmacplusIntrHandler - Address 0x0000512C */
static s32 dmacplusIntrHandler(s32 intrNum, void *arg __attribute__((unused)), s32 arg2)
{
    u16 enabled = g_dmacplusStatus.subIntrEnabled;
    s32 i;

    for (i = 0; i < 5; i++) {
        if (i * 2 != 0 && (HW(0xBC800004) & (1 << i))) {
            HW(0xBC800008) = 1 << i;
            if (enabled & (1 << (i * 2)))
                sceKernelCallSubIntrHandler(intrNum, i * 2, i * 2, arg2);
        }
        if (HW(0xBC80000C) & (1 << i)) {
            HW(0xBC800010) = 1 << i;
            if (enabled & (1 << (i * 2 + 1)))
                sceKernelCallSubIntrHandler(intrNum, i * 2 + 1, i * 2 + 1, arg2);
        }
    }

    return -1;
}

/* Subroutine dmacplusInit - Address 0x00005234 */
s32 dmacplusInit(void)
{
    sysregDmacplusBusClockEnable();
    g_dmacplusStatus.subIntrEnabled = 0;
    sceKernelRegisterIntrHandler(SCE_DMACPLUS_INT, 2, dmacplusIntrHandler, 0, &g_dmacplusIntrOpt);
    sceKernelEnableIntr(SCE_DMACPLUS_INT);
    dmacplusLcdcInit();
    dmacplusAvcInit();
    dmacplusSc2MeInit();
    dmacplusMe2ScInit();
    dmacplusSc128Init();
    sceKernelRegisterSysEventHandler(&g_dmacplusSysEvent);
    return 0;
}

/* Subroutine dmacplusEnd - Address 0x000052B8 */
s32 dmacplusEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_dmacplusSysEvent);
    dmacplusSc128End();
    dmacplusMe2ScEnd();
    dmacplusSc2MeEnd();
    dmacplusAvcEnd();
    dmacplusLcdcEnd();
    sceKernelReleaseIntrHandler(SCE_DMACPLUS_INT);
    return 0;
}

/* Subroutine dmacplusQuerySuspend - Address 0x0000530C */
static s32 dmacplusQuerySuspend(void)
{
    s32 ret;

    ret = dmacplusLcdcQuerySuspend();
    if (ret < 0)
        return ret;

    ret = dmacplusAvcQuerySuspend();
    if (ret < 0)
        return ret;

    ret = dmacplusSc2MeQuerySuspend();
    if (ret < 0)
        return ret;

    ret = dmacplusMe2ScQuerySuspend();
    if (ret < 0)
        return ret;

    return pspMin(dmacplusSc128QuerySuspend(), 0);
}

/* Subroutine dmacplusSubIntrEnable - Address 0x00005370 */
static s32 dmacplusSubIntrEnable(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    g_dmacplusStatus.subIntrEnabled |= 1 << subIntrNum;
    return 0;
}

/* Subroutine dmacplusSubIntrDisable - Address 0x00005390 */
static s32 dmacplusSubIntrDisable(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    g_dmacplusStatus.subIntrEnabled &= ~(1 << subIntrNum);
    return 0;
}

/* Subroutine dmacplusLcdcInit - Address 0x000053B4 */
static s32 dmacplusLcdcInit(void)
{
    s32 oldIntr;
    u32 addr;

    memset(g_dmacplusLcdcBuf, 0, sizeof(g_dmacplusLcdcBuf));
    oldIntr = sceKernelCpuSuspendIntr();

    g_dmacplusLcdc.unk0 = 0;
    g_dmacplusLcdc.unk4 = -1;
    g_dmacplusStatus.flags &= ~0x1;
    addr = 0;
    if (HW(0xBC800110) & 0x1) {
        g_dmacplusStatus.flags |= 0x1;
        g_dmacplusLcdc.unk10 = HW(0xBC80010C);
        g_dmacplusLcdc.unkC = HW(0xBC800108);
        g_dmacplusLcdc.unk14 = HW(0xBC800104);
        if (g_dmacplusLcdc.unk10 != 0)
            addr = HW(0xBC800100);
    }

    sceDmacplus_driver_A3AA8D00(addr);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 1, dmacplusLcdcIntrHandler, NULL);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 1);
    HW(0xBC800110) |= 0x2;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    sceDmacplus_driver_ED849260();
    return 0;
}

/* Subroutine dmacplusLcdcResume - Address 0x000054B8 */
static s32 dmacplusLcdcResume(s32 flag)
{
    if (flag == 0) {
        HW(0xBC800110) = 0x2;
        HW(0xBC800108) = g_dmacplusLcdc.unkC;
        HW(0xBC80010C) = g_dmacplusLcdc.unk10;
        HW(0xBC800104) = g_dmacplusLcdc.unk14;
        if (g_dmacplusLcdc.addr == 0) {
            HW(0xBC800100) = (u32)UCACHED(g_dmacplusLcdcBuf);
            HW(0xBC80010C) = 0;
        } else {
            HW(0xBC800100) = (u32)UCACHED(g_dmacplusLcdc.addr);
            HW(0xBC80010C) = g_dmacplusLcdc.unk10;
        }
        if (g_dmacplusLcdc.unk0 == 0 && (g_dmacplusStatus.flags & 0x1))
            HW(0xBC800110) |= 0x1;
    } else {
        g_dmacplusLcdc.unk4 = 0;
        sceDmacplus_driver_A3AA8D00(0);
    }

    return 0;
}

/* Subroutine sceDmacplus_driver_A3AA8D00 - Address 0x0000559C */
s32 sceDmacplus_driver_A3AA8D00(u32 addr)
{
    s32 oldIntr;
    u32 ctrl;

    if (addr != 0) {
        if (addr & 0xF)
            return SCE_ERROR_INVALID_POINTER;
        if (!IS_VRAM_ADDR(addr) && !IS_RAM_ADDR(addr) && !IS_SCRATCHPAD_ADDR(addr))
            return SCE_ERROR_INVALID_POINTER;
    }

    oldIntr = sceKernelCpuSuspendIntr();
    if (addr == 0) {
        if (g_dmacplusLcdc.unk4 != 1) {
            ctrl = HW(0xBC800110);
            g_dmacplusLcdc.unk4 = 1;
            HW(0xBC800110) = ctrl & ~0x1;
            HW(0xBC800100) = (u32)UCACHED(g_dmacplusLcdcBuf);
            HW(0xBC80010C) = 0;
            HW(0xBC800110) = ctrl;
        }
    } else if (IS_SCRATCHPAD_ADDR(addr)) {
        if (g_dmacplusLcdc.unk4 != 2) {
            ctrl = HW(0xBC800110);
            g_dmacplusLcdc.unk4 = 2;
            HW(0xBC800110) = ctrl & ~0x1;
            HW(0xBC800100) = (u32)UCACHED(addr);
            HW(0xBC80010C) = 0;
            HW(0xBC800110) = ctrl;
        }
    } else {
        if (g_dmacplusLcdc.unk4 != 0) {
            ctrl = HW(0xBC800110);
            HW(0xBC800110) = ctrl & ~0x1;
            HW(0xBC800100) = (u32)UCACHED(addr);
            HW(0xBC80010C) = g_dmacplusLcdc.unk10;
            HW(0xBC800110) = ctrl;
            g_dmacplusLcdc.unk4 = 0;
        } else {
            HW(0xBC800100) = (u32)UCACHED(addr);
        }
    }

    g_dmacplusLcdc.addr = addr;
    if (g_dmacplusLcdc.unk0 != 0 && (g_dmacplusStatus.flags & 0x1))
        HW(0xBC800110) |= 0x1;

    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine sceDmacplus_driver_88ACB6F1 - Address 0x000057C0 */
s32 sceDmacplus_driver_88ACB6F1(u32 arg0, u32 arg1, u32 arg2)
{
    if ((arg0 & 0x7) || (arg1 & 0x3F))
        return SCE_ERROR_INVALID_SIZE;
    if (arg2 >= 4)
        return SCE_ERROR_INVALID_FORMAT;
    if (g_dmacplusLcdc.unk0 == 0 && (g_dmacplusStatus.flags & 0x1))
        return SCE_ERROR_BUSY;

    g_dmacplusLcdc.unk14 = arg2;
    g_dmacplusLcdc.unkC = arg0;
    g_dmacplusLcdc.unk10 = arg1;
    HW(0xBC800108) = arg0;
    HW(0xBC80010C) = arg1;
    HW(0xBC800104) = arg2;
    return 0;
}

/* Subroutine sceDmacplus_driver_33CD36DD - Address 0x00005844 */
s32 sceDmacplus_driver_33CD36DD(u32 *arg0, u32 *arg1, u32 *arg2)
{
    if (arg0 != NULL)
        *arg0 = g_dmacplusLcdc.unkC;
    if (arg1 != NULL)
        *arg1 = g_dmacplusLcdc.unk10;
    if (arg2 != NULL)
        *arg2 = g_dmacplusLcdc.unk14;
    return 0;
}

/* Subroutine sceDmacplus_driver_ED849260 - Address 0x0000587C */
s32 sceDmacplus_driver_ED849260(void)
{
    s32 oldIntr;
    s32 ret;
    u32 addr;

    oldIntr = sceKernelCpuSuspendIntr();
    ret = g_dmacplusStatus.flags & 0x1;
    if (ret == 0 || g_dmacplusLcdc.unk0 != 0) {
        g_dmacplusStatus.flags |= 0x1;
        g_dmacplusLcdc.unk0 = 0;
        addr = g_dmacplusLcdc.addr;
        if (addr == 0) {
            HW(0xBC800100) = (u32)UCACHED(g_dmacplusLcdcBuf);
            HW(0xBC80010C) = 0;
        } else if (IS_SCRATCHPAD_ADDR(addr)) {
            HW(0xBC800100) = (u32)UCACHED(addr);
            HW(0xBC80010C) = 0;
        } else {
            HW(0xBC800100) = (u32)UCACHED(g_dmacplusLcdc.addr);
            HW(0xBC80010C) = g_dmacplusLcdc.unk10;
        }
        HW(0xBC800110) |= 0x1;
    }
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return ret;
}

/* Subroutine dmacplusLcdcEnd - Address 0x00005964 */
static s32 dmacplusLcdcEnd(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    HW(0xBC800110) &= ~0x2;
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 1);
    sceKernelCpuResumeIntr(oldIntr);
    return 0;
}

/* Subroutine dmacplusLcdcQuerySuspend - Address 0x000059B4 */
static s32 dmacplusLcdcQuerySuspend(void)
{
    return 0;
}

/* Subroutine dmacplusLcdcSuspend - Address 0x000059BC */
static s32 dmacplusLcdcSuspend(void)
{
    HW(0xBC800110) = 0;
    return 0;
}

/* Subroutine sceDmacplus_driver_CCCF6069 - Address 0x000059D0 */
u32 sceDmacplus_driver_CCCF6069(void)
{
    return g_dmacplusLcdc.addr;
}

/* Subroutine sceDmacplus_driver_E9B746F9 - Address 0x000059DC */
s32 sceDmacplus_driver_E9B746F9(void)
{
    s32 oldIntr;
    s32 ret;

    oldIntr = sceKernelCpuSuspendIntr();
    ret = g_dmacplusStatus.flags & 0x1;
    if (ret != 0) {
        HW(0xBC800110) &= ~0x1;
        g_dmacplusStatus.flags -= ret;
    }
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return ret;
}

/* Subroutine dmacplusLcdcIntrHandler - Address 0x00005A40 */
static s32 dmacplusLcdcIntrHandler(void)
{
    HW(0xBC800110) &= ~0x1;
    g_dmacplusLcdc.addr = 0;
    g_dmacplusLcdc.unk0 = 1;
    return -1;
}

/* Subroutine sceDmacplus_driver_D126494B - Address 0x00005A70 */
s32 sceDmacplus_driver_D126494B(u32 dstAddr, u32 dstAddr2, SceDmacplusAvcParam *param)
{
    s32 oldIntr;
    u32 mask;
    u32 uncached;

    if (dstAddr == 0)
        return SCE_ERROR_INVALID_POINTER;

    oldIntr = sceKernelCpuSuspendIntr();
    mask = (g_dmacplusAvc.unk44[1] == 0) ? 0xA : 0x1A;
    uncached = pspK1IsUserMode() << 30;
    if ((g_dmacplusStatus.flags & mask) == 0) {
        g_dmacplusStatus.flags |= 0x2;
        if (g_dmacplusAvc.unk44[1] != 0)
            g_dmacplusStatus.flags |= 0x8000;

        HW(0xBC800120) = uncached | (param->addr[0] & 0x1FFFFFFF);
        HW(0xBC800124) = uncached | (param->addr[1] & 0x1FFFFFFF);
        HW(0xBC800128) = uncached | (param->addr[2] & 0x1FFFFFFF);
        HW(0xBC80012C) = uncached | (param->addr[3] & 0x1FFFFFFF);
        HW(0xBC800130) = uncached | (param->addr[4] & 0x1FFFFFFF);
        HW(0xBC800134) = uncached | (param->addr[5] & 0x1FFFFFFF);
        HW(0xBC800138) = uncached | (param->addr[6] & 0x1FFFFFFF);
        HW(0xBC80013C) = uncached | (param->addr[7] & 0x1FFFFFFF);
        HW(0xBC800144) = uncached | (dstAddr & 0x1FFFFFFF);
        HW(0xBC800148) = uncached | (dstAddr2 & 0x1FFFFFFF);
        if (dstAddr2 != 0)
            HW(0xBC80014C) = (g_dmacplusAvc.unk44[0] << 8) | (g_dmacplusAvc.unk44[1] << 1) | 0x1;
        else
            HW(0xBC80014C) = (g_dmacplusAvc.unk44[0] << 8) | (g_dmacplusAvc.unk44[1] << 1);
        HW(0xBC800140) = ((param->unk0 & 0x3F) << 16) | ((param->unk4 & 0x3F) << 8) | ((param->unk8 & 0x1) << 2)
            | ((param->unkC & 0x1) << 1);
        HW(0xBC800160) = 0xD;
        sceKernelClearEventFlag(g_dmacplusAvc.eventId, ~0x3);
        sceKernelCpuResumeIntrWithSync(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine sceDmacplus_driver_9C492B9B - Address 0x00005C94 */
s32 sceDmacplus_driver_9C492B9B(u32 dstAddr, u32 dstAddr2, SceDmacplusAvcParam *param)
{
    s32 oldIntr;
    u32 mask;
    u32 uncached;

    if (dstAddr == 0)
        return SCE_ERROR_INVALID_POINTER;

    oldIntr = sceKernelCpuSuspendIntr();
    mask = (((param->unk4 & 0x7) | g_dmacplusAvc.unk44[1]) == 0) ? 0xA : 0x1A;
    uncached = pspK1IsUserMode() << 30;
    if ((g_dmacplusStatus.flags & mask) == 0) {
        g_dmacplusStatus.flags |= 0x8002;

        HW(0xBC800120) = uncached | (param->addr[0] & 0x1FFFFFFF);
        HW(0xBC800128) = uncached | (param->addr[1] & 0x1FFFFFFF);
        HW(0xBC800130) = uncached | (param->addr[2] & 0x1FFFFFFF);
        HW(0xBC800134) = uncached | (param->addr[3] & 0x1FFFFFFF);
        HW(0xBC800138) = uncached | (param->addr[4] & 0x1FFFFFFF);
        HW(0xBC80013C) = uncached | (param->addr[5] & 0x1FFFFFFF);
        HW(0xBC800144) = uncached | (dstAddr & 0x1FFFFFFF);
        HW(0xBC800148) = uncached | (dstAddr2 & 0x1FFFFFFF);
        if (dstAddr2 != 0)
            HW(0xBC80014C) = (g_dmacplusAvc.unk44[0] << 8) | (g_dmacplusAvc.unk44[1] << 1) | 0x1;
        else
            HW(0xBC80014C) = (g_dmacplusAvc.unk44[0] << 8) | (g_dmacplusAvc.unk44[1] << 1);
        HW(0xBC800140) = ((param->unk0 & 0x3F) << 16) | ((param->unk4 & 0x3F) << 8) | ((param->unk8 & 0x1) << 2)
            | ((param->unkC & 0x1) << 1) | 0x1;
        HW(0xBC800160) = 0xD;
        sceKernelClearEventFlag(g_dmacplusAvc.eventId, ~0x3);
        sceKernelCpuResumeIntrWithSync(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine sceDmacplus_driver_BF0DB45E - Address 0x00005E8C */
s32 sceDmacplus_driver_BF0DB45E(s32 mode, u32 *errRegs)
{
    s32 ret;
    u32 bits;

    switch (mode) {
    case 0:
        ret = sceKernelWaitEventFlag(g_dmacplusAvc.eventId, 0x3, SCE_KERNEL_EW_OR, &bits, NULL);
        break;
    case 1:
        ret = sceKernelPollEventFlag(g_dmacplusAvc.eventId, 0x3, SCE_KERNEL_EW_OR, &bits);
        if (ret == (s32)SCE_ERROR_KERNEL_EVENT_FLAG_POLL_FAILED)
            return 1;
        break;
    default:
        return SCE_ERROR_INVALID_MODE;
    }

    if (ret >= 0 && (bits & 0x2)) {
        if (errRegs != NULL) {
            errRegs[0] = g_dmacplusAvc.errRegs[0];
            errRegs[1] = g_dmacplusAvc.errRegs[1];
            errRegs[2] = g_dmacplusAvc.errRegs[2];
            errRegs[3] = g_dmacplusAvc.errRegs[3];
            errRegs[4] = g_dmacplusAvc.errRegs[4];
            errRegs[5] = g_dmacplusAvc.errRegs[5];
            errRegs[6] = g_dmacplusAvc.errRegs[6];
            errRegs[7] = g_dmacplusAvc.errRegs[7];
            errRegs[8] = g_dmacplusAvc.errRegs[8];
            errRegs[9] = g_dmacplusAvc.errRegs[9];
            errRegs[10] = g_dmacplusAvc.errRegs[10];
            errRegs[11] = g_dmacplusAvc.errRegs[11];
        }
        g_dmacplusStatus.flags &= 0x7FFD;
        ret = -1;
    }

    return ret;
}

/* Subroutine dmacplusAvcInit - Address 0x00005FB8 */
static s32 dmacplusAvcInit(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    memset(&g_dmacplusAvc, 0, sizeof(g_dmacplusAvc));
    g_dmacplusAvc.savedRegs[0] = HW(0xBC800150);
    g_dmacplusAvc.savedRegs[1] = HW(0xBC800154);
    g_dmacplusAvc.savedRegs[2] = HW(0xBC800158);
    g_dmacplusAvc.savedRegs[3] = HW(0xBC80015C);
    g_dmacplusAvc.eventId = sceKernelCreateEventFlag("SceDmacplusAvc", SCE_KERNEL_EA_MULTI | 0x1, 1, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 3, dmacplusAvcErrorIntrHandler, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 2, dmacplusAvcEndIntrHandler, NULL);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 3);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 2);
    HW(0xBC800160) = 0;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine dmacplusAvcEnd - Address 0x000060C0 */
static s32 dmacplusAvcEnd(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    HW(0xBC800160) = 0;
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 3);
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 2);
    sceKernelDeleteEventFlag(g_dmacplusAvc.eventId);
    sceKernelCpuResumeIntr(oldIntr);
    return 0;
}

/* Subroutine dmacplusAvcQuerySuspend - Address 0x00006120 */
static s32 dmacplusAvcQuerySuspend(void)
{
    return (g_dmacplusStatus.flags & 0x2) ? -1 : 0;
}

/* Subroutine dmacplusAvcSuspend - Address 0x00006138 */
static s32 dmacplusAvcSuspend(void)
{
    HW(0xBC800160) = 0;
    return 0;
}

/* Subroutine dmacplusAvcResume - Address 0x0000614C */
static s32 dmacplusAvcResume(void)
{
    HW(0xBC800150) = g_dmacplusAvc.savedRegs[0];
    HW(0xBC800154) = g_dmacplusAvc.savedRegs[1];
    HW(0xBC800158) = g_dmacplusAvc.savedRegs[2];
    HW(0xBC80015C) = g_dmacplusAvc.savedRegs[3];
    return 0;
}

/* Subroutine sceDmacplus_driver_B269EAC9 - Address 0x0000619C */
s32 sceDmacplus_driver_B269EAC9(u32 arg0, u32 arg1, SceDmacplusAvcMatrix *matrix)
{
    s32 oldIntr;
    u32 reg0;
    u32 reg1;
    u32 reg2;
    u32 reg3;

    oldIntr = sceKernelCpuSuspendIntr();
    if ((g_dmacplusStatus.flags & 0x2) == 0) {
        reg0 = ((matrix->coef[2] & 0x3FF) << 20) | ((matrix->coef[1] & 0x3FF) << 10) | (matrix->coef[0] & 0x3FF);
        reg1 = ((matrix->coef[5] & 0x3FF) << 20) | ((matrix->coef[4] & 0x3FF) << 10) | (matrix->coef[3] & 0x3FF);
        reg2 = ((matrix->coef[8] & 0x3FF) << 20) | ((matrix->coef[7] & 0x3FF) << 10) | (matrix->coef[6] & 0x3FF);
        reg3 = ((matrix->unk14 & 0x1) << 8) | matrix->unk12;
        g_dmacplusAvc.unk44[1] = arg0;
        g_dmacplusAvc.unk44[0] = arg1;
        HW(0xBC800150) = reg0;
        HW(0xBC800154) = reg1;
        HW(0xBC800158) = reg2;
        HW(0xBC80015C) = reg3;
        g_dmacplusAvc.savedRegs[0] = reg0;
        g_dmacplusAvc.savedRegs[1] = reg1;
        g_dmacplusAvc.savedRegs[2] = reg2;
        g_dmacplusAvc.savedRegs[3] = reg3;
        sceKernelCpuResumeIntr(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine dmacplusAvcErrorIntrHandler - Address 0x000062DC */
static s32 dmacplusAvcErrorIntrHandler(void)
{
    HW(0xBC800160) &= ~0x1;
    g_dmacplusAvc.errRegs[0] = HW(0xBC800120);
    g_dmacplusAvc.errRegs[1] = HW(0xBC800124);
    g_dmacplusAvc.errRegs[2] = HW(0xBC800128);
    g_dmacplusAvc.errRegs[3] = HW(0xBC80012C);
    g_dmacplusAvc.errRegs[4] = HW(0xBC800130);
    g_dmacplusAvc.errRegs[5] = HW(0xBC800134);
    g_dmacplusAvc.errRegs[6] = HW(0xBC800138);
    g_dmacplusAvc.errRegs[7] = HW(0xBC80013C);
    g_dmacplusAvc.errRegs[8] = HW(0xBC800140);
    g_dmacplusAvc.errRegs[9] = HW(0xBC800144);
    g_dmacplusAvc.errRegs[10] = HW(0xBC800148);
    g_dmacplusAvc.errRegs[11] = HW(0xBC80014C);
    sceKernelSetEventFlag(g_dmacplusAvc.eventId, 0x2);
    return -1;
}

/* Subroutine dmacplusAvcEndIntrHandler - Address 0x000063DC */
static s32 dmacplusAvcEndIntrHandler(void)
{
    sceKernelSetEventFlag(g_dmacplusAvc.eventId, 0x1);
    g_dmacplusStatus.flags &= 0x7FFD;
    return -1;
}

/* Subroutine sceDmacplus_driver_9EBF7D3E - Address 0x00006418 */
s32 sceDmacplus_driver_9EBF7D3E(u32 dst, u32 src, u32 size)
{
    s32 oldIntr;

    if (size >= 0x1000)
        return SCE_ERROR_INVALID_SIZE;

    oldIntr = sceKernelCpuSuspendIntr();
    if ((g_dmacplusStatus.flags & 0xC) == 0) {
        g_dmacplusStatus.flags |= 0x4;
        HW(0xBC800180) = src & 0x1FFFFFFF;
        HW(0xBC800184) = dst & 0x1FFFFFFF;
        HW(0xBC800188) = 0;
        HW(0xBC80018C) = size | 0x82909000;
        HW(0xBC800190) = 0xC001;
        sceKernelClearEventFlag(g_dmacplusSc2Me.eventId, ~0x3);
        sceKernelCpuResumeIntrWithSync(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine sceDmacplus_driver_282CA0D7 - Address 0x00006508 */
s32 sceDmacplus_driver_282CA0D7(SceDmacplusLli *lli)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    if ((g_dmacplusStatus.flags & 0xC) == 0) {
        g_dmacplusStatus.flags |= 0x4;
        HW(0xBC800180) = lli->src;
        HW(0xBC800184) = lli->dst;
        HW(0xBC800188) = lli->next;
        if (lli->ctrl & 0x08000000)
            HW(0xBC80018C) = lli->ctrl | 0x0A909000;
        else
            HW(0xBC80018C) = lli->ctrl | 0x02489000;
        HW(0xBC800190) = 0xC001;
        sceKernelClearEventFlag(g_dmacplusSc2Me.eventId, ~0x3);
        sceKernelCpuResumeIntrWithSync(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine sceDmacplus_driver_47D400CB - Address 0x000065F8 */
s32 sceDmacplus_driver_47D400CB(s32 mode, u32 *errRegs)
{
    s32 ret;
    u32 bits;

    switch (mode) {
    case 0:
        ret = sceKernelWaitEventFlag(g_dmacplusSc2Me.eventId, 0x3, SCE_KERNEL_EW_OR, &bits, NULL);
        break;
    case 1:
        ret = sceKernelPollEventFlag(g_dmacplusSc2Me.eventId, 0x3, SCE_KERNEL_EW_OR, &bits);
        if (ret == (s32)SCE_ERROR_KERNEL_EVENT_FLAG_POLL_FAILED)
            return 1;
        break;
    default:
        return SCE_ERROR_INVALID_MODE;
    }

    if (ret >= 0 && (bits & 0x2)) {
        if (errRegs != NULL) {
            errRegs[0] = g_dmacplusSc2Me.errRegs[0];
            errRegs[1] = g_dmacplusSc2Me.errRegs[1];
            errRegs[2] = g_dmacplusSc2Me.errRegs[2];
            errRegs[3] = g_dmacplusSc2Me.errRegs[3];
        }
        g_dmacplusStatus.flags &= ~0x4;
        ret = -1;
    }

    return ret;
}

/* Subroutine dmacplusSc2MeInit - Address 0x000066E4 */
static s32 dmacplusSc2MeInit(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    g_dmacplusStatus.flags &= ~0x4;
    g_dmacplusSc2Me.eventId = sceKernelCreateEventFlag("SceDmacplusSc2Me", SCE_KERNEL_EA_MULTI | 0x1, 1, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 5, dmacplusSc2MeErrorIntrHandler, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 4, dmacplusSc2MeEndIntrHandler, NULL);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 5);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 4);
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine dmacplusSc2MeEnd - Address 0x00006790 */
static s32 dmacplusSc2MeEnd(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    HW(0xBC800190) = 0;
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 5);
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 4);
    sceKernelDeleteEventFlag(g_dmacplusSc2Me.eventId);
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine dmacplusSc2MeQuerySuspend - Address 0x000067F0 */
static s32 dmacplusSc2MeQuerySuspend(void)
{
    return (g_dmacplusStatus.flags & 0x4) ? -1 : 0;
}

/* Subroutine dmacplusSc2MeSuspend - Address 0x00006808 */
static s32 dmacplusSc2MeSuspend(void)
{
    return 0;
}

/* Subroutine dmacplusSc2MeResume - Address 0x00006810 */
static s32 dmacplusSc2MeResume(void)
{
    return 0;
}

/* Subroutine dmacplusSc2MeErrorIntrHandler - Address 0x00006818 */
static s32 dmacplusSc2MeErrorIntrHandler(void)
{
    HW(0xBC800190) &= ~0x1;
    g_dmacplusSc2Me.errRegs[0] = HW(0xBC800180);
    g_dmacplusSc2Me.errRegs[1] = HW(0xBC800184);
    g_dmacplusSc2Me.errRegs[2] = HW(0xBC800188);
    g_dmacplusSc2Me.errRegs[3] = HW(0xBC80018C);
    sceKernelSetEventFlag(g_dmacplusSc2Me.eventId, 0x2);
    return -1;
}

/* Subroutine dmacplusSc2MeEndIntrHandler - Address 0x00006898 */
static s32 dmacplusSc2MeEndIntrHandler(void)
{
    sceKernelSetEventFlag(g_dmacplusSc2Me.eventId, 0x1);
    g_dmacplusStatus.flags &= ~0x4;
    return -1;
}

/* Subroutine sceDmacplus_driver_DBD8526F - Address 0x000068D4 */
s32 sceDmacplus_driver_DBD8526F(u32 dst, u32 src, u32 size)
{
    s32 oldIntr;

    if (size >= 0x1000)
        return SCE_ERROR_INVALID_SIZE;

    oldIntr = sceKernelCpuSuspendIntr();
    if ((g_dmacplusStatus.flags & 0xE) == 0) {
        g_dmacplusStatus.flags |= 0x8;
        HW(0xBC8001A0) = src & 0x1FFFFFFF;
        HW(0xBC8001A4) = dst & 0x1FFFFFFF;
        HW(0xBC8001A8) = 0;
        HW(0xBC8001AC) = size | 0x81909000;
        HW(0xBC8001B0) = 0xC001;
        sceKernelClearEventFlag(g_dmacplusMe2Sc.eventId, ~0x3);
        sceKernelCpuResumeIntrWithSync(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine sceDmacplus_driver_5FCF43BD - Address 0x000069C4 */
s32 sceDmacplus_driver_5FCF43BD(s32 mode, u32 *errRegs)
{
    s32 ret;
    u32 bits;

    switch (mode) {
    case 0:
        ret = sceKernelWaitEventFlag(g_dmacplusMe2Sc.eventId, 0x3, SCE_KERNEL_EW_OR, &bits, NULL);
        break;
    case 1:
        ret = sceKernelPollEventFlag(g_dmacplusMe2Sc.eventId, 0x3, SCE_KERNEL_EW_OR, &bits);
        if (ret == (s32)SCE_ERROR_KERNEL_EVENT_FLAG_POLL_FAILED)
            return 1;
        break;
    default:
        return SCE_ERROR_INVALID_MODE;
    }

    if (ret >= 0 && (bits & 0x2)) {
        if (errRegs != NULL) {
            errRegs[0] = g_dmacplusMe2Sc.errRegs[0];
            errRegs[1] = g_dmacplusMe2Sc.errRegs[1];
            errRegs[2] = g_dmacplusMe2Sc.errRegs[2];
            errRegs[3] = g_dmacplusMe2Sc.errRegs[3];
        }
        g_dmacplusStatus.flags &= ~0x8;
        ret = -1;
    }

    return ret;
}

/* Subroutine dmacplusMe2ScInit - Address 0x00006AB0 */
static s32 dmacplusMe2ScInit(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    g_dmacplusStatus.flags &= ~0x8;
    g_dmacplusMe2Sc.eventId = sceKernelCreateEventFlag("SceDmacplusMe2Sc", SCE_KERNEL_EA_MULTI | 0x1, 1, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 7, dmacplusMe2ScErrorIntrHandler, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 6, dmacplusMe2ScEndIntrHandler, NULL);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 7);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 6);
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine dmacplusMe2ScEnd - Address 0x00006B5C */
static s32 dmacplusMe2ScEnd(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    HW(0xBC8001B0) = 0;
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 7);
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 6);
    sceKernelDeleteEventFlag(g_dmacplusMe2Sc.eventId);
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine dmacplusMe2ScQuerySuspend - Address 0x00006BBC */
static s32 dmacplusMe2ScQuerySuspend(void)
{
    return (g_dmacplusStatus.flags & 0x8) ? -1 : 0;
}

/* Subroutine dmacplusMe2ScSuspend - Address 0x00006BD4 */
static s32 dmacplusMe2ScSuspend(void)
{
    return 0;
}

/* Subroutine dmacplusMe2ScResume - Address 0x00006BDC */
static s32 dmacplusMe2ScResume(void)
{
    return 0;
}

/* Subroutine sceDmacplus_driver_6945F1D3 - Address 0x00006BE4 */
s32 sceDmacplus_driver_6945F1D3(SceDmacplusLli *lli)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    if ((g_dmacplusStatus.flags & 0xE) == 0) {
        g_dmacplusStatus.flags |= 0x8;
        HW(0xBC8001A0) = lli->src;
        HW(0xBC8001A4) = lli->dst;
        HW(0xBC8001A8) = lli->next;
        HW(0xBC8001AC) = lli->ctrl;
        HW(0xBC8001B0) = 0xC001;
        sceKernelClearEventFlag(g_dmacplusMe2Sc.eventId, ~0x3);
        sceKernelCpuResumeIntrWithSync(oldIntr);
        return 0;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return SCE_ERROR_BUSY;
}

/* Subroutine dmacplusMe2ScErrorIntrHandler - Address 0x00006CA0 */
static s32 dmacplusMe2ScErrorIntrHandler(void)
{
    HW(0xBC8001B0) &= ~0x1;
    g_dmacplusMe2Sc.errRegs[0] = HW(0xBC8001A0);
    g_dmacplusMe2Sc.errRegs[1] = HW(0xBC8001A4);
    g_dmacplusMe2Sc.errRegs[2] = HW(0xBC8001A8);
    g_dmacplusMe2Sc.errRegs[3] = HW(0xBC8001AC);
    sceKernelSetEventFlag(g_dmacplusMe2Sc.eventId, 0x2);
    return -1;
}

/* Subroutine dmacplusMe2ScEndIntrHandler - Address 0x00006D20 */
static s32 dmacplusMe2ScEndIntrHandler(void)
{
    sceKernelSetEventFlag(g_dmacplusMe2Sc.eventId, 0x1);
    g_dmacplusStatus.flags &= ~0x8;
    return -1;
}

/* Subroutine dmacplusSc128Suspend - Address 0x00006D5C */
static s32 dmacplusSc128Suspend(void)
{
    if (g_dmacplusStatus.flags & 0x10) {
        while (1) {
            if (dmacplusSc128GetIntrStatus(8) != 0) {
                dmacplusSc128EndIntrHandler(8, NULL, 0);
                dmacplusSc128AcquireIntr(8);
                break;
            }
            if (dmacplusSc128GetIntrStatus(9) != 0) {
                dmacplusSc128ErrorIntrHandler(9, NULL, 0);
                dmacplusSc128AcquireIntr(9);
                break;
            }
        }
    }

    return 0;
}

/* Subroutine dmacplusSc128EndIntrHandler - Address 0x00006DDC */
static s32 dmacplusSc128EndIntrHandler(s32 subIntrNum __attribute__((unused)), void *arg __attribute__((unused)),
    s32 arg2 __attribute__((unused)))
{
    g_dmacplusStatus.flags &= ~0x10;
    sceKernelSetEventFlag(g_dmacplusSc128.eventId, 0x1);
    sceKernelSignalSema(g_dmacplusSc128.semaId, 1);
    return -1;
}

/* Subroutine dmacplusSc128ErrorIntrHandler - Address 0x00006E30 */
static s32 dmacplusSc128ErrorIntrHandler(s32 subIntrNum __attribute__((unused)), void *arg __attribute__((unused)),
    s32 arg2 __attribute__((unused)))
{
    g_dmacplusSc128.errRegs[0] = HW(0xBC8001C0);
    g_dmacplusSc128.errRegs[1] = HW(0xBC8001C4);
    g_dmacplusSc128.errRegs[2] = HW(0xBC8001C8);
    g_dmacplusSc128.errRegs[3] = HW(0xBC8001CC);
    g_dmacplusStatus.flags &= ~0x10;
    sceKernelSetEventFlag(g_dmacplusSc128.eventId, 0x2);
    return -1;
}

/* Subroutine sceDmacMemcpy - Address 0x00006EB0 */
s32 sceDmacMemcpy(void *dst, const void *src, SceSize size)
{
    return dmacMemcpy(dst, src, size, 0);
}

/* Subroutine sceDmacTryMemcpy - Address 0x00006EB8 */
s32 sceDmacTryMemcpy(void *dst, const void *src, SceSize size)
{
    return dmacMemcpy(dst, src, size, 1);
}

/*
 * The worker of sceDmacMemcpy() and sceDmacTryMemcpy(), at 0x00006EC0 (inside the entry of the latter). The unaligned
 * head and tail are copied by the CPU, the rest goes through the SC128 channel, 48 linked-list items at a time.
 */
static s32 dmacMemcpy(void *dst, const void *src, SceSize size, s32 nonBlock)
{
    u8 buf[sizeof(SceDmacplusLli) * 48 + 64];
    u32 bits;
    SceDmacplusLli *lli;
    u32 srcAddr;
    u32 dstAddr;
    u32 curSrc;
    u32 curDst;
    u32 ctrlBase;
    u32 ctrl;
    u32 chunk;
    u8 *dstPtr;
    const u8 *srcPtr;
    s32 shift;
    s32 burst;
    s32 oldK1;
    s32 oldIntr;
    s32 count;
    s32 lines;
    s32 n;
    s32 i;
    s32 ret = 0;

    if (size == 0)
        return SCE_ERROR_INVALID_SIZE;
    if (dst == NULL || src == NULL)
        return SCE_ERROR_INVALID_POINTER;

    oldK1 = pspShiftK1();
    if (!pspK1DynBufOk(src, size) || !pspK1DynBufOk(dst, size)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    /* Physical addresses, with the uncached bit (0x40000000) set for user memory. */
    srcAddr = ((((u32)src >> 31) ^ 1) << 30) | ((u32)src & 0x1FFFFFFF);
    dstAddr = ((((u32)dst >> 31) ^ 1) << 30) | ((u32)dst & 0x1FFFFFFF);

    /* The widest transfer unit both addresses can be aligned to, up to 16 bytes. */
    shift = pspClz(pspBitrev(((srcAddr ^ dstAddr) & 0xF) | 0x10));
    burst = (0x12333 >> (shift * 4)) & 0x7;
    ctrlBase = 0x0C000000 | (shift << 21) | (shift << 18) | (burst << 15) | (burst << 12);

    /* Uncached pointers for the CPU copies. */
    dstPtr = (u8 *)((u32)dst | ((((s32)dst >> 31) + 2) << 29));
    srcPtr = (const u8 *)((u32)src | ((((s32)src >> 31) + 2) << 29));

    n = srcAddr & ((1 << shift) - 1);
    if (n != 0) {
        n -= 1 << shift;
        size += n;
        srcAddr -= n;
        dstAddr -= n;
        do {
            *dstPtr++ = *srcPtr++;
            n++;
        } while (n != 0);
    }

    n = size & ((1 << shift) - 1);
    if (n != 0) {
        u8 *tailDst;
        const u8 *tailSrc;

        size -= n;
        tailDst = dstPtr + size;
        tailSrc = srcPtr + size;
        for (; n > 0; n--)
            *tailDst++ = *tailSrc++;
    }

    if (size <= 0x100) {
        memcpy(dstPtr, srcPtr, size);
        pspSetK1(oldK1);
        return 0;
    }

    chunk = 0xFFF << shift;
    while (size != 0) {
        curSrc = srcAddr;
        curDst = dstAddr;
        count = 0;
        lli = (SceDmacplusLli *)((((u32)buf | 0x3F) ^ 0x3F) + 0x40);

        /* The first item is written to the registers, the following ones to the list. */
        if (chunk < size) {
            ctrl = ctrlBase | 0xFFF;
            srcAddr += chunk;
            dstAddr += chunk;
            size -= chunk;
            for (i = 0; i < 48; i++) {
                lli[i].src = srcAddr;
                lli[i].dst = dstAddr;
                if (chunk >= size) {
                    lli[i].ctrl = ctrlBase | (size >> shift) | 0x80000000;
                    lli[i].next = 0;
                    size = 0;
                    i++;
                    break;
                }
                if (i == 47) {
                    lli[i].next = 0;
                    lli[i].ctrl = ctrlBase | 0x80000FFF;
                } else {
                    lli[i].next = (u32)&lli[i + 1] & 0x1FFFFFFF;
                    lli[i].ctrl = ctrlBase | 0xFFF;
                }
                srcAddr += chunk;
                dstAddr += chunk;
                size -= chunk;
            }
            count = i;
        } else {
            ctrl = ctrlBase | (size >> shift) | 0x80000000;
            lli = NULL;
            size = 0;
        }

        if (nonBlock != 0)
            ret = sceKernelPollSema(g_dmacplusSc128.semaId, 1);
        else
            ret = sceKernelWaitSema(g_dmacplusSc128.semaId, 1, NULL);
        if (ret < 0) {
            pspSetK1(oldK1);
            return (ret == (s32)SCE_ERROR_KERNEL_SEMA_ZERO) ? (s32)SCE_ERROR_BUSY : ret;
        }

        if (lli != NULL) {
            lines = (count + 3) / 4;
            for (i = 0; i < lines; i++)
                pspCache(0x1A, (u8 *)lli + i * 64);
            if (pspGetCop0Reg24() & 0x1) {
                pspSync();
                pspL2CacheWriteback0(lli, ((count + 3) / 4 - 1) & 0x3F);
            }
        }

        oldIntr = sceKernelCpuSuspendIntr();
        while (g_dmacplusStatus.flags & 0x8000) {
            sceKernelCpuResumeIntr(oldIntr);
            sceDmacplus_driver_BF0DB45E(0, NULL);
            oldIntr = sceKernelCpuSuspendIntr();
        }
        g_dmacplusStatus.flags |= 0x10;
        HW(0xBC8001C0) = curSrc;
        HW(0xBC8001C4) = curDst;
        HW(0xBC8001C8) = (u32)lli & 0x1FFFFFFF;
        HW(0xBC8001CC) = ctrl;
        HW(0xBC8001D0) = 0xC001;
        sceKernelCpuResumeIntrWithSync(oldIntr);

        ret = sceKernelWaitEventFlag(g_dmacplusSc128.eventId, 0x3, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
            &bits, NULL);
        if (ret == 0 && (bits & 0x2)) {
            sceKernelSignalSema(g_dmacplusSc128.semaId, 1);
            ret = SCE_ERROR_INVALID_POINTER;
        }
    }

    pspSetK1(oldK1);
    return ret;
}

/* Subroutine sceDmacplus_driver_B0EC610D - Address 0x000073B8 */
s32 sceDmacplus_driver_B0EC610D(SceDmacplusLli *lli)
{
    s32 ret;
    u32 bits;
    SceDmacplusLli *item;

    ret = sceKernelWaitSema(g_dmacplusSc128.semaId, 1, NULL);
    item = KUNCACHED(lli);
    if (ret >= 0) {
        HW(0xBC8001C0) = item->src;
        HW(0xBC8001C4) = item->dst;
        HW(0xBC8001C8) = item->next;
        HW(0xBC8001CC) = item->ctrl;
        HW(0xBC8001D0) = 0xC001;
        pspSync();
        ret = sceKernelWaitEventFlag(g_dmacplusSc128.eventId, 0x3, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
            &bits, NULL);
        if (ret == 0 && (bits & 0x2)) {
            sceKernelSignalSema(g_dmacplusSc128.semaId, 1);
            ret = SCE_ERROR_INVALID_POINTER;
        }
    }

    return ret;
}

/* Subroutine dmacplusSc128Init - Address 0x000074A0 */
static s32 dmacplusSc128Init(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    g_dmacplusSc128.semaId = sceKernelCreateSema("SceDmacplusSc128", 1, 1, 1, NULL);
    g_dmacplusSc128.eventId = sceKernelCreateEventFlag("SceDmacplusSc128", SCE_KERNEL_EA_MULTI | 0x1, 0, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 8, dmacplusSc128EndIntrHandler, NULL);
    sceKernelRegisterSubIntrHandler(SCE_DMACPLUS_INT, 9, dmacplusSc128ErrorIntrHandler, NULL);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 8);
    sceKernelEnableSubIntr(SCE_DMACPLUS_INT, 9);
    sceKernelCpuResumeIntr(oldIntr);
    return 0;
}

/* Subroutine dmacplusSc128End - Address 0x0000756C */
static s32 dmacplusSc128End(void)
{
    s32 oldIntr;

    oldIntr = sceKernelCpuSuspendIntr();
    HW(0xBC8001D0) = 0;
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 8);
    sceKernelReleaseSubIntrHandler(SCE_DMACPLUS_INT, 9);
    sceKernelDeleteSema(g_dmacplusSc128.semaId);
    sceKernelDeleteEventFlag(g_dmacplusSc128.eventId);
    sceKernelCpuResumeIntr(oldIntr);
    return 0;
}

/* Subroutine dmacplusSc128QuerySuspend - Address 0x000075E0 */
static s32 dmacplusSc128QuerySuspend(void)
{
    return 0;
}

/* Subroutine dmacplusSc128Resume - Address 0x000075E8 */
static s32 dmacplusSc128Resume(void)
{
    return 0;
}
