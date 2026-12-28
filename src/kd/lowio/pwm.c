/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, PWM (0xBE300000, 3 channels). */

#include <common_imp.h>
#include <sysmem_sysevent.h>

#include "lowio_int.h"

#define PWM_CHANNEL_COUNT       3

#define HW_PWM_CTRL(ch)         HW(0xBE300000 + (ch) * 0x20) /* bits 0-5: clock setting, bit 15: busy */
#define HW_PWM_ENABLE(ch)       HW(0xBE300004 + (ch) * 0x20)
#define HW_PWM_UPDATE(ch)       HW(0xBE300008 + (ch) * 0x20)
#define HW_PWM_UNKC(ch)         HW(0xBE30000C + (ch) * 0x20)
#define HW_PWM_PERIOD(ch)       HW(0xBE300010 + (ch) * 0x20)
#define HW_PWM_DUTY(ch)         HW(0xBE300014 + (ch) * 0x20)

/* g_pwmState values. */
#define PWM_STATE_STOPPED       0
#define PWM_STATE_RUNNING       1
#define PWM_STATE_STOPPING      2

static s32 pwmSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);

/* 0xC684 */
static SceSysEventHandler g_pwmSysEvent = {
    sizeof(SceSysEventHandler), "ScePwm", 0x00FFFF00, pwmSysEventHandler, 0, 0, NULL, { 0 }
};

static u8 g_pwmState[PWM_CHANNEL_COUNT]; /* 0xC848 */

/* Subroutine pwmHwInit - Address 0x0000386C */
static s32 pwmHwInit(void)
{
    s32 i;

    sysregPwmClkEnable();
    sysregPwmIoEnable();

    for (i = 0; i < PWM_CHANNEL_COUNT; i++) {
        if ((HW_PWM_ENABLE(i) & 1) != 0)
            g_pwmState[i] = PWM_STATE_RUNNING;
        else
            g_pwmState[i] = PWM_STATE_STOPPED;
    }

    sceKernelRegisterSysEventHandler(&g_pwmSysEvent);
    return 0;
}

/* Subroutine pwmHwResume - Address 0x000038D8 */
static s32 pwmHwResume(void)
{
    s32 i;

    sysregPwmClkEnable();
    sysregPwmIoEnable();

    for (i = 0; i < PWM_CHANNEL_COUNT; i++) {
        if ((HW_PWM_ENABLE(i) & 1) != 0)
            g_pwmState[i] = PWM_STATE_RUNNING;
        else
            g_pwmState[i] = PWM_STATE_STOPPED;
    }

    return 0;
}

/* Subroutine pwmSysEventHandler - Address 0x00003938 */
static s32 pwmSysEventHandler(s32 eventId, char *eventName __attribute__((unused)), void *param,
    s32 *result __attribute__((unused)))
{
    s32 i;

    switch (eventId) {
    case SCE_SYSTEM_RESUME_EVENT_PHASE0_4:
        pwmHwResume();
        break;
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_4:
        if (((SceSysEventSuspendPayload *)param)->isStandbyOrRebootRequested != 2) {
            sysregPwmIoDisable();
            sysregPwmClkDisable();

            for (i = 0; i < PWM_CHANNEL_COUNT; i++)
                g_pwmState[i] = PWM_STATE_STOPPED;
        }
        break;
    }
    return 0;
}

/* Subroutine scePwm_driver_94552DD4 - Address 0x000039C0 */
s32 scePwm_driver_94552DD4(u32 channel, u32 clock, u32 period, u32 duty)
{
    s32 state;

    if (channel >= PWM_CHANNEL_COUNT)
        return SCE_ERROR_INVALID_INDEX;

    while ((HW_PWM_CTRL(channel) & 0x8000) != 0)
        ;

    state = g_pwmState[channel];
    if (state == PWM_STATE_STOPPING) {
        if ((HW_PWM_ENABLE(channel) & 1) != 0)
            return SCE_ERROR_BUSY;
        state = PWM_STATE_STOPPED;
    }

    g_pwmState[channel] = PWM_STATE_RUNNING;
    HW_PWM_CTRL(channel) = clock & 0x3F;
    HW_PWM_PERIOD(channel) = period & 0xFFFF;
    HW_PWM_DUTY(channel) = duty & 0xFFFF;
    HW_PWM_UPDATE(channel) = 1;
    HW_PWM_ENABLE(channel) = 1;

    return state;
}

