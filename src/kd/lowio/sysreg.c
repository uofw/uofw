/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, sysreg: resets, bus clocks, clocks, I/O enables and related system registers (0xBC100000). */

#include <common_imp.h>
#include <interruptman.h>
#include <lowio_sysreg.h>

#include "lowio_int.h"

SCE_MODULE_INFO("sceLowIO_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
    | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 2);
SCE_SDK_VERSION(SDK_VERSION);

static s32 sysregResetControl(u32 mask, s32 set);
static s32 sysregBusClockControl(u32 mask, s32 set);
static s32 sysregClk1Control(u32 mask, s32 set);
static s32 sysregClk2Control(u32 mask, s32 set);
static s32 sysregUsbClkSourceControl(s32 flags);
static s32 sysregUsbClkFieldControl(u32 mask, s32 set);
static s32 sysregIoControl(u32 mask, s32 set);
static s32 sysregGpioIoControl(u32 mask, s32 set);
static s32 sysregReg74NibbleControl(s32 no, s32 set, u32 mask);
static s32 sysregReg74Control(u32 mask, s32 set);

/* Subroutine sceSysregTopResetEnable - Address 0x00000000 */
s32 sceSysregTopResetEnable(void)
{
    return sysregResetControl(0x1, 1);
}

/* Subroutine sceSysregScResetEnable - Address 0x0000000C */
s32 sceSysregScResetEnable(void)
{
    return sysregResetControl(0x2, 1);
}

/* Subroutine sceSysregMeResetEnable - Address 0x00000018 */
s32 sceSysregMeResetEnable(void)
{
    return sysregResetControl(0x4, 1);
}

/* Subroutine sceSysregMeResetDisable - Address 0x00000024 */
s32 sceSysregMeResetDisable(void)
{
    return sysregResetControl(0x4, 0);
}

/* Subroutine sceSysregAwResetEnable - Address 0x00000030 */
s32 sceSysregAwResetEnable(void)
{
    return sysregResetControl(0x8, 1);
}

/* Subroutine sceSysregAwResetDisable - Address 0x0000003C */
s32 sceSysregAwResetDisable(void)
{
    return sysregResetControl(0x8, 0);
}

/* Subroutine sceSysregVmeResetEnable - Address 0x00000048 */
s32 sceSysregVmeResetEnable(void)
{
    return sysregResetControl(0x10, 1);
}

/* Subroutine sceSysregVmeResetDisable - Address 0x00000054 */
s32 sceSysregVmeResetDisable(void)
{
    return sysregResetControl(0x10, 0);
}

/* Subroutine sceSysregAvcResetEnable - Address 0x00000060 */
s32 sceSysregAvcResetEnable(void)
{
    return sysregResetControl(0x20, 1);
}

/* Subroutine sceSysregAvcResetDisable - Address 0x0000006C */
s32 sceSysregAvcResetDisable(void)
{
    return sysregResetControl(0x20, 0);
}

/* Subroutine sceSysregUsbResetEnable - Address 0x00000078 */
s32 sceSysregUsbResetEnable(void)
{
    return sysregResetControl(0x40, 1);
}

/* Subroutine sceSysregUsbResetDisable - Address 0x00000084 */
s32 sceSysregUsbResetDisable(void)
{
    return sysregResetControl(0x40, 0);
}

/* Subroutine sceSysregAtaResetEnable - Address 0x00000090 */
s32 sceSysregAtaResetEnable(void)
{
    return sysregResetControl(0x80, 1);
}

/* Subroutine sceSysregAtaResetDisable - Address 0x0000009C */
s32 sceSysregAtaResetDisable(void)
{
    return sysregResetControl(0x80, 0);
}

/* Subroutine sceSysregMsifResetEnable - Address 0x000000A8 */
s32 sceSysregMsifResetEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregResetControl(0x100 << no, 1);
}

/* Subroutine sceSysregMsifResetDisable - Address 0x000000D4 */
s32 sceSysregMsifResetDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregResetControl(0x100 << no, 0);
}

/* Subroutine sceSysregKirkResetEnable - Address 0x00000100 */
s32 sceSysregKirkResetEnable(void)
{
    return sysregResetControl(0x400, 1);
}

/* Subroutine sceSysregKirkResetDisable - Address 0x0000010C */
s32 sceSysregKirkResetDisable(void)
{
    return sysregResetControl(0x400, 0);
}

/* Subroutine sceSysregAtahddResetEnable - Address 0x00000118 */
s32 sceSysregAtahddResetEnable(void)
{
    return sysregResetControl(0x1000, 1);
}

