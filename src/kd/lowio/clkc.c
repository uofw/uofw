/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, clkc: CPU and bus clock gears/frequencies. */

#include <common_imp.h>
#include <lowio_sysreg.h>

/* Gear registers: numerator in bits 16-24, denominator in bits 0-8. */
#define HW_CLKC_CPU_GEAR    HW(0xBC200000)
#define HW_CLKC_BUS_GEAR    HW(0xBC200004)

/* Subroutine sceClkcSetCpuGear - Address 0x00002A9C */
s32 sceClkcSetCpuGear(u32 numerator, u32 denominator)
{
    if ((s32)numerator >= 512 || (s32)numerator > (s32)denominator || denominator == 0)
        return SCE_ERROR_INVALID_VALUE;

    HW_CLKC_CPU_GEAR = ((numerator & 0x1FF) << 16) | (denominator & 0x1FF);
    pspSync();
    return SCE_ERROR_OK;
}

/* Subroutine sceClkcGetCpuGear - Address 0x00002AE4 */
s32 sceClkcGetCpuGear(u32 *pNumerator, u32 *pDenominator)
{
    if (pNumerator != NULL)
        *pNumerator = (HW_CLKC_CPU_GEAR >> 16) & 0x1FF;
    if (pDenominator != NULL)
        *pDenominator = HW_CLKC_CPU_GEAR & 0x1FF;
    return SCE_ERROR_OK;
}

/* Subroutine sceClkcSetBusGear - Address 0x00002B1C */
s32 sceClkcSetBusGear(u32 numerator, u32 denominator)
{
    if ((s32)numerator >= 512 || (s32)numerator > (s32)denominator || denominator == 0)
        return SCE_ERROR_INVALID_VALUE;

    HW_CLKC_BUS_GEAR = ((numerator & 0x1FF) << 16) | (denominator & 0x1FF);
    pspSync();
    return SCE_ERROR_OK;
}

/* Subroutine sceClkcGetBusGear - Address 0x00002B64 */
s32 sceClkcGetBusGear(u32 *pNumerator, u32 *pDenominator)
{
    if (pNumerator != NULL)
        *pNumerator = (HW_CLKC_BUS_GEAR >> 16) & 0x1FF;
    if (pDenominator != NULL)
        *pDenominator = HW_CLKC_BUS_GEAR & 0x1FF;
    return SCE_ERROR_OK;
}

/* Subroutine sceClkcSetCpuFrequency - Address 0x00002B9C */
s32 sceClkcSetCpuFrequency(float cpuFrequency)
{
    s32 numerator = (s32)((cpuFrequency * 511.0f) / sceSysregPllGetFrequency());

    numerator = pspMin(pspMax(numerator, 1), 0x1FF);
    HW_CLKC_CPU_GEAR = ((numerator & 0x1FF) << 16) | 0x1FF;
    pspSync();
    return SCE_ERROR_OK;
}

/* Subroutine sceClkcGetCpuFrequency - Address 0x00002C04 */
float sceClkcGetCpuFrequency(void)
{
    f32 pllFrequency = sceSysregPllGetFrequency();
    u32 gear = HW_CLKC_CPU_GEAR;

    return (pllFrequency * (f32)(s32)((gear >> 16) & 0x1FF)) / (f32)(s32)(gear & 0x1FF);
}

/* Subroutine sceClkcSetBusFrequency - Address 0x00002C48 */
s32 sceClkcSetBusFrequency(float busFrequency)
{
    s32 numerator = (s32)((busFrequency * 1022.0f) / sceSysregPllGetFrequency());

    numerator = pspMin(pspMax(numerator, 1), 0x1FF);
    HW_CLKC_BUS_GEAR = ((numerator & 0x1FF) << 16) | 0x1FF;
    pspSync();
    return SCE_ERROR_OK;
}

/* Subroutine sceClkcGetBusFrequency - Address 0x00002CB0 */
float sceClkcGetBusFrequency(void)
{
    f32 pllFrequency = sceSysregPllGetFrequency();
    u32 gear = HW_CLKC_BUS_GEAR;

    /* The bus clock runs at half the gear ratio. */
    return (pllFrequency * (f32)(s32)((gear >> 16) & 0x1FF)) / (f32)(s32)((gear & 0x1FF) << 1);
}
