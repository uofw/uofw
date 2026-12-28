/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, sysreg: init, Tachyon version, fuses, USB I/O users, PLL, clock selects and the sysreg interrupt. */

#include <common_imp.h>
#include <interruptman.h>
#include <lowio_sysreg.h>
#include <sysmem_sysevent.h>

#include "lowio_int.h"

static s32 sysregSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static s32 sysregUsbIoAcquire(s32 no);
static s32 sysregUsbIoRelease(s32 no);
static s32 sysregIntrHandler(s32 intrNum, void *arg, s32 arg2);
static s32 sysregSubIntrEnable(s32 intrNum, s32 subIntrNum);
static s32 sysregSubIntrDisable(s32 intrNum, s32 subIntrNum);
static s32 sysregSubIntrSuspend(s32 intrNum, s32 subIntrNum, s32 *oldState);
static s32 sysregSubIntrResume(s32 intrNum, s32 subIntrNum, s32 state);
static s32 sysregSubIntrIsOccurred(s32 intrNum, s32 subIntrNum);

/* PLL output frequencies in MHz, indexed by the low 4 bits of the PLL select register. */
static const f32 g_pllFrequencyTable[16] = { /* 0xC1B8 */
    37.0f, 148.0f, 190.28572f, 222.0f, 266.4f, 333.0f, 0.0f, 0.0f,
    18.5f, 74.0f, 95.14286f, 111.0f, 133.2f, 166.5f, 0.0f, 0.0f
};

static SceIntrCb g_sysregSubIntrCb = { /* 0xC1F8 */
    .size = sizeof(SceIntrCb),
    .cbRelAfter = sysregSubIntrDisable,
    .cbEnable = sysregSubIntrEnable,
    .cbDisable = sysregSubIntrDisable,
    .cbSuspend = sysregSubIntrSuspend,
    .cbResume = sysregSubIntrResume,
    .cbIsOccured = sysregSubIntrIsOccurred
};

/* Option of the sysreg interrupt: size, number of sub interrupts, sub interrupt callbacks. */
static SceIntrHandler g_sysregIntrOpt = { sizeof(SceIntrHandler), 0x20, &g_sysregSubIntrCb }; /* 0xC224 */

static SceSysEventHandler g_sysregSysEvent = { /* 0xC600 */
    .size = sizeof(SceSysEventHandler),
    .name = "SceSysreg",
    .typeMask = 0x00FFFF00,
    .handler = sysregSysEventHandler
};

static s32 g_tachyonVersion = -1;                           /* 0xC640 */
static u8 g_usbIoUsers;                                     /* 0xC810 */
static f32 g_pllFrequency;                                  /* 0xC814 */
static struct {
    u32 mask;   /* 0xC818: enabled sub interrupts */
    u32 next;   /* 0xC81C: rotation of the handler's search */
} g_sysregSubIntr;

/* Subroutine sysregInit - Address 0x00001718 */
s32 sysregInit(void)
{
    sceKernelUnregisterSysEventHandler(&g_sysregSysEvent);
    sceSysregIntrInit();
    sceSysregPllUpdateFrequency();
    sceKernelRegisterSysEventHandler(&g_sysregSysEvent);
    return 0;
}

/* Subroutine sysregEnd - Address 0x00001760 */
s32 sysregEnd(void)
{
    sceSysregIntrEnd();
    return 0;
}

/* Subroutine sysregSysEventHandler - Address 0x00001780 */
static s32 sysregSysEventHandler(s32 eventId __attribute__((unused)), char *eventName __attribute__((unused)),
                                 void *param __attribute__((unused)), s32 *result __attribute__((unused)))
{
    return 0;
}

/* Subroutine sceSysreg_driver_4841B2D2 - Address 0x00001788 */
s32 sceSysreg_driver_4841B2D2(s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC10003C);
    s32 wasSet = val & 0x1;

    if (set)
        val |= 0x1;
    else
        val &= ~0x1;
    HW(0xBC10003C) = val;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return wasSet;
}