/* Subroutine sceSysregAtahddResetDisable - Address 0x00000124 */
s32 sceSysregAtahddResetDisable(void)
{
    return sysregResetControl(0x1000, 0);
}

/* Subroutine sceSysregUsbhostResetEnable - Address 0x00000130 */
s32 sceSysregUsbhostResetEnable(void)
{
    return sysregResetControl(0x2000, 1);
}

/* Subroutine sceSysregUsbhostResetDisable - Address 0x0000013C */
s32 sceSysregUsbhostResetDisable(void)
{
    return sysregResetControl(0x2000, 0);
}

/* Subroutine sceSysreg_driver_C6C75585 - Address 0x00000148 */
s32 sceSysreg_driver_C6C75585(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregResetControl(0x4000 << no, 1);
}

/* Subroutine sceSysreg_driver_0995F8F6 - Address 0x00000174 */
s32 sceSysreg_driver_0995F8F6(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregResetControl(0x4000 << no, 0);
}

/* Subroutine sceSysreg_driver_72887197 - Address 0x000001A0 */
s32 sceSysreg_driver_72887197(void)
{
    return sysregResetControl(0x10000, 1);
}

/* Subroutine sceSysreg_driver_32E02FDF - Address 0x000001AC */
s32 sceSysreg_driver_32E02FDF(void)
{
    return sysregResetControl(0x10000, 0);
}

/* Subroutine sysregResetControl - Address 0x000001B8 */
static s32 sysregResetControl(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC10004C);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC10004C) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysreg_driver_73B3E52D - Address 0x00000210 */
s32 sceSysreg_driver_73B3E52D(void)
{
    return (HW(0xBC10004C) >> 16) & 0x1;
}

/* Subroutine sceSysregMeBusClockEnable - Address 0x00000220 */
s32 sceSysregMeBusClockEnable(void)
{
    return sysregBusClockControl(0x1, 1);
}

/* Subroutine sceSysregMeBusClockDisable - Address 0x0000022C */
s32 sceSysregMeBusClockDisable(void)
{
    return sysregBusClockControl(0x1, 0);
}

/* Subroutine sceSysregAwRegABusClockEnable - Address 0x00000238 */
s32 sceSysregAwRegABusClockEnable(void)
{
    return sysregBusClockControl(0x2, 1);
}

/* Subroutine sceSysregAwRegABusClockDisable - Address 0x00000244 */
s32 sceSysregAwRegABusClockDisable(void)
{
    return sysregBusClockControl(0x2, 0);
}

/* Subroutine sceSysregAwRegBBusClockEnable - Address 0x00000250 */
s32 sceSysregAwRegBBusClockEnable(void)
{
    return sysregBusClockControl(0x4, 1);
}

/* Subroutine sceSysregAwRegBBusClockDisable - Address 0x0000025C */
s32 sceSysregAwRegBBusClockDisable(void)
{
    return sysregBusClockControl(0x4, 0);
}

/* Subroutine sceSysregAwEdramBusClockEnable - Address 0x00000268 */
s32 sceSysregAwEdramBusClockEnable(void)
{
    return sysregBusClockControl(0x8, 1);
}

/* Subroutine sceSysregAwEdramBusClockDisable - Address 0x00000274 */
s32 sceSysregAwEdramBusClockDisable(void)
{
    return sysregBusClockControl(0x8, 0);
}

/* Subroutine sysregDmacplusBusClockEnable - Address 0x00000280 */
s32 sysregDmacplusBusClockEnable(void)
{
    return sysregBusClockControl(0x10, 1);
}

/* Subroutine sysregDmacplusBusClockDisable - Address 0x0000028C */
s32 sysregDmacplusBusClockDisable(void)
{
    return sysregBusClockControl(0x10, 0);
}

/* Subroutine sysregBusClockBit5Enable - Address 0x00000298 */
s32 sysregBusClockBit5Enable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x20 << no, 1);
}

/* Subroutine sysregBusClockBit5Disable - Address 0x000002C4 */
s32 sysregBusClockBit5Disable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x20 << no, 0);
}

/* Subroutine sceSysregKirkBusClockEnable - Address 0x000002F0 */
s32 sceSysregKirkBusClockEnable(void)
{
    return sysregBusClockControl(0x80, 1);
}

/* Subroutine sceSysregKirkBusClockDisable - Address 0x000002FC */
s32 sceSysregKirkBusClockDisable(void)
{
    return sysregBusClockControl(0x80, 0);
}

