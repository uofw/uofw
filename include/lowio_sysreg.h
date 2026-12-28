/* Copyright (C) 2011, 2012 The uOFW team
   See the file COPYING for copying permission.
*/

#ifndef LOWIO_SYSREG_H
#define LOWIO_SYSREG_H

#include "common_header.h"

s32 sceSysregTopResetEnable(void);
s32 sceSysregScResetEnable(void);
s32 sceSysregMeResetEnable(void);
s32 sceSysregMeResetDisable(void);
s32 sceSysregAwResetEnable(void);
s32 sceSysregAwResetDisable(void);
s32 sceSysregVmeResetEnable(void);
s32 sceSysregVmeResetDisable(void);
s32 sceSysregAvcResetEnable(void);
s32 sceSysregAvcResetDisable(void);
s32 sceSysregUsbResetEnable(void);
s32 sceSysregUsbResetDisable(void);
s32 sceSysregAtaResetEnable(void);
s32 sceSysregAtaResetDisable(void);
s32 sceSysregMsifResetEnable(s32 no);
s32 sceSysregMsifResetDisable(s32 no);
s32 sceSysregKirkResetEnable(void);
s32 sceSysregKirkResetDisable(void);
s32 sceSysregAtahddResetEnable(void);
s32 sceSysregAtahddResetDisable(void);
s32 sceSysregUsbhostResetEnable(void);
s32 sceSysregUsbhostResetDisable(void);
s32 sceSysreg_driver_C6C75585(s32 no);
s32 sceSysreg_driver_0995F8F6(s32 no);
s32 sceSysreg_driver_72887197(void);
s32 sceSysreg_driver_32E02FDF(void);
s32 sceSysreg_driver_73B3E52D(void);
s32 sceSysregMeBusClockEnable(void);
s32 sceSysregMeBusClockDisable(void);
s32 sceSysregAwRegABusClockEnable(void);
s32 sceSysregAwRegABusClockDisable(void);
s32 sceSysregAwRegBBusClockEnable(void);
s32 sceSysregAwRegBBusClockDisable(void);
s32 sceSysregAwEdramBusClockEnable(void);
s32 sceSysregAwEdramBusClockDisable(void);
s32 sceSysregSetMasterPriv(s32, s32);
s32 sceSysregSetAwEdramSize(s32);
s32 sceSysregGetTachyonVersion(void);
s32 sceSysregAudioClkEnable(s32);
s32 sceSysregAudioClkSelect(s32, s32);
s32 sceSysregAudioBusClockEnable(s32);
s32 sceSysregAudioIoEnable(s32);
s32 sceSysregAudioIoDisable(s32);
s32 sceSysregAudioClkoutClkEnable(void);
s32 sceSysregAudioClkoutClkDisable(void);
s32 sceSysregAudioClkoutClkSelect(s32);
s32 sceSysregAudioClkoutIoEnable(void);
s32 sceSysregAudioClkoutIoDisable(void);
s32 sceSysregIntrEnd(void);
s32 sceSysregInterruptToOther(void);
f32 sceSysregPllGetFrequency(void);
s32 sceSysregSpiClkSelect(s32, s32);
s32 sceSysregSpiClkEnable(s32);
s32 sceSysregSpiIoEnable(s32);
s32 sceSysregSpiIoDisable(s32);

s32 sceSysregUartClkEnable(s32);
s32 sceSysregUartClkDisable(s32);
s32 sceSysregUartIoEnable(s32);
s32 sceSysregUartIoDisable(s32);

s32 sceSysregSircsClkEnable(void);
s32 sceSysregSircsClkDisable(void);
s32 sceSysregSircsIoEnable(void);
s32 sceSysregSircsIoDisable(void);

s32 sceSysregGpioIoDisable(s32);

s32 sceClkcSetCpuFrequency(float cpuFrequency);
float sceClkcGetCpuFrequency(void);

s32 sceClkcSetBusFrequency(float busFrequency);
float sceClkcGetBusFrequency(void);

