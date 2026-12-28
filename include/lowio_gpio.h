/* Copyright (C) 2011, 2012, 2013 The uOFW team
   See the file COPYING for copying permission.
*/

#ifndef LOWIO_GPIO_H
#define LOWIO_GPIO_H

/**
 * GPIO Port masks.
 */
enum SceGpioPortMasks {
    SCE_GPIO_MASK_LED_MS = 0x40,
    SCE_GPIO_MASK_LED_WLAN = 0x80,
    SCE_GPIO_MASK_LED_BT = 0x1000000
};

enum SceGpioPortModes {
    /** Memory Stick GPIO port mode. */
    SCE_GPIO_PORT_MODE_MS = 6,
    /** W-LAN GPIO port mode. */
    SCE_GPIO_PORT_MODE_WLAN = 7,
    /** Bluetooth GPIO port mode. */
    SCE_GPIO_PORT_MODE_BT = 24,
};

void sceGpioPortSet(s32);
void sceGpioPortClear(s32);
u32 sceGpioPortInvert(u32 mask);
s32 sceGpioGetPortMode(s32);
s32 sceGpioSetPortMode(s32, s32);
s32 sceGpioEnableTimerCapture(s32 no);
s32 sceGpioDisableTimerCapture(s32 no);
s32 sceGpioGetCapturePort(s32 no);
s32 sceGpioSetCapturePort(s32 no, s32 port);
s32 sceGpioSetIntrMode(s32, s32);
s32 sceGpioGetIntrMode(s32 port);
s32 sceGpioEnableIntr(s32 port);
s32 sceGpioDisableIntr(s32 port);
s32 sceGpioAcquireIntr(s32);
s32 sceGpioQueryIntr(s32);
s32 sceGpioPortRead(void);

#endif /* LOWIO_GPIO_H */