/* Subroutine sceSysregAtaBusClockEnable - Address 0x00000308 */
s32 sceSysregAtaBusClockEnable(void)
{
    return sysregBusClockControl(0x100, 1);
}

/* Subroutine sceSysregAtaBusClockDisable - Address 0x00000314 */
s32 sceSysregAtaBusClockDisable(void)
{
    return sysregBusClockControl(0x100, 0);
}

/* Subroutine sceSysregUsbBusClockEnable - Address 0x00000320 */
s32 sceSysregUsbBusClockEnable(void)
{
    return sysregBusClockControl(0x200, 1);
}

/* Subroutine sceSysregUsbBusClockDisable - Address 0x0000032C */
s32 sceSysregUsbBusClockDisable(void)
{
    return sysregBusClockControl(0x200, 0);
}

/* Subroutine sceSysregMsifBusClockEnable - Address 0x00000338 */
s32 sceSysregMsifBusClockEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x400 << no, 1);
}

/* Subroutine sceSysregMsifBusClockDisable - Address 0x00000364 */
s32 sceSysregMsifBusClockDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x400 << no, 0);
}

/* Subroutine sceSysregEmcddrBusClockEnable - Address 0x00000390 */
s32 sceSysregEmcddrBusClockEnable(void)
{
    return sysregBusClockControl(0x1000, 1);
}

/* Subroutine sceSysregEmcddrBusClockDisable - Address 0x0000039C */
s32 sceSysregEmcddrBusClockDisable(void)
{
    return sysregBusClockControl(0x1000, 0);
}

/* Subroutine sceSysregEmcsmBusClockEnable - Address 0x000003A8 */
s32 sceSysregEmcsmBusClockEnable(void)
{
    return sysregBusClockControl(0x2000, 1);
}

/* Subroutine sceSysregEmcsmBusClockDisable - Address 0x000003B4 */
s32 sceSysregEmcsmBusClockDisable(void)
{
    return sysregBusClockControl(0x2000, 0);
}

/* Subroutine sceSysregApbBusClockEnable - Address 0x000003C0 */
s32 sceSysregApbBusClockEnable(void)
{
    return sysregBusClockControl(0x4000, 1);
}

/* Subroutine sceSysregApbBusClockDisable - Address 0x000003CC */
s32 sceSysregApbBusClockDisable(void)
{
    return sysregBusClockControl(0x4000, 0);
}

/* Subroutine sceSysregAudioBusClockEnable - Address 0x000003D8 */
s32 sceSysregAudioBusClockEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x8000 << no, 1);
}

/* Subroutine sceSysregAudioBusClockDisable - Address 0x00000404 */
s32 sceSysregAudioBusClockDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x8000 << no, 0);
}

/* Subroutine sceSysregAtahddBusClockEnable - Address 0x00000430 */
s32 sceSysregAtahddBusClockEnable(void)
{
    return sysregBusClockControl(0x20000, 1);
}

/* Subroutine sceSysregAtahddBusClockDisable - Address 0x0000043C */
s32 sceSysregAtahddBusClockDisable(void)
{
    return sysregBusClockControl(0x20000, 0);
}

/* Subroutine sceSysregUsbhostBusClockEnable - Address 0x00000448 */
s32 sceSysregUsbhostBusClockEnable(void)
{
    return sysregBusClockControl(0x40000, 1);
}

/* Subroutine sceSysregUsbhostBusClockDisable - Address 0x00000454 */
s32 sceSysregUsbhostBusClockDisable(void)
{
    return sysregBusClockControl(0x40000, 0);
}

/* Subroutine sceSysreg_driver_3BB0B2C8 - Address 0x00000460 */
s32 sceSysreg_driver_3BB0B2C8(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x80000 << no, 1);
}

/* Subroutine sceSysreg_driver_76E57DC6 - Address 0x0000048C */
s32 sceSysreg_driver_76E57DC6(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregBusClockControl(0x80000 << no, 0);
}

/* Subroutine sysregBusClockControl - Address 0x000004B8 */
static s32 sysregBusClockControl(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100050);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC100050) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysregAtaClkEnable - Address 0x00000510 */
s32 sceSysregAtaClkEnable(void)
{
    return sysregClk1Control(0x1, 1);
}

/* Subroutine sceSysregAtaClkDisable - Address 0x0000051C */
s32 sceSysregAtaClkDisable(void)
{
    return sysregClk1Control(0x1, 0);
}