/* Subroutine sceSysregDoTimerEvent - Address 0x000017E0 */
s32 sceSysregDoTimerEvent(u32 no, u32 mode)
{
    s32 oldIntr;
    u32 val;

    if (no >= 2)
        return SCE_ERROR_INVALID_INDEX;
    if (mode >= 4)
        return SCE_ERROR_INVALID_MODE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC10003C);
    switch (mode) {
    case 0:
        HW(0xBC10003C) = val & ~(1 << no);
        break;
    case 1:
        HW(0xBC10003C) = val | (1 << no);
        break;
    case 2:
        HW(0xBC10003C) = val | (1 << no);
        HW(0xBC10003C) = val & ~(1 << no);
        break;
    case 3:
        HW(0xBC10003C) = val & ~(1 << no);
        HW(0xBC10003C) = val | (1 << no);
        break;
    }
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine sceSysregSetAwEdramSize - Address 0x000018C8 */
s32 sceSysregSetAwEdramSize(s32 size)
{
    s32 oldIntr;
    u32 val;
    s32 oldSize;

    if (sceSysregGetTachyonVersion() <= 0x4FFFFF)
        return 0;

    oldIntr = sceKernelCpuSuspendIntr();
    pspSync();
    val = HW(0xBC100040);
    oldSize = (val >> 8) & 0x1;
    if (size)
        val |= 0x100;
    else
        val &= ~0x100;
    HW(0xBC100040) = val;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return oldSize;
}

/* Subroutine sceSysregGetTachyonVersion - Address 0x00001950 */
s32 sceSysregGetTachyonVersion(void)
{
    s32 ver = g_tachyonVersion;

    if (ver == -1) {
        s32 oldIntr = sceKernelCpuSuspendIntr();
        u32 val = HW(0xBC100040) & 0xFF000000;

        ver = 0x100000;
        if (val != 0)
            ver = val >> 8;
        g_tachyonVersion = ver;
        sceKernelCpuResumeIntr(oldIntr);
    }
    return ver;
}

/* Subroutine sceSysreg_driver_15786501 - Address 0x000019C0 */
s32 sceSysreg_driver_15786501(void)
{
    s32 ver = sceSysregGetTachyonVersion();

    if (ver > 0x4FFFFF) {
        if (ver <= 0x7FFFFF)
            return sysregUsbIoAcquire(1);
        return sysregIo80000000Enable();
    }
    return SCE_ERROR_NOT_SUPPORTED;
}

/* Subroutine sceSysreg_driver_80944C8A - Address 0x00001A20 */
s32 sceSysreg_driver_80944C8A(void)
{
    s32 ver = sceSysregGetTachyonVersion();

    if (ver > 0x4FFFFF) {
        if (ver <= 0x7FFFFF)
            return sysregUsbIoRelease(1);
        return sysregIo80000000Disable();
    }
    return SCE_ERROR_NOT_SUPPORTED;
}

/* Subroutine sceSysreg_driver_4E5C86AA - Address 0x00001A80 */
s32 sceSysreg_driver_4E5C86AA(void)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC10003C);

    HW(0xBC10003C) = val ^ 0x1;
    pspSync();
    HW(0xBC10003C) = val;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return 0;
}

/* Subroutine sceSysregSetMasterPriv - Address 0x00001AC4 */
s32 sceSysregSetMasterPriv(s32 bits, s32 set)
{
    u32 val;

    pspSync();
    val = HW(0xBC000044);
    if (set)
        val |= bits;
    else
        val &= ~bits;
    HW(0xBC000044) = val;
    pspSync();
    return 0;
}

/* Subroutine sceSysregGetFuseId - Address 0x00001AF4 */
u64 sceSysregGetFuseId(void)
{
    u32 low = HW(0xBC100090);
    u32 high = HW(0xBC100094);

    return ((u64)high << 32) | low;
}