/* Subroutine scePwm_driver_B99A9B50 - Address 0x00003A60 */
s32 scePwm_driver_B99A9B50(u32 channel)
{
    s32 state;

    if (channel >= PWM_CHANNEL_COUNT)
        return SCE_ERROR_INVALID_INDEX;

    state = g_pwmState[channel];
    if (state == PWM_STATE_STOPPING) {
        if ((HW_PWM_ENABLE(channel) & 1) == 0) {
            g_pwmState[channel] = PWM_STATE_STOPPED;
            state = PWM_STATE_STOPPED;
        }
    }

    if (state != PWM_STATE_STOPPED) {
        HW_PWM_ENABLE(channel) = 0;
        g_pwmState[channel] = PWM_STATE_STOPPING;
        if ((HW_PWM_ENABLE(channel) & 1) == 0)
            g_pwmState[channel] = PWM_STATE_STOPPED;
    }

    return state;
}

/* Subroutine scePwm_driver_14FB5CD9 - Address 0x00003AE8 */
s32 scePwm_driver_14FB5CD9(u32 channel, u32 period, u32 duty)
{
    if (channel >= PWM_CHANNEL_COUNT)
        return SCE_ERROR_INVALID_INDEX;

    if (g_pwmState[channel] == PWM_STATE_STOPPING)
        return SCE_ERROR_BUSY;

    HW_PWM_PERIOD(channel) = period & 0xFFFF;
    HW_PWM_DUTY(channel) = duty & 0xFFFF;
    HW_PWM_UPDATE(channel) = 1;

    return 0;
}

/* Subroutine scePwm_driver_36F98EBA - Address 0x00003B48 */
s32 scePwm_driver_36F98EBA(u32 channel, u16 *period, u16 *duty, u32 *unkC)
{
    s32 state;

    if (channel >= PWM_CHANNEL_COUNT)
        return SCE_ERROR_INVALID_INDEX;

    if (period != NULL)
        *period = HW_PWM_PERIOD(channel);
    if (duty != NULL)
        *duty = HW_PWM_DUTY(channel);
    if (unkC != NULL)
        *unkC = HW_PWM_UNKC(channel);

    state = g_pwmState[channel];
    if (state == PWM_STATE_STOPPING) {
        if ((HW_PWM_ENABLE(channel) & 1) == 0)
            g_pwmState[channel] = PWM_STATE_STOPPED;
        state = PWM_STATE_STOPPED;
    }

    return state;
}

/* Subroutine scePwm_driver_D67982F3 - Address 0x00003BD0 */
s32 scePwm_driver_D67982F3(u32 channel)
{
    if (channel >= PWM_CHANNEL_COUNT)
        return SCE_ERROR_INVALID_INDEX;

    return HW_PWM_UPDATE(channel) & 1;
}

/* Subroutine pwmInit - Address 0x00003BFC */
s32 pwmInit(void)
{
    pwmHwInit();
    return 0;
}

/* Subroutine pwmEnd - Address 0x00003C1C */
s32 pwmEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_pwmSysEvent);
    return 0;
}

/* Subroutine scePwm_driver_12CCFDDD - Address 0x00003C40 */
s32 scePwm_driver_12CCFDDD(u32 channel, u16 *period, u16 *duty)
{
    return scePwm_driver_36F98EBA(channel, period, duty, NULL);
}