/* Subroutine sceSysregAtahddClkEnable - Address 0x00000528 */
s32 sceSysregAtahddClkEnable(void)
{
    return sysregClk1Control(0x2, 1);
}

/* Subroutine sceSysregAtahddClkDisable - Address 0x00000534 */
s32 sceSysregAtahddClkDisable(void)
{
    return sysregClk1Control(0x2, 0);
}

/* Subroutine sceSysregUsbhostClkEnable - Address 0x00000540 */
s32 sceSysregUsbhostClkEnable(void)
{
    return sysregClk1Control(0x10000, 1);
}

/* Subroutine sceSysregUsbhostClkDisable - Address 0x0000054C */
s32 sceSysregUsbhostClkDisable(void)
{
    return sysregClk1Control(0x10000, 0);
}

/* Subroutine sceSysregMsifClkEnable - Address 0x00000558 */
s32 sceSysregMsifClkEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk1Control(0x100 << no, 1);
}

/* Subroutine sceSysregMsifClkDisable - Address 0x00000584 */
s32 sceSysregMsifClkDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk1Control(0x100 << no, 0);
}

/* Subroutine sceSysreg_driver_A7C82BDD - Address 0x000005B0 */
s32 sceSysreg_driver_A7C82BDD(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk1Control(0x1000000 << no, 1);
}

/* Subroutine sceSysreg_driver_FF0E07B1 - Address 0x000005DC */
s32 sceSysreg_driver_FF0E07B1(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk1Control(0x1000000 << no, 0);
}

/* Subroutine sceSysregSpiClkEnable - Address 0x00000608 */
s32 sceSysregSpiClkEnable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x1 << no, 1);
}

/* Subroutine sceSysregSpiClkDisable - Address 0x00000634 */
s32 sceSysregSpiClkDisable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x1 << no, 0);
}

/* Subroutine sceSysregUartClkEnable - Address 0x00000660 */
s32 sceSysregUartClkEnable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x40 << no, 1);
}

/* Subroutine sceSysregUartClkDisable - Address 0x0000068C */
s32 sceSysregUartClkDisable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x40 << no, 0);
}

/* Subroutine sceSysregApbTimerClkEnable - Address 0x000006B8 */
s32 sceSysregApbTimerClkEnable(s32 no)
{
    if (no < 0 || no >= 4)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x1000 << no, 1);
}

/* Subroutine sceSysregApbTimerClkDisable - Address 0x000006E4 */
s32 sceSysregApbTimerClkDisable(s32 no)
{
    if (no < 0 || no >= 4)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x1000 << no, 0);
}

/* Subroutine sceSysregAudioClkEnable - Address 0x00000710 */
s32 sceSysregAudioClkEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x10000 << no, 1);
}

/* Subroutine sceSysregAudioClkDisable - Address 0x0000073C */
s32 sceSysregAudioClkDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregClk2Control(0x10000 << no, 0);
}

/* Subroutine sysregLcdcClkEnable - Address 0x00000768 */
s32 sysregLcdcClkEnable(void)
{
    return sysregClk2Control(0x40000, 1);
}

/* Subroutine sysregLcdcClkDisable - Address 0x00000774 */
s32 sysregLcdcClkDisable(void)
{
    return sysregClk2Control(0x40000, 0);
}

/* Subroutine sysregPwmClkEnable - Address 0x00000780 */
s32 sysregPwmClkEnable(void)
{
    return sysregClk2Control(0x80000, 1);
}

/* Subroutine sysregPwmClkDisable - Address 0x0000078C */
s32 sysregPwmClkDisable(void)
{
    return sysregClk2Control(0x80000, 0);
}

/* Subroutine sysregClk2Bit20Enable - Address 0x00000798 */
s32 sysregClk2Bit20Enable(void)
{
    return sysregClk2Control(0x100000, 1);
}

/* Subroutine sysregClk2Bit20Disable - Address 0x000007A4 */
s32 sysregClk2Bit20Disable(void)
{
    return sysregClk2Control(0x100000, 0);
}

/* Subroutine sysregI2cClkEnable - Address 0x000007B0 */
s32 sysregI2cClkEnable(void)
{
    return sysregClk2Control(0x200000, 1);
}

/* Subroutine sysregI2cClkDisable - Address 0x000007BC */
s32 sysregI2cClkDisable(void)
{
    return sysregClk2Control(0x200000, 0);
}

/* Subroutine sceSysregSircsClkEnable - Address 0x000007C8 */
s32 sceSysregSircsClkEnable(void)
{
    return sysregClk2Control(0x400000, 1);
}