/* Subroutine sceSysregGetFuseConfig - Address 0x00001B18 */
u32 sceSysregGetFuseConfig(void)
{
    return HW(0xBC100098);
}

/* Subroutine sceSysreg_driver_6F3B6D7D - Address 0x00001B28 */
s32 sceSysreg_driver_6F3B6D7D(void)
{
    if (sceSysregGetTachyonVersion() <= 0x7FFFFF)
        return sysregUsbIoAcquire(0);
    return sysregIo8000Enable();
}

/* Subroutine sceSysreg_driver_87B61303 - Address 0x00001B70 */
s32 sceSysreg_driver_87B61303(void)
{
    if (sceSysregGetTachyonVersion() <= 0x7FFFFF)
        return sysregUsbIoRelease(0);
    return sysregIo8000Disable();
}

/* Subroutine sysregUsbIoAcquire - Address 0x00001BB8 */
static s32 sysregUsbIoAcquire(s32 no)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    s32 wasUsed = (g_usbIoUsers >> no) & 0x1;

    if (g_usbIoUsers == 0)
        sceSysregUsbIoEnable();
    g_usbIoUsers |= 1 << no;
    sceKernelCpuResumeIntr(oldIntr);
    return wasUsed;
}

/* Subroutine sysregUsbIoRelease - Address 0x00001C3C */
static s32 sysregUsbIoRelease(s32 no)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    s32 wasUsed = (g_usbIoUsers >> no) & 0x1;

    g_usbIoUsers &= ~(1 << no);
    if (g_usbIoUsers == 0)
        sceSysregUsbIoDisable();
    sceKernelCpuResumeIntr(oldIntr);
    return wasUsed;
}

/* Subroutine sceSysregPllGetBaseFrequency - Address 0x00001CB8 */
f32 sceSysregPllGetBaseFrequency(void)
{
    return 37.0f;
}

/* Subroutine sceSysregPllUpdateFrequency - Address 0x00001CC4 */
s32 sceSysregPllUpdateFrequency(void)
{
    g_pllFrequency = g_pllFrequencyTable[HW(0xBC100068) & 0xF];
    return 0;
}

/* Subroutine sceSysregPllGetFrequency - Address 0x00001CF8 */
f32 sceSysregPllGetFrequency(void)
{
    return g_pllFrequency;
}

/* Subroutine sceSysregPllGetOutSelect - Address 0x00001D04 */
s32 sceSysregPllGetOutSelect(void)
{
    return HW(0xBC100068) & 0xF;
}