s32 sceClkcGetCpuGear(u32 *pNumerator, u32 *pDenominator);
s32 sceClkcSetCpuGear(u32 numerator, u32 denominator);

s32 sceClkcGetBusGear(u32 *pNumerator, u32 *pDenominator);
s32 sceClkcSetBusGear(u32 numerator, u32 denominator);

s32 sceSysregGpioClkEnable(void);
s32 sceSysregGpioIoEnable(s32);
s32 sceSysregEmcsmBusClockEnable(void);
s32 sceSysregEmcsmBusClockDisable(void);
s32 sceSysregEmcsmIoEnable(void);
s32 sceSysregUsbIoEnable(void);
s32 sceSysregUsbIoDisable(void);
s32 sceSysregApbTimerClkEnable(s32);
s32 sceSysregApbTimerClkDisable(s32);
s32 sceSysregApbTimerClkSelect(s32, s32);
s32 sceSysregPllUpdateFrequency(void);
s32 sceSysregIntrInit(void);
s32 sceSysregSemaTryLock(void);
s32 sceSysregSemaUnlock(void);
s32 sceSysreg_driver_1E62714E(u32 *addr);
s32 sceSysreg_driver_554E97F7(u32 *addr, u32 andMask, u32 orMask);
s32 sceSysreg_driver_9746F3B2(s32, s32);

s32 sceSysregKirkBusClockEnable(void);
s32 sceSysregKirkBusClockDisable(void);
s32 sceSysregAtaBusClockEnable(void);
s32 sceSysregAtaBusClockDisable(void);
s32 sceSysregUsbBusClockEnable(void);
s32 sceSysregUsbBusClockDisable(void);
s32 sceSysregMsifBusClockEnable(s32 no);
s32 sceSysregMsifBusClockDisable(s32 no);
s32 sceSysregEmcddrBusClockEnable(void);
s32 sceSysregEmcddrBusClockDisable(void);
s32 sceSysregApbBusClockEnable(void);
s32 sceSysregApbBusClockDisable(void);
s32 sceSysregAudioBusClockDisable(s32 no);
s32 sceSysregAtahddBusClockEnable(void);
s32 sceSysregAtahddBusClockDisable(void);
s32 sceSysregUsbhostBusClockEnable(void);
s32 sceSysregUsbhostBusClockDisable(void);
s32 sceSysreg_driver_3BB0B2C8(s32 no);
s32 sceSysreg_driver_76E57DC6(s32 no);

s32 sceSysregAtaClkEnable(void);
s32 sceSysregAtaClkDisable(void);
s32 sceSysregAtahddClkEnable(void);
s32 sceSysregAtahddClkDisable(void);
s32 sceSysregUsbhostClkEnable(void);
s32 sceSysregUsbhostClkDisable(void);
s32 sceSysregMsifClkEnable(s32 no);
s32 sceSysregMsifClkDisable(s32 no);
s32 sceSysreg_driver_A7C82BDD(s32 no);
s32 sceSysreg_driver_FF0E07B1(s32 no);
s32 sceSysregSpiClkDisable(s32 no);
s32 sceSysregAudioClkDisable(s32 no);
s32 sceSysregGpioClkDisable(void);
s32 sceSysreg_driver_F9C93DD4(void);
s32 sceSysreg_driver_B6296512(void);

s32 sceSysreg_driver_FC0131A7(void);
s32 sceSysreg_driver_C9585F8E(void);
s32 sceSysreg_driver_68AE6434(void);
s32 sceSysreg_driver_14EB1393(void);
s32 sceSysregUsbClkEnable(u32 mask);
s32 sceSysregUsbClkDisable(u32 mask);
s32 sceSysregEmcsmIoDisable(void);
s32 sceSysregAtaIoEnable(void);
s32 sceSysregAtaIoDisable(void);
s32 sceSysregMsifIoEnable(s32 no);
s32 sceSysregMsifIoDisable(s32 no);
s32 sceSysregAtahddIoEnable(void);
s32 sceSysregAtahddIoDisable(void);
s32 sceSysreg_driver_19F4C92D(s32 no);
s32 sceSysreg_driver_DA5B5ED9(s32 no);
s32 sceSysreg_driver_0607A4C4(void);
s32 sceSysreg_driver_803E5F37(void);
s32 sceSysreg_driver_33EE43F0(s32 no);
s32 sceSysreg_driver_6DA9347D(s32 no);
s32 sceSysreg_driver_9E2F8FD5(s32 no);
s32 sceSysreg_driver_4C0BED71(s32 no);
s32 sceSysreg_driver_1561BCD2(void);
s32 sceSysreg_driver_9275DD37(void);
s32 sceSysreg_driver_84E0F197(s32 no, s32 set);