/* Subroutine sceSysregSircsClkDisable - Address 0x000007D4 */
s32 sceSysregSircsClkDisable(void)
{
    return sysregClk2Control(0x400000, 0);
}

/* Subroutine sceSysregGpioClkEnable - Address 0x000007E0 */
s32 sceSysregGpioClkEnable(void)
{
    return sysregClk2Control(0x800000, 1);
}

/* Subroutine sceSysregGpioClkDisable - Address 0x000007EC */
s32 sceSysregGpioClkDisable(void)
{
    return sysregClk2Control(0x800000, 0);
}

/* Subroutine sceSysregAudioClkoutClkEnable - Address 0x000007F8 */
s32 sceSysregAudioClkoutClkEnable(void)
{
    return sysregClk2Control(0x1000000, 1);
}

/* Subroutine sceSysregAudioClkoutClkDisable - Address 0x00000804 */
s32 sceSysregAudioClkoutClkDisable(void)
{
    return sysregClk2Control(0x1000000, 0);
}

/* Subroutine sceSysreg_driver_F9C93DD4 - Address 0x00000810 */
s32 sceSysreg_driver_F9C93DD4(void)
{
    return sysregClk2Control(0x2000000, 1);
}

/* Subroutine sceSysreg_driver_B6296512 - Address 0x0000081C */
s32 sceSysreg_driver_B6296512(void)
{
    return sysregClk2Control(0x2000000, 0);
}

/* Subroutine sysregClk1Control - Address 0x00000828 */
static s32 sysregClk1Control(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100054);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC100054) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sysregClk2Control - Address 0x00000880 */
static s32 sysregClk2Control(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100058);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC100058) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysreg_driver_FC0131A7 - Address 0x000008D8 */
s32 sceSysreg_driver_FC0131A7(void)
{
    return sysregUsbClkSourceControl(1);
}

/* Subroutine sceSysreg_driver_C9585F8E - Address 0x000008E0 */
s32 sceSysreg_driver_C9585F8E(void)
{
    return sysregUsbClkSourceControl(0);
}

/* Subroutine sceSysreg_driver_68AE6434 - Address 0x000008E8 */
s32 sceSysreg_driver_68AE6434(void)
{
    return sysregUsbClkSourceControl(3);
}

/* Subroutine sceSysreg_driver_14EB1393 - Address 0x000008F0 */
s32 sceSysreg_driver_14EB1393(void)
{
    return sysregUsbClkSourceControl(2);
}

/*
 * Subroutine sysregUsbClkSourceControl - Address 0x000008F8
 *
 * flags: bit 0 = enable, bit 1 = second clock set. The original returns a stack slot it never writes.
 */
static s32 sysregUsbClkSourceControl(s32 flags)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100054);
    u32 mask1 = 0x90;
    u32 mask2 = 0x10080;

    if ((u32)HW(0xBC100040) >> 31) {
        mask1 = 0x10;
        mask2 = 0x04010010;
    }
    if ((flags >> 1) & 0x1)
        mask1 = mask2;

    if (flags & 0x1)
        val |= mask1;
    else
        val &= ~mask1;
    HW(0xBC100054) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return 0;
}

/* Subroutine sceSysregUsbClkEnable - Address 0x00000974 */
s32 sceSysregUsbClkEnable(u32 mask)
{
    return sysregUsbClkFieldControl(mask, 1);
}

/* Subroutine sceSysregUsbClkDisable - Address 0x0000097C */
s32 sceSysregUsbClkDisable(u32 mask)
{
    return sysregUsbClkFieldControl(mask, 0);
}

/*
 * Subroutine sysregUsbClkFieldControl - Address 0x00000984
 *
 * Both paths of the original set the mask bits, so "set" has no effect (disable does not clear them).
 */
static s32 sysregUsbClkFieldControl(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100054);
    u32 field = (val >> 4) & 0xF;
    u32 newField;

    if (set)
        newField = field | mask;
    else
        newField = field | mask;
    HW(0xBC100054) = (val & ~0xF0) | ((newField & 0xF) << 4);
    sceKernelCpuResumeIntr(oldIntr);
    return field;
}

/* Subroutine sceSysregEmcsmIoEnable - Address 0x000009E0 */
s32 sceSysregEmcsmIoEnable(void)
{
    return sysregIoControl(0x2, 1);
}

/* Subroutine sceSysregEmcsmIoDisable - Address 0x000009EC */
s32 sceSysregEmcsmIoDisable(void)
{
    return sysregIoControl(0x2, 0);
}