/* Subroutine sceSysregPllSetOutSelect - Address 0x00001D18 */
s32 sceSysregPllSetOutSelect(s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;

    if (sel < 0 || (sel & 0x7) >= 6)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC100068);
    oldSel = val & 0xF;
    HW(0xBC100068) = (val & ~0xF) | sel | 0x80;
    g_pllFrequency = g_pllFrequencyTable[HW(0xBC100068) & 0xF];
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregMsifClkSelect - Address 0x00001DC0 */
s32 sceSysregMsifClkSelect(u32 no, u32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;
    s32 shift;

    if (no >= 2)
        return SCE_ERROR_INVALID_INDEX;
    if (sel >= 3)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    shift = no * 2;
    val = HW(0xBC10005C);
    oldSel = (val >> shift) & 0x3;
    HW(0xBC10005C) = (val & ~(0x3 << shift)) | (sel << shift);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregMsifDelaySelect - Address 0x00001E5C */
s32 sceSysregMsifDelaySelect(u32 no, u32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;
    s32 shift;

    if (no >= 2)
        return SCE_ERROR_INVALID_INDEX;
    if (sel >= 8)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    shift = no * 4;
    val = HW(0xBC000050);
    oldSel = (val >> shift) & 0x7;
    HW(0xBC000050) = (val & ~(0x7 << shift)) | (sel << shift);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysreg_driver_C2F3061F - Address 0x00001EF8 */
s32 sceSysreg_driver_C2F3061F(u32 no, u32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;
    s32 shift;

    if (no >= 2)
        return SCE_ERROR_INVALID_INDEX;
    if (sel >= 4)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    shift = no * 2 + 10;
    val = HW(0xBC10005C);
    oldSel = (val >> shift) & 0x3;
    HW(0xBC10005C) = (val & ~(0x3 << shift)) | (sel << shift);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregApbTimerClkSelect - Address 0x00001F98 */
s32 sceSysregApbTimerClkSelect(s32 no, s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;
    s32 shift;

    if ((u32)no >= 4)
        return SCE_ERROR_INVALID_INDEX;
    if ((u32)sel >= 8)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    shift = no * 4;
    val = HW(0xBC100060);
    oldSel = (val >> shift) & 0x7;
    HW(0xBC100060) = (val & ~(0x7 << shift)) | (sel << shift);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregAudioClkSelect - Address 0x00002034 */
s32 sceSysregAudioClkSelect(s32 no, s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;
    s32 shift;

    if ((u32)no >= 2)
        return SCE_ERROR_INVALID_INDEX;
    if ((u32)sel >= 2)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    shift = no + 16;
    val = HW(0xBC100060);
    oldSel = (val >> shift) & 0x1;
    HW(0xBC100060) = (val & ~(0x1 << shift)) | (sel << shift);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregSpiClkSelect - Address 0x000020D0 */
s32 sceSysregSpiClkSelect(s32 no, s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;
    s32 shift;

    if ((u32)no >= 6)
        return SCE_ERROR_INVALID_INDEX;
    if ((u32)sel >= 8)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    shift = no * 4;
    val = HW(0xBC100064);
    oldSel = (val >> shift) & 0x7;
    HW(0xBC100064) = (val & ~(0x7 << shift)) | (sel << shift);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysreg_driver_9746F3B2 - Address 0x0000216C */
s32 sceSysreg_driver_9746F3B2(s32 no, s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;

    if ((u32)(sel - 1) >= 3)
        return SCE_ERROR_INVALID_INDEX;
    if (sel == 3)
        sel = 0;

    if (sceSysregGetTachyonVersion() <= 0x7FFFFF) {
        if ((u32)no >= 2)
            return SCE_ERROR_INVALID_INDEX;
    } else {
        if ((u32)no >= 3)
            return SCE_ERROR_INVALID_INDEX;
        if (no == 2) {
            if (sel != 1)
                return SCE_ERROR_INVALID_INDEX;
            no = 0;
            sel = 3;
        }
    }

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC100060);
    oldSel = (val >> 20) & 0x7;
    if (oldSel == 3)
        oldSel = 1;
    if (oldSel == 0)
        oldSel = 3;
    if ((sceSysregGetTachyonVersion() & 0xFFE00000) == 0x800000 && sel == 3) {
        if (HW(0xBC100100) & 0x1)
            HW(0xBC100100) &= ~0x1;
    }
    HW(0xBC100060) = (val & ~0x700000) | (no << 22) | (sel << 20);
    if ((sceSysregGetTachyonVersion() & 0xFFE00000) == 0x800000) {
        if (sel != 3 && !(HW(0xBC1000E8) & 0xAAA) && !(HW(0xBC100058) & 0x2000000) && !(HW(0xBC100100) & 0x1))
            HW(0xBC100100) |= 0x1;
    }
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysreg_driver_434E8AF1 - Address 0x00002340 */
s32 sceSysreg_driver_434E8AF1(s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;

    if ((u32)(sel + 1) >= 3)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC100060);
    oldSel = (val >> 24) & 0x1;
    if (sel == 1) {
        if (HW(0xBC100100) & 0x1)
            HW(0xBC100100) &= ~0x1;
    }
    if (sel >= 0)
        HW(0xBC100060) = (val & ~0x1000000) | (sel << 24);
    if (sel != 1 && !(HW(0xBC1000E8) & 0xAAA) && (HW(0xBC100060) & 0x300000) != 0x300000
        && !(HW(0xBC100100) & 0x1))
        HW(0xBC100100) |= 0x1;
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysreg_driver_6596EBC3 - Address 0x00002450 */
s32 sceSysreg_driver_6596EBC3(u32 no, u32 mode)
{
    s32 oldIntr;
    u32 val;
    s32 oldMode;
    s32 shift;

    if (no >= 6)
        return SCE_ERROR_INVALID_INDEX;
    if (mode >= 3)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC1000E8);
    shift = no * 2;
    oldMode = (val >> shift) & 0x3;
    if (mode == 2) {
        if (HW(0xBC100100) & 0x1)
            HW(0xBC100100) &= ~0x1;
    }
    val = (val & ~(0x3 << shift)) | (mode << shift);
    HW(0xBC1000E8) = val;
    if (!(val & 0xAAA) && (HW(0xBC100060) & 0x300000) != 0x300000 && !(HW(0xBC100060) & 0x1000000)
        && !(HW(0xBC100100) & 0x1))
        HW(0xBC100100) |= 0x1;
    sceKernelCpuResumeIntr(oldIntr);
    return oldMode;
}

/* Subroutine sceSysregAtaClkSelect - Address 0x00002584 */
s32 sceSysregAtaClkSelect(u32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;

    if (sel >= 3)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC10005C);
    oldSel = (val >> 4) & 0x3;
    HW(0xBC10005C) = (val & ~0x30) | (sel << 4);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregAtahddClkSelect - Address 0x000025F0 */
s32 sceSysregAtahddClkSelect(u32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;

    if (sel >= 3)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC10005C);
    oldSel = (val >> 8) & 0x3;
    HW(0xBC10005C) = (val & ~0x300) | (sel << 8);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregAudioClkoutClkSelect - Address 0x0000265C */
s32 sceSysregAudioClkoutClkSelect(s32 sel)
{
    s32 oldIntr;
    u32 val;
    s32 oldSel;

    if ((u32)sel >= 2)
        return SCE_ERROR_INVALID_VALUE;

    oldIntr = sceKernelCpuSuspendIntr();
    val = HW(0xBC100060);
    oldSel = (val >> 18) & 0x1;
    HW(0xBC100060) = (val & ~0x40000) | (sel << 18);
    sceKernelCpuResumeIntr(oldIntr);
    return oldSel;
}

/* Subroutine sceSysregRequestIntr - Address 0x000026C8 */
s32 sceSysregRequestIntr(u32 cpu, u32 intr)
{
    if (intr >= 32 || cpu >= 2)
        return SCE_ERROR_INVALID_INDEX;

    sceSysreg_driver_554E97F7((u32 *)(0xBFC00400 + cpu * 4), 0, 1 << intr);
    if (cpu != (u32)pspCop0StateGet(COP0_STATE_CPUID))
        sceSysregInterruptToOther();
    return 0;
}

/* Subroutine sceSysregIntrInit - Address 0x00002744 */
s32 sceSysregIntrInit(void)
{
    sceKernelRegisterIntrHandler(SCE_MECODEC_INT, 2, sysregIntrHandler, NULL, &g_sysregIntrOpt);
    sceKernelEnableIntr(SCE_MECODEC_INT);
    return 0;
}

/* Subroutine sceSysregIntrEnd - Address 0x00002784 */
s32 sceSysregIntrEnd(void)
{
    sceKernelReleaseIntrHandler(SCE_MECODEC_INT);
    return 0;
}

/* Subroutine sceSysreg_driver_BE1FF8BD - Address 0x000027A4 */
s32 sceSysreg_driver_BE1FF8BD(u32 intr)
{
    s32 oldIntr;
    s32 wasSet;
    u32 mask;

    if (intr >= 32)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    mask = g_sysregSubIntr.mask;
    wasSet = (mask >> intr) & 0x1;
    g_sysregSubIntr.mask = mask | (1 << intr);
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysreg_driver_BD7B035B - Address 0x0000280C */
s32 sceSysreg_driver_BD7B035B(u32 intr)
{
    s32 oldIntr;
    s32 wasSet;
    u32 mask;

    if (intr >= 32)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    mask = g_sysregSubIntr.mask;
    wasSet = (mask >> intr) & 0x1;
    g_sysregSubIntr.mask = mask & ~(1 << intr);
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysreg_driver_20B1D0A9 - Address 0x00002878 */
s32 sceSysreg_driver_20B1D0A9(u32 cpu, u32 intr)
{
    u32 val;

    if (intr >= 32 || cpu >= 2)
        return SCE_ERROR_INVALID_INDEX;

    val = sceSysreg_driver_554E97F7((u32 *)(0xBFC00400 + cpu * 4), ~(1 << intr), 0);
    return (val >> intr) & 0x1;
}

/* Subroutine sysregIntrHandler - Address 0x000028F0 */
static s32 sysregIntrHandler(s32 intrNum, void *arg __attribute__((unused)), s32 arg2)
{
    u32 *reg = (u32 *)(0xBFC00400 + pspCop0StateGet(COP0_STATE_CPUID) * 4);
    u32 pending = sceSysreg_driver_1E62714E(reg) & g_sysregSubIntr.mask;

    if (pending != 0) {
        /* Start the search at the sub interrupt following the last one handled. */
        u32 next = g_sysregSubIntr.next;
        u32 rotated = (pending >> next) | (pending << (32 - next));
        s32 subIntrNum = (next - pspClz(rotated) + 31) & 0x1F;

        sceSysreg_driver_554E97F7(reg, ~(1 << subIntrNum), 0);
        g_sysregSubIntr.next = (g_sysregSubIntr.next + 1) & 0x1F;
        sceKernelCallSubIntrHandler(intrNum, subIntrNum, subIntrNum, arg2);
    }
    return -1;
}

/* Subroutine sysregSubIntrEnable - Address 0x000029C4 */
static s32 sysregSubIntrEnable(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    g_sysregSubIntr.mask |= 1 << subIntrNum;
    return 0;
}

/* Subroutine sysregSubIntrDisable - Address 0x000029E4 */
static s32 sysregSubIntrDisable(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    g_sysregSubIntr.mask &= ~(1 << subIntrNum);
    return 0;
}

/* Subroutine sysregSubIntrSuspend - Address 0x00002A08 */
static s32 sysregSubIntrSuspend(s32 intrNum __attribute__((unused)), s32 subIntrNum, s32 *oldState)
{
    u32 bit = 1 << subIntrNum;

    if (oldState != NULL)
        *oldState = (g_sysregSubIntr.mask >> subIntrNum) & 0x1;
    g_sysregSubIntr.mask &= ~bit;
    return 0;
}

/* Subroutine sysregSubIntrResume - Address 0x00002A40 */
static s32 sysregSubIntrResume(s32 intrNum __attribute__((unused)), s32 subIntrNum, s32 state)
{
    g_sysregSubIntr.mask |= state << subIntrNum;
    return 0;
}

/* Subroutine sysregSubIntrIsOccurred - Address 0x00002A5C */
static s32 sysregSubIntrIsOccurred(s32 intrNum __attribute__((unused)), s32 subIntrNum)
{
    u32 val = sceSysreg_driver_1E62714E((u32 *)(0xBFC00400 + pspCop0StateGet(COP0_STATE_CPUID) * 4));

    return (val >> subIntrNum) & 0x1;
}
