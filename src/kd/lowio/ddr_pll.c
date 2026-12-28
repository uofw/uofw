/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, DDR: init/end and the PLL clock change. */

#include <common_imp.h>
#include <dmacman.h>
#include <interruptman.h>
#include <lowio_ddr.h>
#include <lowio_sysreg.h>
#include <sysmem_sysclib.h>
#include <sysmem_utils_kernel.h>

#include "lowio_int.h"

/* ddr_sp.S: the PLL change code, run from a copy at DDR_PLL_STUB_ADDR. */
extern u8 ddrChangePllStub[];
extern u8 ddrChangePllStubEnd[];

#define DDR_PLL_STUB_ADDR 0xBFC00C00

typedef void (*DdrChangePllFunc)(u32 pllOutSelect, s32 arg1, s32 param, s32 arg3, s32 arg4, const u32 *pattern);

static const u32 g_ddrPllPattern[16] __attribute__((aligned(64))) = { /* 0xC5C0 */
    0x00000000, 0xFFFFFFFF, 0x55555555, 0xAAAAAAAA,
    0x00000000, 0xFFFFFFFF, 0x55555555, 0xAAAAAAAA,
    0x00000000, 0xFFFFFFFF, 0x55555555, 0xAAAAAAAA,
    0x00000000, 0xFFFFFFFF, 0x55555555, 0xAAAAAAAA
};

static s32 g_ddrPllOutSelect = -1;  /* 0xC7C4 */

/* Per PLL output select: the value of sceDdr_driver_95B9A692() saved when switching away from it. */
static s32 g_ddrPllParam[16] = { /* 0xC7C8 */
    -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1,
};

/* Subroutine ddrInit - Address 0x0000B014 */
s32 ddrInit(void)
{
    ddrSetup();
    memcpy((void *)DDR_PLL_STUB_ADDR, ddrChangePllStub, ddrChangePllStubEnd - ddrChangePllStub);
    sceKernelDmaRegisterDdrFlush((s32 (*)(s32))sceDdrFlush);
    return 0;
}

/* Subroutine ddrEnd - Address 0x0000B060 */
s32 ddrEnd(void)
{
    sceKernelDmaRegisterDdrFlush(NULL);
    ddrRelease();
    return 0;
}

/* Subroutine sceDdrChangePllClock - Address 0x0000B088 */
s32 sceDdrChangePllClock(u32 pllOutSelect)
{
    s32 ret = SCE_ERROR_INVALID_VALUE;
    s32 oldIntr;
    s32 param;
    s32 prot;
    s32 mask;

    if ((pllOutSelect | 8) < 14) {
        oldIntr = sceKernelCpuSuspendIntr();

        if (g_ddrPllOutSelect >= 0)
            g_ddrPllParam[g_ddrPllOutSelect] = sceDdr_driver_95B9A692();

        g_ddrPllOutSelect = pllOutSelect;
        param = g_ddrPllParam[pllOutSelect];
        sceKernelDcacheWritebackAll();

        prot = HW(0xBC000044);
        HW(0xBC000044) = prot & 0xC000FFFF;

        HW(0xBC100068); /* read and discarded */
        mask = 0xF;
        if (HW(0xBC10004C) & 4)
            mask = 5;
        sceDdrFlush(mask);

        ((DdrChangePllFunc)DDR_PLL_STUB_ADDR)(pllOutSelect, 3, param, 8, 10, g_ddrPllPattern);

        HW(0xBC000044) = prot;
        sceSysregPllUpdateFrequency();
        sceKernelCpuResumeIntrWithSync(oldIntr);
        ret = 0;
    }

    return ret;
}

/* 0x0000B2CC is the import stub sceKernelUnregisterSysEventHandler: nothing to write. */