/* Subroutine sceSysregUsbIoEnable - Address 0x000009F8 */
s32 sceSysregUsbIoEnable(void)
{
    return sysregIoControl(0x4, 1);
}

/* Subroutine sceSysregUsbIoDisable - Address 0x00000A04 */
s32 sceSysregUsbIoDisable(void)
{
    return sysregIoControl(0x4, 0);
}

/* Subroutine sceSysregAtaIoEnable - Address 0x00000A10 */
s32 sceSysregAtaIoEnable(void)
{
    return sysregIoControl(0x8, 1);
}

/* Subroutine sceSysregAtaIoDisable - Address 0x00000A1C */
s32 sceSysregAtaIoDisable(void)
{
    return sysregIoControl(0x8, 0);
}

/* Subroutine sceSysregMsifIoEnable - Address 0x00000A28 */
s32 sceSysregMsifIoEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x10 << no, 1);
}

/* Subroutine sceSysregMsifIoDisable - Address 0x00000A54 */
s32 sceSysregMsifIoDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x10 << no, 0);
}

/* Subroutine sysregLcdcIoEnable - Address 0x00000A80 */
s32 sysregLcdcIoEnable(void)
{
    return sysregIoControl(0x40, 1);
}

/* Subroutine sysregLcdcIoDisable - Address 0x00000A8C */
s32 sysregLcdcIoDisable(void)
{
    return sysregIoControl(0x40, 0);
}

/* Subroutine sceSysregAudioIoEnable - Address 0x00000A98 */
s32 sceSysregAudioIoEnable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x80 << no, 1);
}

/* Subroutine sceSysregAudioIoDisable - Address 0x00000AC4 */
s32 sceSysregAudioIoDisable(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x80 << no, 0);
}

/* Subroutine sysregI2cIoEnable - Address 0x00000AF0 */
s32 sysregI2cIoEnable(void)
{
    return sysregIoControl(0x200, 1);
}

/* Subroutine sysregI2cIoDisable - Address 0x00000AFC */
s32 sysregI2cIoDisable(void)
{
    return sysregIoControl(0x200, 0);
}

/* Subroutine sceSysregSircsIoEnable - Address 0x00000B08 */
s32 sceSysregSircsIoEnable(void)
{
    return sysregIoControl(0x400, 1);
}

/* Subroutine sceSysregSircsIoDisable - Address 0x00000B14 */
s32 sceSysregSircsIoDisable(void)
{
    return sysregIoControl(0x400, 0);
}

/* Subroutine sceSysregAudioClkoutIoEnable - Address 0x00000B20 */
s32 sceSysregAudioClkoutIoEnable(void)
{
    return sysregIoControl(0x800, 1);
}

/* Subroutine sceSysregAudioClkoutIoDisable - Address 0x00000B2C */
s32 sceSysregAudioClkoutIoDisable(void)
{
    return sysregIoControl(0x800, 0);
}

/* Subroutine sysregUnsupported1 - Address 0x00000B38 */
s32 sysregUnsupported1(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* Subroutine sysregUnsupported2 - Address 0x00000B48 */
s32 sysregUnsupported2(void)
{
    return SCE_ERROR_NOT_SUPPORTED;
}

/* Subroutine sysregPwmIoEnable - Address 0x00000B58 */
s32 sysregPwmIoEnable(void)
{
    return sysregIoControl(0x2000, 1);
}

/* Subroutine sysregPwmIoDisable - Address 0x00000B64 */
s32 sysregPwmIoDisable(void)
{
    return sysregIoControl(0x2000, 0);
}

/* Subroutine sceSysregAtahddIoEnable - Address 0x00000B70 */
s32 sceSysregAtahddIoEnable(void)
{
    return sysregIoControl(0x4000, 1);
}

/* Subroutine sceSysregAtahddIoDisable - Address 0x00000B7C */
s32 sceSysregAtahddIoDisable(void)
{
    return sysregIoControl(0x4000, 0);
}

/* Subroutine sceSysregUartIoEnable - Address 0x00000B88 */
s32 sceSysregUartIoEnable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x10000 << no, 1);
}

/* Subroutine sceSysregUartIoDisable - Address 0x00000BB4 */
s32 sceSysregUartIoDisable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x10000 << no, 0);
}

/* Subroutine sceSysregSpiIoEnable - Address 0x00000BE0 */
s32 sceSysregSpiIoEnable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x1000000 << no, 1);
}