s32 sceSysregUsbGetConnectStatus(void);
s32 sceSysregUsbQueryIntr(void);
s32 sceSysregUsbAcquireIntr(s32 mask);
s32 sceSysregUsbhostQueryIntr(void);
s32 sceSysregUsbhostAcquireIntr(s32 mask);
s32 sceSysregMsifGetConnectStatus(s32 no);
s32 sceSysregMsifQueryConnectIntr(s32 no);
s32 sceSysregMsifAcquireConnectIntr(s32 no, s32 mask);



/*
 * The PLL clock frequency is calculated the following way:
 *
 *		pllfreq = (multiplier * basefreq) * pllTable[pllOutSelect],
 * 
 * with basefreq = 37 MHz and multiplier = 9 (by default)
 *
 * <pllOutSelect> is an index into a table defining values which will yield
 * the desired clock frequency value when inserted into the formula above. 
 * 
 * Example: Setting the PLL's out select value to ::SCE_SYSREG_PLL_OUT_SELECT_222MHz
 * the value at pllTable[SCE_SYSREG_PLL_OUT_SELECT_222MHz] will be used in the 
 * PLL frequency calculation, thus we get:
 * 
 *		pllfreq = (37 MHz * 9) * 0.667 = ~222 MHz
 * 
 * Remarks: 
 * 
 * Note that as of at least 6.60, pllTable[pllOutSelect] now
 * returns the final clock frequency:
 * 
 *		pllfreq = pllTable[pllOutSelect] MHz 
 * 
 * In other words,
 * pllTable[SCE_SYSREG_PLL_OUT_SELECT_222MHz] now returns 222 instead of 0.667.
 * 
 * That table can be found in the lowio module at address 0x0000C1C0. It's also
 * worth pointing out that the PLL clock frequencies 37 MHz and 148 MHz don't seem
 * to be available any longer. If we study the pllTable content, we see that it starts
 * with 190 MHz all the way up to the 166 MHz entry (in other words, each index now is 
 * appears to be index - 2 internally).
 */
#define SCE_SYSREG_PLL_OUT_SELECT_37MHz		(0)
#define SCE_SYSREG_PLL_OUT_SELECT_148MHz	(1)
#define SCE_SYSREG_PLL_OUT_SELECT_190MHz	(2)
#define SCE_SYSREG_PLL_OUT_SELECT_222MHz	(3)
#define SCE_SYSREG_PLL_OUT_SELECT_266MHz	(4)
#define SCE_SYSREG_PLL_OUT_SELECT_333MHz	(5)
#define SCE_SYSREG_PLL_OUT_SELECT_19MHz		(8)
#define SCE_SYSREG_PLL_OUT_SELECT_74MHz		(9)
#define SCE_SYSREG_PLL_OUT_SELECT_96MHz		(10)
#define SCE_SYSREG_PLL_OUT_SELECT_111MHz	(11)
#define SCE_SYSREG_PLL_OUT_SELECT_133MHz	(12)
#define SCE_SYSREG_PLL_OUT_SELECT_166MHz	(13)
s32 sceSysregPllGetOutSelect(void);
float sceSysregPllGetBaseFrequency(void);

u64 sceSysregGetFuseId(void);
u32 sceSysregGetFuseConfig(void);

#endif /* LOWIO_SYSREG_H */