/* Subroutine sceSysregSpiIoDisable - Address 0x00000C0C */
s32 sceSysregSpiIoDisable(s32 no)
{
    if (no < 0 || no >= 6)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x1000000 << no, 0);
}

/* Subroutine sceSysreg_driver_19F4C92D - Address 0x00000C38 */
s32 sceSysreg_driver_19F4C92D(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x400000 << no, 1);
}

/* Subroutine sceSysreg_driver_DA5B5ED9 - Address 0x00000C64 */
s32 sceSysreg_driver_DA5B5ED9(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregIoControl(0x400000 << no, 0);
}

/* Subroutine sceSysreg_driver_0607A4C4 - Address 0x00000C90 */
s32 sceSysreg_driver_0607A4C4(void)
{
    return sysregIoControl(0x40000000, 1);
}

/* Subroutine sceSysreg_driver_803E5F37 - Address 0x00000C9C */
s32 sceSysreg_driver_803E5F37(void)
{
    return sysregIoControl(0x40000000, 0);
}

/* Subroutine sysregIo8000Enable - Address 0x00000CA8 */
s32 sysregIo8000Enable(void)
{
    return sysregIoControl(0x8000, 1);
}

/* Subroutine sysregIo8000Disable - Address 0x00000CB4 */
s32 sysregIo8000Disable(void)
{
    return sysregIoControl(0x8000, 0);
}

/* Subroutine sysregIo80000000Enable - Address 0x00000CC0 */
s32 sysregIo80000000Enable(void)
{
    return sysregIoControl(0x80000000, 1);
}

/* Subroutine sysregIo80000000Disable - Address 0x00000CCC */
s32 sysregIo80000000Disable(void)
{
    return sysregIoControl(0x80000000, 0);
}

/* Subroutine sysregIoControl - Address 0x00000CD8 */
static s32 sysregIoControl(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100078);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC100078) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysregGpioIoEnable - Address 0x00000D30 */
s32 sceSysregGpioIoEnable(s32 no)
{
    if (no < 0 || no >= 32)
        return SCE_ERROR_INVALID_INDEX;

    return sysregGpioIoControl(0x1 << no, 1);
}

/* Subroutine sceSysregGpioIoDisable - Address 0x00000D5C */
s32 sceSysregGpioIoDisable(s32 no)
{
    if (no < 0 || no >= 32)
        return SCE_ERROR_INVALID_INDEX;

    return sysregGpioIoControl(0x1 << no, 0);
}

/* Subroutine sysregGpioIoControl - Address 0x00000D88 */
static s32 sysregGpioIoControl(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC10007C);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC10007C) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysreg_driver_33EE43F0 - Address 0x00000DE0 */
s32 sceSysreg_driver_33EE43F0(s32 no)
{
    return sysregReg74NibbleControl(no, 0, 0x1);
}

/* Subroutine sceSysreg_driver_6DA9347D - Address 0x00000DEC */
s32 sceSysreg_driver_6DA9347D(s32 no)
{
    return sysregReg74NibbleControl(no, 1, 0x1);
}

/* Subroutine sceSysreg_driver_9E2F8FD5 - Address 0x00000DF8 */
s32 sceSysreg_driver_9E2F8FD5(s32 no)
{
    return sysregReg74NibbleControl(no, 0, 0x2);
}

/* Subroutine sceSysreg_driver_4C0BED71 - Address 0x00000E04 */
s32 sceSysreg_driver_4C0BED71(s32 no)
{
    return sysregReg74NibbleControl(no, 1, 0x2);
}

/* Subroutine sceSysreg_driver_1561BCD2 - Address 0x00000E10 */
s32 sceSysreg_driver_1561BCD2(void)
{
    return sysregReg74Control(0x100, 1);
}

/* Subroutine sceSysreg_driver_9275DD37 - Address 0x00000E1C */
s32 sceSysreg_driver_9275DD37(void)
{
    return sysregReg74Control(0x100, 0);
}

/* Subroutine sysregReg74NibbleControl - Address 0x00000E28 */
static s32 sysregReg74NibbleControl(s32 no, s32 set, u32 mask)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregReg74Control(mask << (no * 4), set);
}

/* Subroutine sceSysreg_driver_84E0F197 - Address 0x00000E50 */
s32 sceSysreg_driver_84E0F197(s32 no, s32 set)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return sysregReg74Control(0x10000 << (no * 2), set);
}

/* Subroutine sysregReg74Control - Address 0x00000E7C */
static s32 sysregReg74Control(u32 mask, s32 set)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val = HW(0xBC100074);
    s32 wasSet = (val & mask) != 0;

    if (set)
        val |= mask;
    else
        val &= ~mask;
    HW(0xBC100074) = val;
    sceKernelCpuResumeIntr(oldIntr);
    return wasSet;
}

/* Subroutine sceSysregUsbGetConnectStatus - Address 0x00000ED4 */
s32 sceSysregUsbGetConnectStatus(void)
{
    return HW(0xBC100080) & 0x1;
}

/* Subroutine sceSysregUsbQueryIntr - Address 0x00000EE4 */
s32 sceSysregUsbQueryIntr(void)
{
    return (HW(0xBC100080) >> 1) & 0xF;
}

/* Subroutine sceSysregUsbAcquireIntr - Address 0x00000EF4 */
s32 sceSysregUsbAcquireIntr(s32 mask)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    s32 intr = (HW(0xBC100080) >> 1) & 0xF;

    HW(0xBC100080) = ((mask & intr) & 0xF) << 1;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return intr;
}

/* Subroutine sceSysregUsbhostQueryIntr - Address 0x00000F40 */
s32 sceSysregUsbhostQueryIntr(void)
{
    return HW(0xBC1000B0) & 0x7;
}

/* Subroutine sceSysregUsbhostAcquireIntr - Address 0x00000F50 */
s32 sceSysregUsbhostAcquireIntr(s32 mask)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    s32 intr = HW(0xBC1000B0) & 0x7;

    HW(0xBC1000B0) = (mask & intr) & 0x7;
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return intr;
}

/* Subroutine sceSysregMsifGetConnectStatus - Address 0x00000F98 */
s32 sceSysregMsifGetConnectStatus(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return ((u32)HW(0xBC100080) >> (no * 8) >> 8) & 0x1;
}

/* Subroutine sceSysregMsifQueryConnectIntr - Address 0x00000FCC */
s32 sceSysregMsifQueryConnectIntr(s32 no)
{
    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    return ((u32)HW(0xBC100080) >> (no * 8) >> 9) & 0x7;
}

/* Subroutine sceSysregMsifAcquireConnectIntr - Address 0x00001000 */
s32 sceSysregMsifAcquireConnectIntr(s32 no, s32 mask)
{
    s32 oldIntr;
    s32 intr;

    if (no < 0 || no >= 2)
        return SCE_ERROR_INVALID_INDEX;

    oldIntr = sceKernelCpuSuspendIntr();
    intr = ((u32)HW(0xBC100080) >> (no * 8) >> 9) & 0x7;
    HW(0xBC100080) = ((mask & intr) << 9) << (no * 8);
    sceKernelCpuResumeIntrWithSync(oldIntr);
    return intr;
}

/* Subroutine sceSysregInterruptToOther - Address 0x0000107C */
s32 sceSysregInterruptToOther(void)
{
    pspSync();
    HW(0xBC100044) = 1;
    pspSync();
    return 0;
}

/* Subroutine sceSysregSemaTryLock - Address 0x00001098 */
s32 sceSysregSemaTryLock(void)
{
    s32 id;

    asm volatile ("mfc0 %0, $22" : "=r" (id)); /* CPU ID */
    id += 1;
    pspSync();
    HW(0xBC100048) = id;
    return (HW(0xBC100048) & 0x3) == id ? 0 : -1;
}

/* Subroutine sceSysregSemaUnlock - Address 0x000010C4 */
s32 sceSysregSemaUnlock(void)
{
    pspSync();
    HW(0xBC100048) = 0;
    pspSync();
    return 0;
}

/* Subroutine sceSysreg_driver_1E62714E - Address 0x000010E0 */
s32 sceSysreg_driver_1E62714E(u32 *addr)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val;

    while (sceSysregSemaTryLock() < 0)
        ;
    val = *addr;
    sceSysregSemaUnlock();
    sceKernelCpuResumeIntr(oldIntr);
    return val;
}

/* Subroutine sceSysreg_driver_554E97F7 - Address 0x0000112C */
s32 sceSysreg_driver_554E97F7(u32 *addr, u32 andMask, u32 orMask)
{
    s32 oldIntr = sceKernelCpuSuspendIntr();
    u32 val;

    while (sceSysregSemaTryLock() < 0)
        ;
    val = *addr;
    *addr = (val & andMask) | orMask;
    sceSysregSemaUnlock();
    sceKernelCpuResumeIntr(oldIntr);
    return val;
}
