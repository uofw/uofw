/* Copyright (C) 2011, 2012, 2013, 2014, 2015 The uOFW team
   See the file COPYING for copying permission.
*/

/**
 * rtc.c
 *    Reverse engineered rtc module of the SCE PSP system.
 * Author: Omega2058 / Joel16
 * Version: 6.60
 */

#include <common_header.h>
#include <sysmem_sysevent.h>
#include <sysmem_suspend_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_kdebug.h>
#include <modulemgr_init.h>
#include <syscon.h>
#include <threadman_kernel.h>
#include <interruptman.h>
#include <rtc.h>

SCE_MODULE_INFO("sceRTC_Service", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP | SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 11);
SCE_SDK_VERSION(SDK_VERSION);

#define TICKS_PER_SECOND  1000000ULL
#define TICKS_PER_MINUTE  (TICKS_PER_SECOND * 60)        /* 0x0000000003938700 */
#define TICKS_PER_HOUR    (TICKS_PER_SECOND * 3600)      /* 0x00000000D693A400 */
#define TICKS_PER_DAY     (TICKS_PER_SECOND * 86400)     /* 0x000000141DD76000 */
#define TICKS_PER_WEEK    (TICKS_PER_SECOND * 604800)    /* 0x0000008CD0E3A000 */

/* The default tick returned by sceRtcGetCurrentTick when no tick is set. */
#define RTC_DEFAULT_TICK_LO  0xB3A14000
#define RTC_DEFAULT_TICK_HI  0x00DDDEF8

/* Ticks between the RTC epoch (0001-01-01) and the Unix epoch (1970-01-01):
   62135596800 seconds * 1000000 microseconds. */
#define RTC_UNIX_EPOCH_TICKS   0x00DCBFFEFF2BC000ULL
/* Ticks between the RTC epoch and the Win32 FILETIME epoch (1601-01-01). */
#define RTC_WIN32_EPOCH_TICKS  0x00B36168B6A58000ULL

static s32 secondaryCallback(s32 eventId, char *eventName, void *param, s32 *result);
s32 sceRtc_driver_852255B8(void);
s32 sceRtcSetCurrentTick(const u64 *tick);
s32 sceRtcSetCurrentSecureTick(const u64 *tick);
s32 sceRtcSetTime_t(pspTime *date, u32 time);

// .data - 0x000046B0 - flags 0x0003
SceSysEventHandler rtc_handler = {
    .size = sizeof(SceSysEventHandler),
    .name = "SceRtc",
    .typeMask = 0x00FFFF00,
    .handler = secondaryCallback,
    .gp = 0,
    .busy = 0,
    .next = NULL,
    .reserved = {0, 0, 0, 0, 0, 0, 0, 0, 0}
};

// .bss - 112/0x70 bytes
typedef struct rtcContext {
    u32 aUnk;           // 0x46F0
    u32 bUnk;           // 0x46F4
    u32 cUnk;           // 0x46F8 - Timezone offset minutes (upper), summed with dUnk
    u32 dUnk;           // 0x46FC - Timezone offset minutes (lower), summed with cUnk
    u32 currPresent;    // 0x4700 - Current internal tick present flag
    u32 securePresent;  // 0x4704 - Secure tick present flag
    u32 tickCleared;    // 0x4708 - Network tick present flag (set by sceRtc_508BA64B)
    u32 szStatus;       // 0x470C - Alarm callback notify state (0/1/2)
    u32 accumLo;        // 0x4710 - Tick accumulator (lo); reset on sceRtcSetCurrentTick
    u32 accumHi;        // 0x4714 - Tick accumulator (hi)
    u32 lastSysTimeLo;  // 0x4718 - System time (wide) sampled when the tick was last set (lo)
    u32 lastSysTimeHi;  // 0x471C - System time (wide) sampled when the tick was last set (hi)
    u32 setTickLo;      // 0x4720 - Absolute current tick last set; reference for the alarm (lo)
    u32 setTickHi;      // 0x4724 - Absolute current tick last set (hi)
    u32 secureAccumLo;  // 0x4728 - Secure tick accumulator (lo); updated when securePresent
    u32 secureAccumHi;  // 0x472C - Secure tick accumulator (hi)
    u32 upperCTick;     // 0x4730 - Current tick base offset (lo)
    u32 lowerCTick;     // 0x4734 - Current tick base offset (hi)
    u32 upperSTick;     // 0x4738 - Secure tick base offset (lo)
    u32 lowerSTick;     // 0x473C - Secure tick base offset (hi)
    u32 upperUTick;     // 0x4740 - Network tick base offset (lo)
    u32 lowerUTick;     // 0x4744 - Network tick base offset (hi)
    u32 upperUnk;       // 0x4748 - Alarm tick (lo)
    u32 lowerUnk;       // 0x474C - Alarm tick (hi)
    u64 internalTick;   // 0x4750
    u32 tickUnk;        // 0x4758
    SceUID rtc_cb;      // 0x475C - Registered alarm callback UID (-1 = none)
} rtcContext;

rtcContext ctx;

/**
 * System-event handler (registered as "SceRtc").
 *
 * Handles the three suspend/resume phases the RTC cares about: it snapshots the
 * clock into the resume data block on freeze, blocks alarm-callback delivery
 * during the suspend window, and rebuilds the clock from hardware on resume.
 */
// Address 0x00000000
static s32 secondaryCallback(s32 eventId, char *eventName, void *param, s32 *result)
{
    (void)eventName;
    (void)result;

    // 0xC0 - freeze: stash the current tick and alarm for the resume side
    if (eventId == SCE_SYSTEM_SUSPEND_EVENT_FREEZE) {
        SceSysEventSuspendPayload *pl = (SceSysEventSuspendPayload *)param;
        SceSysEventSuspendPayloadResumeData *rd = pl->pResumeData;

        sceRtcGetCurrentTick((u64 *)&rd->unk16);
        sceRtcGetAlarmTick((u64 *)&rd->unk24);

        // 0xD8 - nothing more unless we are heading into standby / reboot
        if (pl->isStandbyOrRebootRequested == 0)
            return SCE_ERROR_OK;
        // 0xE4 - games keep their alarm across standby: stash and disarm it
        if (sceKernelApplicationType() == SCE_INIT_APPLICATION_GAME) {
            sceRtcGetAlarmTick(&ctx.internalTick);
            sceRtcSetAlarmTick(NULL);
        }
        return SCE_ERROR_OK;
    }

    // 0x4C - suspend phase 2: hold off alarm-callback notifications
    if (eventId == SCE_SYSTEM_SUSPEND_EVENT_PHASE2_0) {
        ctx.szStatus = 1;
        return SCE_ERROR_OK;
    }

    // 0x60 - resume phase 1: rebuild the clock state from hardware
    if (eventId == SCE_SYSTEM_RESUME_EVENT_PHASE1_0) {
        SceSysEventResumePayload *pl = (SceSysEventResumePayload *)param;

        sceRtc_driver_852255B8();
        // 0x74 - resume from suspend (wakeUpFactor 0x80000000): re-arm the alarm
        if (((u32 *)pl->pResumeInfo)[1] == 0x80000000) {
            sceRtcSetAlarmTick(&ctx.internalTick);
            ctx.tickCleared = 0;
        }
        // 0x80 - deliver any alarm that fired while notifications were held off
        if (ctx.szStatus != 1)
            sceKernelNotifyCallback(ctx.rtc_cb, sceRtcIsAlarmed());
        ctx.szStatus = 0;
        return SCE_ERROR_OK;
    }

    return SCE_ERROR_OK;
}

/**
 * Syscon alarm callback (registered with sceSysconSetAlarmCallback).
 *
 * Invoked from the syscon interrupt when the hardware alarm fires. If
 * notifications are being held off during a suspend window (szStatus != 0) the
 * firing is latched (szStatus 1 -> 2) and delivered later; otherwise the
 * registered RTC callback is notified immediately.
 */
// Address 0x00000114
void primaryCallback(s32 enable, void *argp)
{
    (void)argp;

    if (ctx.rtc_cb < 0) {
        return;
    }

    if (ctx.szStatus == 0) {
        sceKernelNotifyCallback(ctx.rtc_cb, enable);
        return;
    }

    if (ctx.szStatus == 1) {
        ctx.szStatus = 2;
    }
}

/**
 * Rebuild the internal and secure ticks from the hardware clock.
 *
 * Reads the persisted counter and the packed tick/secure-accumulator back from
 * the syscon scratchpad and clock, converts them into ticks and reinstalls
 * them via sceRtcSetCurrentTick. Invoked at module start/init and on resume.
 *
 * @return SCE_ERROR_OK on success, or a syscon error.
 *
 * TODO: body deferred. The retail routine (0x16C) decodes the 40-bit packed
 * clock, converts the hardware date to a tick with sceRtcGetTick and adjusts it
 * with sceRtcTickAdd*; those helpers are implemented in the tick-arithmetic and
 * calendar clusters, so this is completed once those land. Until then it is a
 * no-op, which leaves currPresent/securePresent clear (the pre-existing
 * behaviour), so dependent code falls back to the default epoch tick.
 */
/**
 * Rebuild the whole tick state from persistent hardware storage.
 *
 * Called on boot and on resume. The absolute time survives a power cycle in
 * three places: the syscon scratchpad holds the packed current tick (40 bits,
 * tick >> 19) at offset 16 and the packed secure accumulator at offset 24,
 * while the syscon hardware clock counts real time (in half-second units)
 * elapsed since that tick was written. This routine reads all of them back,
 * reconstructs the current, secure and network tick bases relative to the live
 * system clock, restores the pending alarm, and refills ::ctx.
 *
 * On the very first boot the stored tick reads back as zero; the clock is then
 * seeded from ::sceKernelDipswCpTime and installed with ::sceRtcSetCurrentTick
 * before the state is rebuilt around it.
 *
 * @return SCE_ERROR_OK, or a negative syscon error if a scratchpad/clock/alarm
 *         access fails.
 */
// Subroutine sceRtc_driver_852255B8 - Address 0x0000016C
// Exported in sceRtc_driver
s32 sceRtc_driver_852255B8(void)
{
    s32 res;
    s32 intr;
    s32 clockVal;
    s32 alarmRaw;
    s64 sysWide;
    u32 sysLo, sysHi;
    u64 clkUs;        /* hardware clock elapsed, in ticks */
    u64 storedTick;   /* current tick as persisted (packed value << 19) */
    u64 base;         /* current tick base: storedTick + clkUs - systemTime */
    u64 secAccum;     /* secure accumulator as persisted */
    u64 secBase;      /* secure tick base */
    u64 netLo64;      /* network tick base (reassembled lo/hi) */
    u32 netBaseLo, netBaseHi;
    u64 alarmTick;
    u8  sc[8];
    u32 packLo, packHi;
    pspTime def;

    /* elapsed hardware-clock counter kept across resets (result unchecked) */
    sceSysconReadScratchPad(8, &ctx.tickUnk, 4);

    // 0x1B4 - the packed current tick
    res = sceSysconReadScratchPad(16, sc, 8);
    if (res < 0)
        return res;
    packLo = ((u32 *)sc)[0];
    packHi = ((u32 *)sc)[1] & 0xFF;

    if ((packLo | packHi) == 0) {
        // 0x504 - no stored clock: seed a default and rebuild around it
        s32 cpTime = sceKernelDipswCpTime();
        ctx.tickCleared = 0;
        ctx.currPresent = 0;
        if (cpTime == 0)
            return SCE_ERROR_OK;
        ctx.securePresent = 0;
        sceRtcSetTime_t(&def, cpTime);
        sceRtcGetTick(&def, &storedTick);
        sceRtcSetCurrentTick(&storedTick);
    } else {
        // 0x1F8 - unpack: the stored value is (tick >> 19)
        storedTick = (((u64)packHi << 32) | packLo) << 19;
    }

    // 0x210 - reset point: read the live hardware clock and system time
    res = sceSysconReadClock(&clockVal);
    if (res < 0)
        return res;
    clkUs = (u64)(u32)clockVal * 500000;

    sysWide = sceKernelGetSystemTimeWide();
    sysLo = ((u32 *)&sysWide)[0];
    sysHi = ((u32 *)&sysWide)[1];

    // 0x244 - current base so that GetCurrentTick == base + systemTime
    sceRtcTickAddMicroseconds(&base, &storedTick, clkUs);
    sceRtcTickAddMicroseconds(&base, &base, (u64)0 - (((u64)sysHi << 32) | sysLo));

    // 0x27C - the packed secure accumulator
    res = sceSysconReadScratchPad(24, sc, 8);
    if (res < 0)
        return res;
    packLo = ((u32 *)sc)[0];
    packHi = ((u32 *)sc)[1] & 0xFF;

    secAccum = 0;
    secBase = 0;
    if ((packLo | packHi) != 0) {
        // 0x464 - reconstruct the secure accumulator and base
        secAccum = (((u64)packHi << 32) | packLo) << 19;
        sceRtcTickAddMicroseconds(&secBase, &secAccum, clkUs);
        sceRtcTickAddMicroseconds(&secBase, &secBase,
                                  (u64)0 - (((u64)sysHi << 32) | sysLo));
        // 0x4B0 - the secure clock may never fall below its fixed minimum
        if (!((u32)(secBase >> 32) > 0x00E140B0
              || ((u32)(secBase >> 32) == 0x00E140B0
                  && (u32)secBase > 0xED539FFF))) {
            packLo = 0;
            packHi = 0;
        }
    }
    // 0x2C8 - keep the reconstruction only if a valid secure tick was present
    if ((packLo | packHi) != 0) {
        ctx.securePresent = 1;
    } else {
        ctx.securePresent = 0;
        secAccum = 0;
        secBase = 0;
    }

    // 0x2F8 - preserve the network tick's offset across the shifted base
    netBaseLo = ctx.upperUTick;
    netBaseHi = ctx.lowerUTick;
    if (ctx.tickCleared != 0) {
        u64 oldC = ((u64)ctx.lowerCTick << 32) | ctx.upperCTick;
        netLo64 = (((u64)netBaseHi << 32) | netBaseLo) + (base - oldC);
        netBaseLo = (u32)netLo64;
        netBaseHi = (u32)(netLo64 >> 32);
    }

    // 0x340 - restore the pending alarm (half-second units, relative to storedTick)
    res = sceSysconReadAlarm(&alarmRaw);
    if (res < 0)
        return res;
    if (alarmRaw == -1) {
        alarmTick = 0;
    } else {
        sceRtcTickAddSeconds(&alarmTick, &storedTick, (u64)((u32)alarmRaw >> 1));
        if (alarmRaw & 1)
            sceRtcTickAddMicroseconds(&alarmTick, &alarmTick, 500000);
    }

    // 0x380 - commit the rebuilt state
    intr = sceKernelCpuSuspendIntr();
    ctx.accumLo = (u32)clkUs;
    ctx.accumHi = (u32)(clkUs >> 32);
    ctx.upperUnk = (u32)alarmTick;
    ctx.lowerUnk = (u32)(alarmTick >> 32);
    ctx.lastSysTimeLo = sysLo;
    ctx.lastSysTimeHi = sysHi;
    ctx.currPresent = 1;
    ctx.setTickLo = (u32)storedTick;
    ctx.setTickHi = (u32)(storedTick >> 32);
    ctx.secureAccumLo = (u32)secAccum;
    ctx.secureAccumHi = (u32)(secAccum >> 32);
    ctx.upperCTick = (u32)base;
    ctx.lowerCTick = (u32)(base >> 32);
    ctx.upperUTick = netBaseLo;
    ctx.lowerUTick = netBaseHi;
    ctx.upperSTick = (u32)secBase;
    ctx.lowerSTick = (u32)(secBase >> 32);
    sceKernelCpuResumeIntr(intr);

    return SCE_ERROR_OK;
}

/**
 * Set the current tick.
 *
 * Installs @p tick as the current time: records the base offset
 * (tick - systemTime) used by ::sceRtcGetCurrentTick, folds the real time
 * elapsed since the last set into the secure accumulator, resets the hardware
 * clock baseline, persists the packed tick to the syscon scratchpad, and
 * re-arms any pending alarm against the new reference. Takes the power lock
 * for the duration.
 *
 * @param tick Pointer to the u64 tick to install.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_INVALID_POINTER when @p tick is
 *         NULL, SCE_ERROR_PRIV_REQUIRED on a bad pointer, or a syscon error.
 */
// Subroutine sceRtc_driver_929620CE - Address 0x0000054C - Aliases: sceRtcSetCurrentTick (0x9763C138)
// Exported in sceRtc_driver
// Exported in sceRtc
s32 sceRtcSetCurrentTick(const u64 *tick)
{
    int oldK1;
    s32 intr;
    s32 res;
    s32 clockVal;
    u8 scA[8];
    u8 scB[8];
    s64 sysWide;
    u32 sysLo, sysHi, tickLo, tickHi;

    // 0x570
    if (tick == NULL)
        return SCE_ERROR_INVALID_POINTER;

    oldK1 = pspShiftK1();
    // 0x584
    if (!pspK1PtrOk(tick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    sceKernelPowerLock(0);                       // 0x58C
    intr = sceKernelCpuSuspendIntr();            // 0x5A0
    ctx.szStatus = 1;                            // 0x5A4
    sysWide = sceKernelGetSystemTimeWide();      // 0x5A8

    sysLo  = ((u32 *)&sysWide)[0];
    sysHi  = ((u32 *)&sysWide)[1];
    tickLo = ((u32 *)tick)[0];
    tickHi = ((u32 *)tick)[1];

    {
        // elapsed real time since the previous set, plus any carried accumulator
        u64 elapsed = ((((u64)sysHi << 32) | sysLo)
                       - (((u64)ctx.lastSysTimeHi << 32) | ctx.lastSysTimeLo))
                      + (((u64)ctx.accumHi << 32) | ctx.accumLo);
        // base offset so that tick == base + systemTime
        u64 base = (((u64)tickHi << 32) | tickLo) - (((u64)sysHi << 32) | sysLo);

        // 0x5B8 - remember the moment we sampled the system clock
        ctx.lastSysTimeLo = sysLo;
        ctx.lastSysTimeHi = sysHi;
        // 0x600
        ctx.upperCTick = (u32)base;
        ctx.lowerCTick = (u32)(base >> 32);
        // 0x608 - keep the secure clock advancing across this reset
        if (ctx.securePresent) {
            u64 sec = (((u64)ctx.secureAccumHi << 32) | ctx.secureAccumLo) + elapsed;
            ctx.secureAccumLo = (u32)sec;
            ctx.secureAccumHi = (u32)(sec >> 32);
        }
        // 0x638
        ctx.accumLo = 0;
        ctx.accumHi = 0;
        ctx.currPresent = 1;
        ctx.setTickLo = tickLo;
        ctx.setTickHi = tickHi;
    }

    sceKernelCpuResumeIntr(intr);                // 0x65C

    // 0x664 - reset the hardware clock baseline
    sceSysconReadClock(&clockVal);
    sceSysconWriteAlarm(-1);
    res = sceSysconWriteClock(0);
    if (res < 0)
        goto fail;

    // 0x684 - carry the read clock delta into the persisted counter
    ctx.tickUnk += clockVal;
    sceSysconWriteScratchPad(8, &ctx.tickUnk, 4);   // result deliberately unchecked

    // 0x6A4 - persist the packed tick (40-bit, tick >> 19) to the scratchpad
    res = sceSysconReadScratchPad(16, scA, 8);
    if (res < 0)
        goto fail;
    scA[0] = (u8)((tickLo >> 19) | (tickHi << 13));
    scA[1] = (u8)((tickLo >> 27) | (tickHi << 5));
    scA[2] = (u8)(tickHi >> 3);
    scA[3] = (u8)(tickHi >> 11);
    scA[4] = (u8)(tickHi >> 19);
    res = sceSysconWriteScratchPad(16, scA, 8);
    if (res < 0)
        goto fail;

    // 0x714 - likewise persist the secure accumulator when one is set
    if (ctx.securePresent != 0) {
        u32 sLo = ctx.secureAccumLo;
        u32 sHi = ctx.secureAccumHi;
        res = sceSysconReadScratchPad(24, scB, 8);
        if (res < 0)
            goto fail;
        scB[0] = (u8)((sLo >> 19) | (sHi << 13));
        scB[1] = (u8)((sLo >> 27) | (sHi << 5));
        scB[2] = (u8)(sHi >> 3);
        scB[3] = (u8)(sHi >> 11);
        scB[4] = (u8)(sHi >> 19);
        res = sceSysconWriteScratchPad(24, scB, 8);
        if (res < 0)
            goto fail;
    }

    // 0x7A0 - re-arm the alarm against the new reference tick
    res = sceRtcSetAlarmTick((u64 *)&ctx.upperUnk);
    if (res < 0)
        goto fail;

    // 0x7B4 - deliver a deferred alarm notification, if one is pending
    intr = sceKernelCpuSuspendIntr();
    if (ctx.szStatus != 1)
        sceKernelNotifyCallback(ctx.rtc_cb, sceRtcIsAlarmed());
    ctx.szStatus = 0;
    sceKernelCpuResumeIntr(intr);

    sceKernelPowerUnlock(0);                     // 0x7F0
    pspSetK1(oldK1);
    return SCE_ERROR_OK;

fail:
    // 0x820 / 0x83C
    ctx.szStatus = 0;
    sceKernelPowerUnlock(0);
    pspSetK1(oldK1);
    return res;
}

// 0x929620CE is the driver-table alias of sceRtcSetCurrentTick.
s32 sceRtc_driver_929620CE(const u64 *tick) __attribute__((alias("sceRtcSetCurrentTick")));

/**
 * Set the current secure tick.
 *
 * Installs the tamper-resistant secure clock read back by
 * ::sceRtcGetCurrentSecureTick. The tick must lie beyond a fixed minimum so the
 * secure clock cannot be wound back. Records the base offset
 * (tick - systemTime), seeds the secure accumulator from the elapsed real time,
 * and persists the packed accumulator to the syscon scratchpad under the power
 * lock.
 *
 * @param tick Pointer to the u64 secure tick to install.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_INVALID_POINTER when @p tick is
 *         NULL, SCE_ERROR_PRIV_REQUIRED on a bad pointer,
 *         SCE_ERROR_INVALID_VALUE when @p tick is below the minimum, or a
 *         syscon error.
 */
// Subroutine sceRtc_driver_17C26C00 - Address 0x00000858 - Aliases: sceRtc_driver_66054C2A
// Exported in sceRtc_driver
s32 sceRtcSetCurrentSecureTick(const u64 *tick)
{
    int oldK1;
    s32 res;
    s32 intr;
    s64 sysWide;
    u8 scB[8];
    u32 sysLo, sysHi, tickLo, tickHi;

    // 0x884
    if (tick == NULL)
        return SCE_ERROR_INVALID_POINTER;

    oldK1 = pspShiftK1();
    // 0x898
    if (!pspK1PtrOk(tick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    tickLo = ((u32 *)tick)[0];
    tickHi = ((u32 *)tick)[1];
    // 0x8A0 - the secure clock may only ever move forward past a fixed minimum
    if (!(tickHi > 0x00E140B0
          || (tickHi == 0x00E140B0 && tickLo > 0xED539FFF))) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }

    sceKernelPowerLock(0);                        // 0x908
    sysWide = sceKernelGetSystemTimeWide();       // 0x910
    sysLo = ((u32 *)&sysWide)[0];
    sysHi = ((u32 *)&sysWide)[1];

    intr = sceKernelCpuSuspendIntr();             // 0x94C
    {
        u64 elapsed = ((((u64)sysHi << 32) | sysLo)
                       - (((u64)ctx.lastSysTimeHi << 32) | ctx.lastSysTimeLo))
                      + (((u64)ctx.accumHi << 32) | ctx.accumLo);
        u64 t    = ((u64)tickHi << 32) | tickLo;
        u64 sa   = t - elapsed;                    // 0x974 secure accumulator base
        u64 base = t - (((u64)sysHi << 32) | sysLo); // 0x998 GetCurrentSecureTick base

        ctx.secureAccumLo = (u32)sa;
        ctx.secureAccumHi = (u32)(sa >> 32);
        ctx.securePresent = 1;                     // 0x984
        ctx.upperSTick = (u32)base;
        ctx.lowerSTick = (u32)(base >> 32);
    }
    sceKernelCpuResumeIntr(intr);                 // 0x99C

    // 0x9A4 - persist the packed secure accumulator to the scratchpad
    res = sceSysconReadScratchPad(24, scB, 8);
    if (res < 0)
        goto fail;
    {
        u32 sLo = ctx.secureAccumLo;
        u32 sHi = ctx.secureAccumHi;
        scB[0] = (u8)((sLo >> 19) | (sHi << 13));
        scB[1] = (u8)((sLo >> 27) | (sHi << 5));
        scB[2] = (u8)(sHi >> 3);
        scB[3] = (u8)(sHi >> 11);
        scB[4] = (u8)(sHi >> 19);
    }
    res = sceSysconWriteScratchPad(24, scB, 8);
    if (res < 0)
        goto fail;

    sceKernelPowerUnlock(0);                      // 0xA1C
    pspSetK1(oldK1);
    return SCE_ERROR_OK;

fail:
    // 0xA30
    sceKernelPowerUnlock(0);
    pspSetK1(oldK1);
    return res;
}

// 0x66054C2A is the driver-table alias of sceRtcSetCurrentSecureTick.
s32 sceRtc_driver_66054C2A(const u64 *tick) __attribute__((alias("sceRtcSetCurrentSecureTick")));

/**
 * Set the current network (NP) tick.
 *
 * Stores the offset between the supplied tick and the current system time so
 * that ::sceRtcGetCurrentNetworkTick can later rebuild the tick as it advances
 * with the system clock. A NULL or zero tick clears the network tick.
 *
 * @param tick Pointer to the u64 tick to install, or NULL/zero to clear it.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_508BA64B - Address 0x00000A54 - Aliases: sceRtc_driver_508BA64B
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtc_508BA64B(u64 *tick)
{
    int oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_PRIV_REQUIRED;
    s32 intr;

    if (pspK1PtrOk(tick)) {
        intr = sceKernelCpuSuspendIntr();
        // 0xA94 - A NULL or all-zero tick simply clears the network tick.
        if (tick != NULL && (((u32 *)tick)[0] | ((u32 *)tick)[1]) != 0) {
            s64 tWide = sceKernelGetSystemTimeWide();
            // 0xB00 - mark the network tick present
            ctx.tickCleared = 1;
            // 0xB14 - store (tick - systemTime) as a 64-bit offset
            ctx.upperUTick = ((u32 *)tick)[0] - ((u32 *)&tWide)[0];
            ctx.lowerUTick = (((u32 *)tick)[1] - ((u32 *)&tWide)[1])
                             - (((u32 *)tick)[0] < ((u32 *)&tWide)[0]);
        } else {
            // 0xAB8
            ctx.tickCleared = 0;
        }
        sceKernelCpuResumeIntr(intr);
        res = SCE_ERROR_OK;
    }

    pspSetK1(oldK1);
    return res;
}

/**
 * Set (or clear) the RTC alarm.
 *
 * Programs the syscon hardware alarm so that it fires at the supplied tick and
 * remembers the alarm tick so ::sceRtcIsAlarmed and ::sceRtcGetAlarmTick can be
 * answered. A NULL or zero tick, or a tick in the past, disables the alarm.
 * The syscon alarm granularity is 500000 ticks (0.5 s) counted from the tick
 * last set with ::sceRtcSetCurrentTick, and the alarm may be at most ~24 hours
 * in the future for user-mode callers.
 *
 * @param tick Pointer to the u64 alarm tick, or NULL to clear the alarm.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_PRIV_REQUIRED on a bad pointer,
 *         SCE_ERROR_INVALID_VALUE when the alarm is too far in the future (or
 *         already elapsed) for a user-mode caller, or a syscon error.
 */
// Subroutine sceRtc_7D1FBED3 - Address 0x00000B28 - Aliases: sceRtc_driver_E09880CF
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcSetAlarmTick(const u64 *tick)
{
    int oldK1 = pspShiftK1();
    s32 alarm = -1;   /* syscon alarm value; -1 disables the alarm */
    s32 res;
    s32 intr;

    // 0xB30 - validate the pointer against the (shifted) $k1
    if (!pspK1PtrOk(tick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    // 0xB68/0xB7C - only compute an alarm value when an actual tick is given
    // and a current tick has already been established (setTick != 0).
    if (tick != NULL
        && (((u32 *)tick)[0] | ((u32 *)tick)[1]) != 0
        && (ctx.setTickLo | ctx.setTickHi) != 0) {

        u64 curTick;
        u32 tLo = ((u32 *)tick)[0];
        u32 tHi = ((u32 *)tick)[1];
        u32 cLo, cHi;
        int future;

        // 0xB94
        sceRtcGetCurrentTick(&curTick);
        cLo = ((u32 *)&curTick)[0];
        cHi = ((u32 *)&curTick)[1];

        // 0xBA4..0xD3C - is the requested tick in the future?
        if (tHi != cHi)
            future = (tHi > cHi);
        else
            future = (tLo >= cLo);

        if (!future) {
            // 0xD3C - alarm time already elapsed
            if (pspK1IsUserMode()) {
                pspSetK1(oldK1);
                return SCE_ERROR_INVALID_VALUE;   // 0x800001FE
            }
            alarm = 0;   /* kernel caller: fire immediately */
        } else {
            u64 base, want, quot;

            // 0xBC0 - user-mode alarms are limited to < ~24 hours ahead
            if (pspK1IsUserMode()) {
                u32 dLo = tLo - cLo;
                u32 dHi = tHi - cHi - (tLo < cLo);
                if (dHi > 20 || (dHi == 20 && dLo > 0x1DD75FFF)) {
                    pspSetK1(oldK1);
                    return SCE_ERROR_INVALID_VALUE;   // 0x800001FE
                }
            }

            // 0xBF8 - value = (alarmTick - setTick) / 500000, clamped
            base = ((u64)ctx.setTickHi << 32) | ctx.setTickLo;
            want = ((u64)tHi << 32) | tLo;
            quot = (want - base) / 500000ULL;
            if ((quot >> 32) != 0 || (u32)quot >= 0xFF00)
                alarm = -1;
            else
                alarm = (s32)(u32)quot;
        }
    }

    // 0xC58 - arm szStatus so a callback firing during the syscon write is noticed
    ctx.szStatus = 1;
    res = sceSysconWriteAlarm(alarm);
    if (res < 0) {
        // 0xCF8
        ctx.szStatus = 0;
        pspSetK1(oldK1);
        return res;
    }

    intr = sceKernelCpuSuspendIntr();
    // 0xC94 - remember the alarm tick (0 when clearing)
    if (tick != NULL) {
        ctx.upperUnk = ((u32 *)tick)[0];
        ctx.lowerUnk = ((u32 *)tick)[1];
    } else {
        ctx.upperUnk = 0;
        ctx.lowerUnk = 0;
    }
    // 0xCA0 - if the alarm fired meanwhile (szStatus bumped to 2), notify now
    if (ctx.szStatus != 1) {
        ctx.szStatus = 0;
        sceKernelNotifyCallback(ctx.rtc_cb, sceRtcIsAlarmed());
    }
    sceKernelCpuResumeIntr(intr);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Get the currently programmed alarm tick.
 *
 * @param tick Pointer to a u64 that receives the alarm tick (0 when no alarm
 *             is set).
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_INVALID_POINTER when @p tick is
 *         NULL, SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_C2DDBEB5 - Address 0x00000D5C - Aliases:
// sceRtc_driver_366669D6
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetAlarmTick(u64 *tick)
{
    s32 shiftedK1 = pspGetK1() << 11;
    u64 *oldTick = tick;
    s32 res = SCE_ERROR_INVALID_POINTER;

    if (oldTick != NULL) {
        if ((shiftedK1 & (int)tick) >= 0) {
            ((u32 *)oldTick)[0] = ctx.upperUnk;   // 0x4748 - alarm tick (lo)
            ((u32 *)oldTick)[1] = ctx.lowerUnk;   // 0x474C - alarm tick (hi)
            res = SCE_ERROR_OK;
        } else {
            res = SCE_ERROR_PRIV_REQUIRED;
        }
    }

    return res;
}

/**
 * Query whether the RTC alarm has gone off.
 *
 * @return 1 when the alarm is set and the current tick has reached it, 0 when
 *         no alarm is set or it has not fired yet, or a syscon error (< 0).
 */
// Subroutine sceRtc_81FCDA34 - Address 0x00000DA0 - Aliases: sceRtc_driver_CF76CFE5
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcIsAlarmed(void)
{
    int oldK1 = pspGetK1();
    s32 res = SCE_ERROR_OK;

    // 0xDB4 - nothing to report unless an alarm tick is set
    if ((ctx.upperUnk | ctx.lowerUnk) != 0) {
        res = sceSysconIsAlarmed();
        // 0xDF4 - shift $k1 for the upcoming sceRtcGetCurrentTick
        pspSetK1(oldK1 << 11);
        /* The syscon alarm fired: confirm the current tick reached the alarm. */
        if (res == 1) {
            u64 curTick;
            sceRtcGetCurrentTick(&curTick);
            if (((u32 *)&curTick)[1] < ctx.lowerUnk)
                res = SCE_ERROR_OK;                 // 0 - alarm still in the future
            else if (((u32 *)&curTick)[1] == ctx.lowerUnk
                     && ((u32 *)&curTick)[0] < ctx.upperUnk)
                res = SCE_ERROR_OK;                 // 0 - alarm still in the future
            else
                res = 1;                            // alarmed
        }
    }

    pspSetK1(oldK1);
    return res;
}

// TODO: Fix this. Needs to be revised.
// Subroutine sceRtc_FB3B18CD - Address 0x00000E54 - Aliases: sceRtc_driver_530A903E
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcRegisterCallback(SceUID id)
{
    int oldK1 = pspShiftK1();
    //SceUID *oldID = (SceUID *)id;
    s32 res = SCE_ERROR_OK;
    //s16 temp = 2;
    //SceSysmemUidCB **cbUID;
    //s32 intr;

    //if (sceKernelGetThreadmanIdType() != SCE_KERNEL_TMID_Callback) {
        res = SCE_ERROR_INVALID_ID;
    //} else {
        //SceUID uid = sceKernelGetUIDcontrolBlock(id, cbUID);
        //a1 = pspGetK1() >> 31;
        //a0 = 2;
        //if (uid != SCE_ERROR_OK) {
        //    res = SCE_ERROR_PRIV_REQUIRED;
        //} else {
            if ((pspGetK1() >> 31) != 0) {
                //temp = (u16)id[11] & 2;
            } else {
                res = SCE_ERROR_ALREADY;
            }

            //intr = sceKernelCpuSuspendIntr();

            if (ctx.rtc_cb < 0) {
                ctx.rtc_cb = id;
                res = SCE_ERROR_OK;
                //sceKernelNotifyCallback(oldID, sceRtcIsAlarmed());
            }

            //sceKernelCpuResumeIntr(intr);
        //}
    //}

    pspSetK1(oldK1);
    return res;
}

/**
 * Get the current tick.
 *
 * The tick is rebuilt from the base offset installed by
 * ::sceRtcSetCurrentTick plus the amount the system timer has advanced since.
 *
 * @param tick Pointer to a u64 that receives the current tick.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_NOT_INITIALIZED (with @p tick set
 *         to the default epoch tick) when no tick has been set, or
 *         SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_3F7AD767 - Address 0x00000F40 - Aliases: sceRtc_driver_3F7AD767
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetCurrentTick(u64 *tick)
{
    u64 *oldTick = tick;
    int oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_PRIV_REQUIRED;

    if (pspK1PtrOk(tick)) {
        // 0xF74 - no tick set yet: hand back the default epoch tick
        if (ctx.currPresent == 0) {
            ((u32 *)oldTick)[0] = 0xB3A14000;   // 0x00DDDEF8B3A14000 default tick
            ((u32 *)oldTick)[1] = 0x00DDDEF8;
            res = SCE_ERROR_NOT_INITIALIZED;
        } else {
            s64 tWide = sceKernelGetSystemTimeWide();
            ((u32 *)oldTick)[0] = ctx.upperCTick + ((u32 *)&tWide)[0];
            ((u32 *)oldTick)[1] = (ctx.lowerCTick + ((u32 *)&tWide)[1]) + (((u32 *)oldTick)[0] < ((u32 *)&tWide)[0]);
            res = SCE_ERROR_OK;
        }
    }

    pspSetK1(oldK1);
    return res;
}

/**
 * Get the current secure tick.
 *
 * As ::sceRtcGetCurrentTick, but for the tamper-resistant secure clock
 * installed with ::sceRtcSetCurrentSecureTick.
 *
 * @param tick Pointer to a u64 that receives the current secure tick.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_NOT_INITIALIZED (with @p tick set
 *         to the default epoch tick) when no secure tick has been set, or
 *         SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_driver_B44BDAED - Address 0x00000FFC - Aliases: sceRtc_driver_CEEF238F
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetCurrentSecureTick(u64 *tick)
{
    u64 *oldTick = tick;
    int oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_PRIV_REQUIRED;

    if (pspK1PtrOk(tick)) {
        // 0x1030 - no secure tick set yet: hand back the default epoch tick
        if (ctx.securePresent == 0) {
            ((u32 *)oldTick)[0] = 0xB3A14000;   // 0x00DDDEF8B3A14000 default tick
            ((u32 *)oldTick)[1] = 0x00DDDEF8;
            res = SCE_ERROR_NOT_INITIALIZED;
        } else {
            s64 tWide = sceKernelGetSystemTimeWide();
            ((u32 *)oldTick)[0] = ctx.upperSTick + ((u32 *)&tWide)[0];
            ((u32 *)oldTick)[1] = (ctx.lowerSTick + ((u32 *)&tWide)[1]) + (((u32 *)oldTick)[0] < ((u32 *)&tWide)[0]);
            res = SCE_ERROR_OK;
        }
    }

    pspSetK1(oldK1);
    return res;
}

/**
 * Get the current network (NP) tick.
 *
 * @param tick Pointer to a u64 that receives the network tick.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_NOT_INITIALIZED (with @p tick set
 *         to 0) when no network tick has been installed, or
 *         SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_F5FCC995 - Address 0x000010B8 - Aliases: sceRtc_driver_ED15334F
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetCurrentNetworkTick(u64 *tick)
{
    u64 *oldTick = tick;
    int oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_PRIV_REQUIRED;

    if (pspK1PtrOk(tick)) {
        // 0x10EC - has a network tick been installed? (ctx.tickCleared flag)
        if (ctx.tickCleared == 0) {
            ((u32 *)oldTick)[0] = 0;
            ((u32 *)oldTick)[1] = 0;
            res = SCE_ERROR_NOT_INITIALIZED;
        } else {
            s64 tWide = sceKernelGetSystemTimeWide();
            ((u32 *)oldTick)[0] = ctx.upperUTick + ((u32 *)&tWide)[0];
            ((u32 *)oldTick)[1] = (ctx.lowerUTick + ((u32 *)&tWide)[1]) + (((u32 *)oldTick)[0] < ((u32 *)&tWide)[0]);
            res = SCE_ERROR_OK;
        }
    }

    pspSetK1(oldK1);
    return res;
}

// Subroutine sceRtc_203CEB0D - Address 0x0000116C - Aliases: sceRtc_driver_7C6E9610
// Exported in sceRtc
// Exported in sceRtc_driver
// Doesnt use stack at all.
s32 sceRtcGetLastReincarnatedTime(u64 *tick)
{
    /* Stackless pointer check: (k1 << 11) & tick must be non-negative. */
    if ((((int)pspGetK1() << 11) & (int)tick) < 0)
        return SCE_ERROR_PRIV_REQUIRED;

    if (ctx.currPresent == 0) {
        /* Never set: hand back the 1980-01-01 00:00:00 default tick. */
        *tick = 0x00DDDEF8B3A14000ULL;
        return SCE_ERROR_NOT_INITIALIZED;
    }

    /*
     * The tick at the last SetCurrentTick, without the half-second steps that
     * the periodic adjustment has since applied: base + elapsed - accumulator
     * - tickUnk * 500000.
     */
    *tick = (((u64)ctx.lowerCTick << 32) | ctx.upperCTick)
          + (((u64)ctx.lastSysTimeHi << 32) | ctx.lastSysTimeLo)
          - (((u64)ctx.accumHi << 32) | ctx.accumLo)
          - (u64)ctx.tickUnk * 500000;
    return SCE_ERROR_OK;
}

// Subroutine sceRtc_62685E98 - Address 0x00001250 - Aliases: sceRtc_driver_E98FEC46
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetLastAdjustedTime(u64 *tick)
{
    /* Stackless pointer check: (k1 << 11) & tick must be non-negative. */
    if ((((int)pspGetK1() << 11) & (int)tick) < 0)
        return SCE_ERROR_PRIV_REQUIRED;

    if (ctx.currPresent == 0) {
        /* Never set: hand back the 1980-01-01 00:00:00 default tick. */
        *tick = 0x00DDDEF8B3A14000ULL;
        return SCE_ERROR_NOT_INITIALIZED;
    }

    /* The tick at the last adjustment: base + elapsed - accumulator. */
    *tick = (((u64)ctx.lowerCTick << 32) | ctx.upperCTick)
          + (((u64)ctx.lastSysTimeHi << 32) | ctx.lastSysTimeLo)
          - (((u64)ctx.accumHi << 32) | ctx.accumLo);
    return SCE_ERROR_OK;
}

// DONE! TODO: Fixme
// Subroutine module_start - Address 0x00001308
s32 module_start(s32 argc, void *argp)
{
    (void)argc;
    (void)argp;

    rtcContext *rtc = (rtcContext *)&ctx;

    /* Initialize the data. */
    memset(rtc, 0, sizeof(rtcContext));
    ctx.rtc_cb = -1;

    sceRtc_driver_852255B8();
    registerFunctions();
    sceSysconSetAlarmCallback(primaryCallback, NULL);
    sceKernelRegisterSysEventHandler(&rtc_handler);

    /* A game that was alarmed before standby disarms its alarm on start. */
    if (sceKernelApplicationType() == SCE_INIT_APPLICATION_GAME) {
        sceRtcSetAlarmTick(NULL);
    }

    return SCE_ERROR_OK;
}

// DONE! TODO: Fixme.
// Subroutine module_reboot_before - Address 0x000013AC
s32 module_reboot_before(s32 argc, void *argp)
{
    (void)argc;
    (void)argp;

    sceRtcSetAlarmTick(0);
    sceSysconSetAlarmCallback(NULL, NULL);
    sceKernelUnregisterSysEventHandler(&rtc_handler);

    return SCE_ERROR_OK;
}

// DONE! TODO: Fixme.
// Subroutine sceRtc_driver_912BEE56 - Address 0x000013E4
// Exported in sceRtc_driver
s32 sceRtcInit(void)
{
    rtcContext *rtc = (rtcContext *)&ctx;

    /* Initialize the data. */
    memset(rtc, 0, sizeof(rtcContext));
    ctx.rtc_cb = -1;

    sceRtc_driver_852255B8();
    registerFunctions();
    sceSysconSetAlarmCallback(primaryCallback, NULL);
    sceKernelRegisterSysEventHandler(&rtc_handler);

    return SCE_ERROR_OK;
}

// Subroutine sceRtc_driver_CE27DE2F - Address 0x00001464
// Exported in sceRtc_driver
s32 sceRtcEnd(void)
{
    sceSysconSetAlarmCallback(NULL, NULL);
    sceKernelUnregisterSysEventHandler(&rtc_handler);
    return SCE_ERROR_OK;
}

// DONE! ASM OK! - Guess it was never implemented :(
// Subroutine sceRtc_driver_9CC2797E - Address 0x00001494
// Exported in sceRtc_driver
s32 sceRtcSuspend(void)
{
    return SCE_ERROR_OK;
}

// DONE!
// Subroutine sceRtc_driver_48D07D70 - Address 0x0000149C
// Exported in sceRtc_driver
s32 sceRtcResume(void)
{
    sceRtc_driver_852255B8();
    return SCE_ERROR_OK;
}

/**
 * Clear the "tick present" flags, forcing the next tick query to report the
 * default epoch tick until a tick is installed again.
 */
// Subroutine sceRtc_driver_1C1859DF - Address 0x000014BC
// Exported in sceRtc_driver
s32 sceRtc_driver_1C1859DF(void)
{
    ctx.currPresent = 0;
    ctx.securePresent = 0;
    ctx.tickCleared = 0;
    return SCE_ERROR_OK;
}

// DONE! ASM OK!
// Subroutine sceRtc_driver_DFF30673 - Address 0x000014D8
// Exported in sceRtc_driver
//sceRtc(set)(flags/(upper/lower)ticks)?
s32 sceRtc_driver_DFF30673(u32 a0, u32 a1, u32 a2, u32 a3)
{
    s32 intr = sceKernelCpuSuspendIntr();
    ctx.cUnk = a3;
    ctx.bUnk = a1;
    ctx.dUnk = a2;
    ctx.aUnk = a0;
    sceKernelCpuResumeIntr(intr);
    return SCE_ERROR_OK;
}

// DONE! ASM OK! - Branch invertion won't matter here.
// Subroutine sceRtc_6A676D2D - Address 0x00001544 - Aliases: sceRtc_driver_7D8E37E1
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcUnregisterCallback(SceUID cb)
{
    s32 res = SCE_ERROR_NOT_FOUND;
    if (ctx.rtc_cb == cb) {
        ctx.rtc_cb = -1;
        res = SCE_ERROR_OK;
    }

    return res;
}

// DONE! TODO: Revise and verify.
// Subroutine sceRtc_4CFA57B0 - Address 0x00001574 - Aliases: sceRtc_driver_4CFA57B0
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetCurrentClock(pspTime *time, int tz)
{
    int oldK1 = pspShiftK1();
    pspTime *oldTime = (pspTime *) time;
    int oldTZ = tz;
    s32 res = SCE_ERROR_OK;

    if (pspK1PtrOk(time)) {
        sceRtcGetCurrentTick((u64 *)oldTime);
        sceRtcTickAddMinutes((u64 *)oldTime, (u64 *)oldTime, (u64)oldTZ);
        sceRtcSetTick(oldTime, (u64 *)oldTime);
    } else {
        res = SCE_ERROR_PRIV_REQUIRED;
    }

    pspSetK1(oldK1);
    return res;
}

// DONE! TODO: Revise!
// Subroutine sceRtc_E7C27D1B - Address 0x00001604 - Aliases: sceRtc_driver_9012B140
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetCurrentClockLocalTime(pspTime *time)
{
    int oldK1 = pspShiftK1();

    if ((oldK1 & (int)time) < 0) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    pspSetK1(oldK1);
    // Upper and Lower time?
    return sceRtcGetCurrentClock(time, ctx.cUnk + ctx.dUnk);
}

// Subroutine sceRtc_011F03C1 - Address 0x00001660 - Aliases: sceRtc_029CA3B3, sceRtc_driver_011F03C1, sceRtc_driver_C0F36B91
// Exported in sceRtc
// Exported in sceRtc_driver
s64 sceRtcGetAccumulativeTime(void)
{
    /*
     * The current tick reconstructed live from the accumulator state:
     * tickUnk * 500000 + accumulator + (system time now - sampled system time).
     */
    return (s64)((u64)ctx.tickUnk * 500000
               + (((u64)ctx.accumHi << 32) | ctx.accumLo)
               + ((u64)sceKernelGetSystemTimeWide()
                  - (((u64)ctx.lastSysTimeHi << 32) | ctx.lastSysTimeLo)));
}

// DONE! TODO: Verify
// Subroutine sceRtc_34885E0D - Address 0x000016F8 - Aliases: sceRtc_driver_4E267E02
// Exported in sceRtc
// Exported in sceRtc_driver
void sceRtcConvertUtcToLocalTime(u64 *tickUTC, const u64 *tickLocal)
{
    u64 res = ctx.dUnk + ctx.cUnk;
    sceRtcTickAddMinutes(tickUTC, tickLocal, res);
}

// DONE!
// Subroutine sceRtc_779242A2 - Address 0x00001734 - Aliases: sceRtc_driver_3E66CB7E
// Exported in sceRtc
// Exported in sceRtc_driver
void sceRtcConvertLocalTimeToUTC(const u64 *tickLocal, u64 *tickUTC)
{
    u64 res = -(ctx.dUnk + ctx.cUnk);
    sceRtcTickAddMinutes(tickUTC, tickLocal, res);
}

/*
 * Number of days in each month, for a common year (indices 0-11) and a leap
 * year (indices 12-23). Address 0x000043B4 in the retail module.
 */
static const s8 g_daysInMonth[24] = {
    31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31,   /* common year */
    31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31,   /* leap year */
};

/**
 * Test whether a year is a leap year.
 *
 * @param year The (proleptic Gregorian) year, must be positive.
 *
 * @return 1 if @p year is a leap year, 0 if not, SCE_ERROR_INVALID_ARGUMENT if
 *         @p year is not positive.
 */
// Subroutine sceRtc_42307A17 - Address 0x00001774 - Aliases: sceRtc_driver_00F66D06
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcIsLeapYear(int year)
{
    if (year <= 0)
        return SCE_ERROR_INVALID_ARGUMENT;

    if (year % 400 == 0)
        return 1;
    if (year % 100 == 0)
        return 0;

    return (year % 4 == 0);
}

/**
 * Get the number of days in a month.
 *
 * @param year  The year the month falls in (leap years have a 29-day February).
 * @param month The month, 1 (January) to 12 (December).
 *
 * @return The day count (28-31), or SCE_ERROR_INVALID_ARGUMENT if @p year or
 *         @p month is out of range.
 */
// Subroutine sceRtc_05EF322C - Address 0x000017DC - Aliases: sceRtc_driver_1DAB3CF3
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetDaysInMonth(int year, int month)
{
    if (year < 1 || month < 1 || month >= 13)
        return SCE_ERROR_INVALID_ARGUMENT;

    if (sceRtcIsLeapYear(year))
        return g_daysInMonth[month + 11];

    return g_daysInMonth[month - 1];
}

/**
 * Validate a broken-down date.
 *
 * Fields are checked in order; the first invalid one determines the result.
 *
 * @param date The date to check.
 *
 * @return SCE_ERROR_OK if every field is in range, otherwise the matching
 *         ::pspRtcCheckValidErrors code for the first field that is not.
 */
// Subroutine sceRtc_4B1B5E82 - Address 0x0000184C - Aliases: sceRtc_driver_4B1B5E82
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcCheckValid(const pspTime *date)
{
    int days;

    if (date->year == 0 || date->year >= 10000)
        return PSP_TIME_INVALID_YEAR;
    if (date->month == 0 || date->month >= 13)
        return PSP_TIME_INVALID_MONTH;

    days = sceRtcIsLeapYear(date->year) ? g_daysInMonth[date->month + 11]
                                        : g_daysInMonth[date->month - 1];
    if (date->day == 0 || (s32)date->day > days)
        return PSP_TIME_INVALID_DAY;

    if (date->hour >= 24)
        return PSP_TIME_INVALID_HOUR;
    if (date->minutes >= 60)
        return PSP_TIME_INVALID_MINUTES;
    if (date->seconds >= 60)
        return PSP_TIME_INVALID_SECONDS;
    if (date->microseconds > 999999)
        return PSP_TIME_INVALID_MICROSECONDS;

    return SCE_ERROR_OK;
}

/**
 * Convert a date to a packed MS-DOS date/time.
 *
 * The result is (dosDate << 16) | dosTime, with
 * dosDate = ((year - 1980) << 9) | (month << 5) | day and
 * dosTime = (hour << 11) | (minutes << 5) | (seconds / 2).
 *
 * @param date    The date to convert (year must be 1980..2107).
 * @param dosTime Receives the packed value.
 *
 * @return SCE_ERROR_OK, SCE_ERROR_PRIV_REQUIRED on a bad pointer, or -1 if the
 *         year is out of the representable 1980..2107 range (in which case
 *         @p dosTime is set to 0 or to the saturated maximum).
 */
// Subroutine sceRtc_36075567 - Address 0x00001938 - Aliases: sceRtc_driver_A4A5BF1B
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetDosTime(pspTime *date, u32 *dosTime)
{
    s32 oldK1 = pspShiftK1();
    u32 year;

    if (!pspK1PtrOk(date) || !pspK1PtrOk(dosTime)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    year = date->year;
    if (year < 1980) {
        if (dosTime != NULL)
            *dosTime = 0;
        pspSetK1(oldK1);
        return -1;
    }
    if (year >= 2108) {
        if (dosTime != NULL)
            *dosTime = 0xFF9FBF7D;       /* saturated 2107-12-31 23:59:58 */
        pspSetK1(oldK1);
        return -1;
    }

    if (dosTime != NULL) {
        u32 dosDate = (((year - 1980) & 0x7F) << 9)
                    | ((u32)(date->month & 0xF) << 5)
                    | (date->day & 0x1F);
        u32 dosTm   = ((u32)(date->hour & 0x1F) << 11)
                    | ((u32)(date->minutes & 0x3F) << 5)
                    | ((date->seconds >> 1) & 0x1F);
        *dosTime = (dosDate << 16) | dosTm;
    }

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Convert a date to a Win32 FILETIME (100-ns intervals since 1601-01-01).
 *
 * @param date      The date to convert.
 * @param win32Time Receives the FILETIME value.
 *
 * @return SCE_ERROR_OK, SCE_ERROR_PRIV_REQUIRED on a bad pointer, or
 *         SCE_ERROR_INVALID_VALUE when @p date precedes 1601 (then
 *         @p win32Time is set to 0).
 */
// Subroutine sceRtc_CF561893 - Address 0x00001A14
// Exported in sceRtc
s32 sceRtcGetWin32FileTime(pspTime *date, u64 *win32Time)
{
    s32 oldK1 = pspShiftK1();
    u64 tick;

    if (!pspK1PtrOk(date) || !pspK1PtrOk(win32Time)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    sceRtcGetTick(date, &tick);
    if (tick < RTC_WIN32_EPOCH_TICKS) {
        if (win32Time != NULL)
            *win32Time = 0;
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }

    if (win32Time != NULL)
        *win32Time = (tick - RTC_WIN32_EPOCH_TICKS) * 10;

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Convert a date to a 64-bit Unix time (seconds since 1970-01-01).
 *
 * @param date The date to convert.
 * @param time Receives the seconds count.
 *
 * @return SCE_ERROR_OK, SCE_ERROR_PRIV_REQUIRED on a bad pointer, or
 *         SCE_ERROR_INVALID_VALUE when @p date precedes the Unix epoch (then
 *         @p time is set to 0).
 */
// Subroutine sceRtc_E1C93E47 - Address 0x00001B34 - Aliases: sceRtc_driver_94225550
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetTime64_t(const pspTime *date, u64 *time)
{
    s32 oldK1 = pspShiftK1();
    u64 tick;

    if (!pspK1PtrOk(date) || !pspK1PtrOk(time)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    sceRtcGetTick(date, &tick);
    if (tick < RTC_UNIX_EPOCH_TICKS) {
        if (time != NULL)
            *time = 0;
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }

    if (time != NULL)
        *time = (tick - RTC_UNIX_EPOCH_TICKS) / TICKS_PER_SECOND;

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Convert a date to a 32-bit Unix time (seconds since 1970-01-01).
 *
 * @param date The date to convert.
 * @param time Receives the seconds count.
 *
 * @return SCE_ERROR_OK, SCE_ERROR_PRIV_REQUIRED on a bad pointer, or
 *         SCE_ERROR_INVALID_VALUE when @p date is out of the representable
 *         1970..2038 range (then @p time is clamped to 0 or INT_MAX).
 */
// Subroutine sceRtc_27C4594C - Address 0x00001C3C - Aliases: sceRtc_driver_E86D8FC0
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetTime_t(const pspTime *date, u32 *time)
{
    s32 oldK1 = pspShiftK1();
    u64 tick;

    if (!pspK1PtrOk(date) || !pspK1PtrOk(time)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    sceRtcGetTick(date, &tick);
    if (tick < RTC_UNIX_EPOCH_TICKS) {
        if (time != NULL)
            *time = 0;
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }
    /* epoch + INT_MAX seconds, i.e. 2038-01-19 03:14:07 */
    if (tick > 0x00E4611EFF2BBFFFULL) {
        if (time != NULL)
            *time = 0x7FFFFFFF;
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }

    if (time != NULL)
        *time = (u32)((tick - RTC_UNIX_EPOCH_TICKS) / TICKS_PER_SECOND);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Convert a tick to a broken-down date.
 *
 * The tick counts microseconds since 0001-01-01 00:00:00 in the proleptic
 * Gregorian calendar. The day count is split off and resolved to a calendar
 * date with 400/100/4-year chunking followed by a per-year and a per-month
 * walk; the microsecond remainder becomes the time of day.
 *
 * @param date Receives the date.
 * @param tick The tick to convert.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED if a user-mode caller
 *         passed a kernel pointer.
 */
// Subroutine sceRtc_7ED29E40 - Address 0x00001D74 - Aliases: sceRtc_driver_7ED29E40, sceRtc_driver_E7B3ABF4
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcSetTick(pspTime *date, const u64 *tick)
{
    s32 oldK1 = pspShiftK1();
    u64 t;
    u64 rem;
    s32 days;
    s32 secOfDay;
    const s8 *row;
    int year;
    int m;

    if (!pspK1PtrOk(date) || !pspK1PtrOk(tick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    t = *tick;
    days = (s32)(t / TICKS_PER_DAY);
    rem = t - (u64)days * TICKS_PER_DAY;          /* microseconds into the day */

    secOfDay = (s32)(rem / TICKS_PER_SECOND);
    date->microseconds = (u32)(rem - (u64)secOfDay * TICKS_PER_SECOND);
    date->seconds = secOfDay % 60;
    date->minutes = (secOfDay / 60) % 60;
    date->hour = secOfDay / 3600;

    /* Resolve the day count (from 0001-01-01) to a year. */
    year = 1;
    if (days > 146096) {                          /* whole 400-year cycles */
        s32 n = days / 146097;
        year += n * 400;
        days -= n * 146097;
    }
    if (days > 36523) {                           /* whole centuries */
        s32 n = days / 36524;
        year += n * 100;
        days -= n * 36524;
        if (days == 0) {                          /* last day of a non-leap century */
            days = 365;
            year -= 1;
        }
    }
    if (days >= 1461) {                           /* whole 4-year cycles */
        s32 n = days / 1461;
        year += n * 4;
        days -= n * 1461;
    }
    for (;;) {                                    /* remaining whole years */
        s32 daysInYear = sceRtcIsLeapYear(year) ? 366 : 365;
        if (days < daysInYear)
            break;
        days -= daysInYear;
        year += 1;
    }
    date->year = year;

    /* `days` is now the zero-based day of the year; walk the month lengths. */
    row = sceRtcIsLeapYear(year) ? &g_daysInMonth[12] : &g_daysInMonth[0];
    for (m = 0; days >= row[m]; m++)
        days -= row[m];

    date->month = m + 1;
    date->day = days + 1;

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Convert a broken-down date to a tick.
 *
 * The year must be 1-9999; the month is clamped to 1-12 and the other fields
 * are taken as given. The result counts microseconds since 0001-01-01
 * 00:00:00 (proleptic Gregorian).
 *
 * @param date The date to convert.
 * @param tick Receives the tick; may be NULL to validate @p date only.
 *
 * @return SCE_ERROR_OK, SCE_ERROR_PRIV_REQUIRED if a user-mode caller passed a
 *         kernel pointer, or SCE_ERROR_INVALID_VALUE if the year is out of range.
 */
// Subroutine sceRtc_6FF40ACC - Address 0x000020B0 - Aliases: sceRtc_driver_6FF40ACC
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetTick(const pspTime *date, u64 *tick)
{
    s32 oldK1 = pspShiftK1();
    u64 days;
    const s8 *row;
    int year;
    int month;
    int m;

    if (!pspK1PtrOk(date) || !pspK1PtrOk(tick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    year = date->year;
    if (year < 1 || year > 9999) {
        pspSetK1(oldK1);
        return SCE_ERROR_INVALID_VALUE;
    }

    /* Days from 0001-01-01 to the first of January of `year`. */
    days = (u64)(s32)(year * 365 + (year + 3) / 4 - (year + 99) / 100
                      + (year + 399) / 400 - 366);

    month = date->month;
    if (month == 0)
        month = 1;
    else if (month > 12)
        month = 12;

    row = sceRtcIsLeapYear(year) ? &g_daysInMonth[12] : &g_daysInMonth[0];
    for (m = 0; m < month - 1; m++)
        days += row[m];

    days += date->day - 1;

    if (tick != NULL) {
        *tick = ((((days * 24 + date->hour) * 60 + date->minutes) * 60
                  + date->seconds) * TICKS_PER_SECOND) + date->microseconds;
    }

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Add a (signed) number of months to a tick.
 *
 * The month and year are advanced with calendar arithmetic; if the resulting
 * day would overflow the new month (e.g. the 31st rolled into February) it is
 * clamped to the last day of that month.
 */
// Subroutine sceRtc_DBF74F1B - Address 0x00002354 - Aliases: sceRtc_driver_E45726F6
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddMonths(u64 *destTick, const u64 *srcTick, int numMonths)
{
    s32 oldK1 = pspShiftK1();
    pspTime date;
    int totalMonths;
    int days;

    if (!pspK1PtrOk(destTick) || !pspK1PtrOk(srcTick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    sceRtcSetTick(&date, srcTick);

    totalMonths = date.year * 12 + date.month + numMonths;
    date.year = (totalMonths - 1) / 12;
    date.month = ((totalMonths - 1) % 12) + 1;

    days = sceRtcGetDaysInMonth(date.year, date.month);
    if ((s32)date.day > days)
        date.day = days;

    sceRtcGetTick(&date, destTick);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Add a (signed) number of years to a tick.
 *
 * Only the year changes; a February 29th that lands in a common year is
 * clamped to the 28th.
 */
// Subroutine sceRtc_42842C77 - Address 0x00002450 - Aliases: sceRtc_driver_AAAE90FF
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddYears(u64 *destTick, const u64 *srcTick, int numYears)
{
    s32 oldK1 = pspShiftK1();
    pspTime date;
    int days;

    if (!pspK1PtrOk(destTick) || !pspK1PtrOk(srcTick)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    sceRtcSetTick(&date, srcTick);

    date.year += numYears;

    days = sceRtcGetDaysInMonth(date.year, date.month);
    if ((s32)date.day > days)
        date.day = days;

    sceRtcGetTick(&date, destTick);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

// DONE! ASM OK!
// Subroutine sceRtc_C41C2853 - Address 0x00002500 - Aliases: sceRtc_driver_C41C2853, sceRtc_driver_C66D9686
// Exported in sceRtc
// Exported in sceRtc_driver
u32 sceRtcGetTickResolution(void)
{
    return TICKS_PER_SECOND;
}

// Subroutine sceRtc_57726BC1 - Address 0x0000250C - Aliases: sceRtc_driver_321A839A
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcGetDayOfWeek(int year, int month, int day)
{
    int monthAdj, yearAdj;

    /* Treat January and February as months 13 and 14 of the previous year. */
    if (month <= 2) {
        monthAdj = month + 12;
        yearAdj = year - 1;
    } else {
        monthAdj = month;
        yearAdj = year;
    }

    return (day + (13 * monthAdj + 8) / 5
            + yearAdj + yearAdj / 4 - yearAdj / 100 + yearAdj / 400) % 7;
}

/**
 * Fill a date from a packed MS-DOS date/time (inverse of ::sceRtcGetDosTime).
 *
 * @param date    Receives the unpacked date (microseconds set to 0).
 * @param dosTime The packed MS-DOS value.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED on a bad @p date pointer.
 */
// Subroutine sceRtc_F006F264 - Address 0x000025D4 - Aliases: sceRtc_driver_74772CCC
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcSetDosTime(pspTime *date, u32 dosTime)
{
    s32 oldK1 = pspShiftK1();
    u32 dosDate = dosTime >> 16;
    u32 dosTm   = dosTime & 0xFFFF;

    if (!pspK1PtrOk(date)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    date->year        = (u16)((dosDate >> 9) + 1980);
    date->month       = (u16)((dosDate >> 5) & 0xF);
    date->day         = (u16)(dosDate & 0x1F);
    date->hour        = (u16)(dosTm >> 11);
    date->minutes     = (u16)((dosTm >> 5) & 0x3F);
    date->seconds     = (u16)((dosTm & 0x1F) << 1);
    date->microseconds = 0;

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Fill a date from a Win32 FILETIME (100-ns intervals since 1601-01-01).
 *
 * @param date      Receives the converted date.
 * @param win32Time The FILETIME value.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED on a bad @p date pointer.
 */
// Subroutine sceRtc_7ACE4C04 - Address 0x00002638 - Aliases: sceRtc_driver_CEF8FE8E
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcSetWin32FileTime(pspTime *date, u64 win32Time)
{
    s32 oldK1 = pspShiftK1();
    u64 tick;

    if (!pspK1PtrOk(date)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    tick = win32Time / 10 + RTC_WIN32_EPOCH_TICKS;
    sceRtcSetTick(date, &tick);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Fill a broken-down date from a 64-bit Unix time (seconds since 1970).
 *
 * @param date Receives the converted date.
 * @param time Seconds since the Unix epoch.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED if a user-mode caller
 *         passed a kernel pointer in @p date.
 */
// Subroutine sceRtc_1909C99B - Address 0x000026DC - Aliases: sceRtc_driver_CF4E0EE0
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcSetTime64_t(pspTime *date, u64 time)
{
    s32 oldK1 = pspShiftK1();
    u64 tick;

    if (!pspK1PtrOk(date)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    tick = time * TICKS_PER_SECOND + RTC_UNIX_EPOCH_TICKS;
    sceRtcSetTick(date, &tick);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Fill a broken-down date from a 32-bit Unix time (seconds since 1970).
 *
 * @param date Receives the converted date.
 * @param time Seconds since the Unix epoch.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED on a bad @p date pointer.
 */
// Subroutine sceRtc_3A807CC8 - Address 0x00002778 - Aliases: sceRtc_driver_40B07E72
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcSetTime_t(pspTime *date, u32 time)
{
    return sceRtcSetTime64_t(date, (u64)time);
}

/**
 * Add a raw tick count to a tick.
 *
 * @param destTick Receives @p srcTick + @p numTicks.
 * @param srcTick  The base tick.
 * @param numTicks The number of ticks (microseconds) to add.
 *
 * @return SCE_ERROR_OK on success, SCE_ERROR_PRIV_REQUIRED if a user-mode
 *         caller passed a kernel pointer.
 */
// Subroutine sceRtc_44F45E05 - Address 0x00002798 - Aliases: sceRtc_driver_44F45E05
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddTicks(u64 *destTick, const u64 *srcTick, u64 numTicks)
{
    s32 oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_PRIV_REQUIRED;

    if (pspK1PtrOk(destTick) && pspK1PtrOk(srcTick)) {
        u32 addLo = (u32)numTicks;
        u32 lo = ((const u32 *)srcTick)[0] + addLo;

        ((u32 *)destTick)[0] = lo;
        ((u32 *)destTick)[1] = ((const u32 *)srcTick)[1] + (u32)(numTicks >> 32)
                               + (lo < addLo);
        res = SCE_ERROR_OK;
    }

    pspSetK1(oldK1);
    return res;
}

/**
 * Add a number of microseconds to a tick. A tick is one microsecond, so this
 * is equivalent to ::sceRtcTickAddTicks.
 */
// Subroutine sceRtc_26D25A5D - Address 0x000027F4 - Aliases: sceRtc_driver_B84AC7D7
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddMicroseconds(u64 *destTick, const u64 *srcTick, u64 numMS)
{
    return sceRtcTickAddTicks(destTick, srcTick, numMS);
}

/**
 * Add a number of seconds to a tick.
 */
// Subroutine sceRtc_F2A4AFE5 - Address 0x00002810 - Aliases: sceRtc_driver_89FA4262, sceRtc_driver_F2A4AFE5
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddSeconds(u64 *destTick, const u64 *srcTick, u64 numSecs)
{
    return sceRtcTickAddTicks(destTick, srcTick, numSecs * TICKS_PER_SECOND);
}

/**
 * Add a number of minutes to a tick.
 */
// Subroutine sceRtc_E6605BCA - Address 0x00002848 - Aliases: sceRtc_driver_77138347
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddMinutes(u64 *destTick, const u64 *srcTick, u64 numMins)
{
    return sceRtcTickAddTicks(destTick, srcTick, numMins * TICKS_PER_MINUTE);
}

/**
 * Add a (signed) number of hours to a tick.
 */
// Subroutine sceRtc_26D7A24A - Address 0x00002880 - Aliases: sceRtc_driver_8413CADC
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddHours(u64 *destTick, const u64 *srcTick, int numHours)
{
    return sceRtcTickAddTicks(destTick, srcTick, (u64)(numHours * (s64)TICKS_PER_HOUR));
}

/**
 * Add a (signed) number of days to a tick.
 */
// Subroutine sceRtc_E51B4B7A - Address 0x000028C0 - Aliases: sceRtc_driver_CB0538FD
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddDays(u64 *destTick, const u64 *srcTick, int numDays)
{
    return sceRtcTickAddTicks(destTick, srcTick, (u64)(numDays * (s64)TICKS_PER_DAY));
}

/**
 * Add a (signed) number of weeks to a tick.
 */
// Subroutine sceRtc_CF3A2CA8 - Address 0x00002914 - Aliases: sceRtc_driver_80F21937
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcTickAddWeeks(u64 *destTick, const u64 *srcTick, int numWeeks)
{
    return sceRtcTickAddTicks(destTick, srcTick, (u64)(numWeeks * (s64)TICKS_PER_WEEK));
}

/**
 * Compare two ticks.
 *
 * @return -1 if @p tick1 is earlier than @p tick2, 1 if later, 0 if equal.
 */
// Subroutine sceRtc_9ED0AE87 - Address 0x00002968 - Aliases: sceRtc_driver_281144FE
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcCompareTick(const u64 *tick1, const u64 *tick2)
{
    u32 hi1 = ((const u32 *)tick1)[1];
    u32 hi2 = ((const u32 *)tick2)[1];

    if (hi1 < hi2)
        return -1;
    if (hi1 > hi2)
        return 1;

    u32 lo1 = ((const u32 *)tick1)[0];
    u32 lo2 = ((const u32 *)tick2)[0];

    if (lo1 < lo2)
        return -1;
    if (lo1 > lo2)
        return 1;

    return 0;
}

/* A named entity for the parser lookups: a name with its explicit length (the
   module keeps the lengths in a parallel table rather than calling strlen) and,
   for a time zone, the UTC offset it stands for, in minutes east of UTC. */
typedef struct {
    const char *name;
    s32 len;
} RtcNamedToken;

typedef struct {
    const char *name;
    s32 len;
    s16 offset;
} RtcTimeZone;

/* Weekday names (Sunday first); the three-letter abbreviation is the prefix. */
static const RtcNamedToken rtcDayTokens[7] = {
    { "Sunday", 6 }, { "Monday", 6 }, { "Tuesday", 7 }, { "Wednesday", 9 },
    { "Thursday", 8 }, { "Friday", 6 }, { "Saturday", 8 }
};

/* Month names (January first); the three-letter abbreviation is the prefix. */
static const RtcNamedToken rtcMonthTokens[12] = {
    { "January", 7 }, { "February", 8 }, { "March", 5 }, { "April", 5 },
    { "May", 3 }, { "June", 4 }, { "July", 4 }, { "August", 6 },
    { "September", 9 }, { "October", 7 }, { "November", 8 }, { "December", 8 }
};

/* RFC 2822 (and older RFC 822) time-zone abbreviations and their offsets. */
static const RtcTimeZone rtcTimeZones[70] = {
    { "GMT", 3, 0 },    { "EST", 3, -300 },  { "EDT", 3, -240 },  { "CST", 3, -360 },
    { "CDT", 3, -300 }, { "MST", 3, -420 },  { "MDT", 3, -360 },  { "PST", 3, -480 },
    { "PDT", 3, -420 }, { "NZDT", 4, 780 },  { "NZST", 4, 720 },  { "IDLE", 4, 720 },
    { "NZT", 3, 720 },  { "AESST", 5, 660 }, { "ACSST", 5, 630 }, { "CADT", 4, 630 },
    { "SADT", 4, 630 }, { "AEST", 4, 600 },  { "EAST", 4, 600 },  { "GST", 3, 600 },
    { "LIGT", 4, 600 }, { "ACST", 4, 570 },  { "SAST", 4, 570 },  { "CAST", 4, 570 },
    { "AWSST", 5, 540 },{ "JST", 3, 540 },   { "KST", 3, 540 },   { "WDT", 3, 540 },
    { "MT", 2, 510 },   { "AWST", 4, 480 },  { "CCT", 3, 480 },   { "WADT", 4, 480 },
    { "WST", 3, 480 },  { "JT", 2, 450 },    { "WAST", 4, 420 },  { "IT", 2, 210 },
    { "BT", 2, 180 },   { "EETDST", 6, 180 },{ "EET", 3, 120 },   { "CETDST", 6, 120 },
    { "FWT", 3, 120 },  { "IST", 3, 120 },   { "MEST", 4, 120 },  { "METDST", 6, 120 },
    { "SST", 3, 120 },  { "BST", 3, 60 },    { "CET", 3, 60 },    { "DNT", 3, 60 },
    { "FST", 3, 60 },   { "MET", 3, 60 },    { "MEWT", 4, 60 },   { "MEZ", 3, 60 },
    { "NOR", 3, 60 },   { "SET", 3, 60 },    { "SWT", 3, 60 },    { "WETDST", 6, 60 },
    { "WET", 3, 0 },    { "WAT", 3, -60 },   { "NDT", 3, -90 },   { "ADT", 3, -180 },
    { "NFT", 3, -150 }, { "NST", 3, -150 },  { "AST", 3, -240 },  { "YDT", 3, -480 },
    { "HDT", 3, -540 }, { "YST", 3, -540 },  { "AHST", 4, -600 }, { "CAT", 3, -600 },
    { "NT", 2, -660 },  { "IDLW", 4, -720 }
};

/* Case-insensitive comparison of @p n bytes, folding case exactly as the retail
   code does (mask with 0xDF so letters match regardless of case). */
static int rtcCaseEqual(const char *a, const char *b, s32 n)
{
    while (n-- > 0) {
        if (((u8)*a++ & 0xDF) != ((u8)*b++ & 0xDF))
            return 0;
    }
    return 1;
}

// Subroutine sub_00003190 - Address 0x00003190
// Match a time-zone abbreviation at @p s; store its offset (minutes) to *@p out
// and return the position past the name, or NULL when none matches.
static const char *rtcMatchTimeZone(const char *s, s32 *out)
{
    int i;

    for (i = 0; i < 70; i++) {
        if (rtcCaseEqual(s, rtcTimeZones[i].name, rtcTimeZones[i].len)) {
            *out = rtcTimeZones[i].offset;
            return s + rtcTimeZones[i].len;
        }
    }
    return NULL;
}

// Subroutine sub_00003214 - Address 0x00003214
// Match a weekday name (full name or three-letter abbreviation) at @p s; store
// its index (0 = Sunday) to *@p out and return the position past it, or NULL.
static const char *rtcMatchDayOfWeek(const char *s, s32 *out)
{
    int i;

    for (i = 0; i < 7; i++) {
        if (rtcCaseEqual(s, rtcDayTokens[i].name, rtcDayTokens[i].len)) {
            *out = i;
            return s + rtcDayTokens[i].len;
        }
        if (rtcCaseEqual(s, rtcDayTokens[i].name, 3)) {
            *out = i;
            return s + 3;
        }
    }
    return NULL;
}

// Subroutine sub_000032CC - Address 0x000032CC
// Match a month name (full name or three-letter abbreviation) at @p s; store
// its number (1 = January) to *@p out and return the position past it, or NULL.
static const char *rtcMatchMonth(const char *s, s32 *out)
{
    int i;

    for (i = 0; i < 12; i++) {
        if (rtcCaseEqual(s, rtcMonthTokens[i].name, rtcMonthTokens[i].len)) {
            *out = i + 1;
            return s + rtcMonthTokens[i].len;
        }
        if (rtcCaseEqual(s, rtcMonthTokens[i].name, 3)) {
            *out = i + 1;
            return s + 3;
        }
    }
    return NULL;
}

// Subroutine sub_00003390 - Address 0x00003390
// Parse exactly two decimal digits at @p s, returning their value or -1.
static s32 rtcParseTwoDigits(const char *s)
{
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9')
        return -1;
    return (s[0] - '0') * 10 + (s[1] - '0');
}

// Subroutine sub_000033D8 - Address 0x000033D8
// Parse exactly four decimal digits at @p s, returning their value or -1.
static s32 rtcParseFourDigits(const char *s)
{
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9' ||
        s[2] < '0' || s[2] > '9' || s[3] < '0' || s[3] > '9')
        return -1;
    return (s[0] - '0') * 1000 + (s[1] - '0') * 100 +
           (s[2] - '0') * 10 + (s[3] - '0');
}

// Subroutine sub_00003478 - Address 0x00003478
// Parse one or two decimal digits at @p s, store the value to *@p out and
// return the position past them, or NULL (with *@p out = -1) when @p s is no
// digit.
static const char *rtcParseNumber(const char *s, s32 *out)
{
    if (s[0] < '0' || s[0] > '9') {
        *out = -1;
        return NULL;
    }
    if (s[1] >= '0' && s[1] <= '9') {
        *out = (s[0] - '0') * 10 + (s[1] - '0');
        return s + 2;
    }
    *out = s[0] - '0';
    return s + 1;
}

/**
 * Parse an RFC 3339 (ISO 8601) date-time string into a UTC tick.
 *
 * Accepts "YYYY-MM-DDThh:mm:ss", an optional fractional "."-part (read as
 * microseconds), and a trailing "Z"/"z" or "+hh:mm" / "-hh:mm" zone; the zone
 * offset is removed so the resulting tick is UTC.
 *
 * @param destTick   Receives the parsed tick.
 * @param dateString The string to parse.
 *
 * @return SCE_ERROR_OK, -1 on a malformed string, or SCE_ERROR_PRIV_REQUIRED
 *         on a bad pointer.
 */
// Subroutine sceRtc_28E1E988 - Address 0x00002F24 - Aliases: sceRtc_driver_BDA60897
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcParseRFC3339(u64 *destTick, const char *dateString)
{
    s32 oldK1 = pspShiftK1();
    const char *s = dateString;
    pspTime date;
    s32 tz;

    if (!pspK1PtrOk(destTick) || !pspK1PtrOk(dateString)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    date.year = (u16)rtcParseFourDigits(s);
    if (s[4] != '-') {
        pspSetK1(oldK1);
        return -1;
    }
    date.month = (u16)rtcParseTwoDigits(s + 5);
    if (s[7] != '-') {
        pspSetK1(oldK1);
        return -1;
    }
    date.day = (u16)rtcParseTwoDigits(s + 8);
    if (s[10] != 'T' && s[10] != 't') {
        pspSetK1(oldK1);
        return -1;
    }
    date.hour = (u16)rtcParseTwoDigits(s + 11);
    if (s[13] != ':') {
        pspSetK1(oldK1);
        return -1;
    }
    date.minutes = (u16)rtcParseTwoDigits(s + 14);
    if (s[16] != ':') {
        pspSetK1(oldK1);
        return -1;
    }
    date.seconds = (u16)rtcParseTwoDigits(s + 17);

    s += 19;
    date.microseconds = 0;
    if (*s == '.') {
        /* Fractional seconds: each digit weighs ten times less, starting at
           100000 us; digits past the sixth (weight 0) are ignored. */
        u32 us = 0;
        s32 weight = 100000;
        s++;
        while (*s >= '0' && *s <= '9') {
            us += (u32)(*s - '0') * (u32)weight;
            if (weight == 100000)      weight = 10000;
            else if (weight == 10000)  weight = 1000;
            else if (weight == 1000)   weight = 100;
            else if (weight == 100)    weight = 10;
            else if (weight == 10)     weight = 1;
            else                       weight = 0;
            s++;
        }
        date.microseconds = us;
    }

    if (*s == 'Z' || *s == 'z') {
        tz = 0;
    } else if (*s == '+' || *s == '-') {
        char sign = *s;
        s32 hh = rtcParseTwoDigits(s + 1);
        s32 mm = rtcParseTwoDigits(s + 4);
        if (hh < 0 || mm < 0 || s[3] != ':') {
            pspSetK1(oldK1);
            return -1;
        }
        tz = hh * 60 + mm;
        if (sign == '-')
            tz = -tz;
    } else {
        pspSetK1(oldK1);
        return -1;
    }

    sceRtcGetTick(&date, destTick);
    sceRtcTickAddMinutes(destTick, destTick, (u64)(s32)-tz);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Parse an RFC 2822 or asctime date-time string into a UTC tick.
 *
 * A string that begins with a four-digit year is handed to
 * ::sceRtcParseRFC3339. Otherwise a weekday name is expected, followed by
 * either "Mon DD hh:mm:ss YYYY" (asctime order) or "DD Mon YYYY hh:mm[:ss]"
 * with an optional trailing zone (a numeric "+hhmm"/"-hhmm", a named zone such
 * as "GMT" or "EST", a single military-zone letter, or "UT"/"Z"). The zone is
 * removed so the resulting tick is UTC.
 *
 * @param destTick   Receives the parsed tick.
 * @param dateString The string to parse.
 *
 * @return SCE_ERROR_OK, -1 on a malformed string, or SCE_ERROR_PRIV_REQUIRED
 *         on a bad pointer.
 */
// Subroutine sceRtc_DFBC5F16 - Address 0x000029D4 - Aliases: sceRtc_driver_C3A806EE
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcParseDateTime(u64 *destTick, const char *dateString)
{
    s32 oldK1 = pspShiftK1();
    const char *s = dateString;
    pspTime date;
    s32 tz = 0;
    s32 tmp;

    if (!pspK1PtrOk(destTick) || !pspK1PtrOk(dateString)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    while (*s == '\t' || *s == ' ')
        s++;

    if (rtcParseFourDigits(s) != -1) {
        s32 res = sceRtcParseRFC3339(destTick, s);
        pspSetK1(oldK1);
        return res;
    }

    s = rtcMatchDayOfWeek(s, &tmp);
    if (s == NULL) {
        pspSetK1(oldK1);
        return -1;
    }
    if (*s == ',')
        s++;
    while (*s == '\t' || *s == ' ')
        s++;

    date.microseconds = 0;

    {
        const char *q = rtcMatchMonth(s, &tmp);
        if (q != NULL) {
            /* asctime order: "Mon DD hh:mm:ss YYYY". */
            date.month = (u16)tmp;
            s = q;
            if (*s != ' ') {
                pspSetK1(oldK1);
                return -1;
            }
            s++;
            if (*s == ' ') {
                /* Space-padded single-digit day. */
                s32 d = s[1] - '0';
                s += 2;
                if (d < 0 || d >= 10) {
                    pspSetK1(oldK1);
                    return -1;
                }
                date.day = (u16)d;
            } else {
                s = rtcParseNumber(s, &tmp);
                if (s == NULL) {
                    pspSetK1(oldK1);
                    return -1;
                }
                date.day = (u16)tmp;
            }
            if (*s != ' ') {
                pspSetK1(oldK1);
                return -1;
            }
            s++;
            s = rtcParseNumber(s, &tmp);
            if (s == NULL) {
                pspSetK1(oldK1);
                return -1;
            }
            date.hour = (u16)tmp;
            if (*s != ':') {
                pspSetK1(oldK1);
                return -1;
            }
            s++;
            s = rtcParseNumber(s, &tmp);
            if (s == NULL) {
                pspSetK1(oldK1);
                return -1;
            }
            date.minutes = (u16)tmp;
            if (*s != ':') {
                pspSetK1(oldK1);
                return -1;
            }
            s++;
            s = rtcParseNumber(s, &tmp);
            if (s == NULL) {
                pspSetK1(oldK1);
                return -1;
            }
            date.seconds = (u16)tmp;
            if (*s != ' ') {
                pspSetK1(oldK1);
                return -1;
            }
            s++;
            tmp = rtcParseFourDigits(s);
            if (tmp < 0) {
                pspSetK1(oldK1);
                return -1;
            }
            date.year = (u16)tmp;

            sceRtcGetTick(&date, destTick);
            sceRtcTickAddMinutes(destTick, destTick, (u64)(s32)-tz);
            pspSetK1(oldK1);
            return SCE_ERROR_OK;
        }
    }

    /* RFC 2822 order: "DD Mon YYYY hh:mm[:ss] [zone]". */
    s = rtcParseNumber(s, &tmp);
    if (s == NULL) {
        pspSetK1(oldK1);
        return -1;
    }
    date.day = (u16)tmp;
    if (*s != '-' && *s != ' ') {
        pspSetK1(oldK1);
        return -1;
    }
    s++;
    s = rtcMatchMonth(s, &tmp);
    if (s == NULL) {
        pspSetK1(oldK1);
        return -1;
    }
    date.month = (u16)tmp;
    if (*s != '-' && *s != ' ') {
        pspSetK1(oldK1);
        return -1;
    }
    s++;

    tmp = rtcParseFourDigits(s);
    if (tmp < 0) {
        /* Two-digit year: <50 is 2000-based, otherwise 1900-based. */
        tmp = rtcParseTwoDigits(s);
        if (tmp < 0) {
            pspSetK1(oldK1);
            return -1;
        }
        tmp += (tmp < 50) ? 2000 : 1900;
        s += 2;
    } else {
        s += 4;
    }
    date.year = (u16)tmp;

    if (*s != ' ') {
        pspSetK1(oldK1);
        return -1;
    }
    s++;
    s = rtcParseNumber(s, &tmp);
    if (s == NULL) {
        pspSetK1(oldK1);
        return -1;
    }
    if (tmp >= 26) {
        pspSetK1(oldK1);
        return -1;
    }
    date.hour = (u16)tmp;
    if (*s != ':') {
        pspSetK1(oldK1);
        return -1;
    }
    s++;
    s = rtcParseNumber(s, &tmp);
    if (s == NULL) {
        pspSetK1(oldK1);
        return -1;
    }
    date.minutes = (u16)tmp;

    if (*s == ' ') {
        /* No seconds field. */
        date.seconds = 0;
    } else if (*s == ':') {
        s++;
        s = rtcParseNumber(s, &tmp);
        if (s == NULL) {
            pspSetK1(oldK1);
            return -1;
        }
        date.seconds = (u16)tmp;
    } else {
        pspSetK1(oldK1);
        return -1;
    }

    /* Optional whitespace then the zone. */
    if (*s == ' ') {
        s++;
        if (*s == '+' || *s == '-') {
            char sign = *s;
            s32 hhmm = rtcParseFourDigits(s + 1);
            tz = (hhmm / 100) * 60 + hhmm % 100;
            if (sign == '-')
                tz = -tz;
        } else if (*s == 'U') {
            tz = 0;
        } else if (s[1] == 'T') {
            tz = 0;
        } else {
            const char *z = rtcMatchTimeZone(s, &tmp);
            if (z != NULL) {
                tz = tmp;
            } else {
                /* Single military-zone letter. */
                char c = *s;
                if ((c >= 'A' && c <= 'I') || (c >= 'K' && c <= 'M'))
                    tz = (c - 'A') * 60;
                else if (c >= 'N' && c <= 'Y')
                    tz = -(c - 'N') * 60;
                else if (c == 'Z')
                    tz = 0;
                else {
                    pspSetK1(oldK1);
                    return -1;
                }
            }
        }
    }

    sceRtcGetTick(&date, destTick);
    sceRtcTickAddMinutes(destTick, destTick, (u64)(s32)-tz);

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

static char *rtcFormatTwoDigits(char *dst, s32 value);
static char *rtcFormatFourDigits(char *dst, s32 value);

/* Three-letter English day and month abbreviations, packed without separators.
   Indexed by weekday*3 (Sunday first) and (month-1)*3 respectively. */
static const char rtcDayNames[] = "SunMonTueWedThuFriSat";
static const char rtcMonthNames[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

/**
 * Format a tick as an RFC 2822 date-time string.
 *
 * Produces "Dow, DD Mon YYYY HH:MM:SS +HHMM" (e.g. "Mon, 15 Jan 2024
 * 10:30:45 +0000"). The caller's buffer must hold at least 32 bytes.
 *
 * @param pszDateTime     Receives the formatted, NUL-terminated string.
 * @param pUtc            The tick to format, or NULL for the current tick.
 * @param iTimeZoneMinutes Offset from UTC in minutes shown in the string and
 *                         added to the tick before breaking it down.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_C663B3B9 - Address 0x000034D4 - Aliases: sceRtc_driver_1A86F5FD
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcFormatRFC2822(char *pszDateTime, const u64 *pUtc, int iTimeZoneMinutes)
{
    s32 oldK1 = pspShiftK1();
    pspTime date;
    u64 tick;
    char *p;
    s32 weekday;
    s32 tz;

    if (!pspK1PtrOk(pszDateTime) || !pspK1PtrOk(pUtc)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    if (pUtc == NULL)
        sceRtcGetCurrentTick(&tick);
    else
        tick = *pUtc;

    sceRtcTickAddMinutes(&tick, &tick, iTimeZoneMinutes);
    sceRtcSetTick(&date, &tick);

    weekday = sceRtcGetDayOfWeek(date.year, date.month, date.day);
    pszDateTime[0] = rtcDayNames[weekday * 3];
    pszDateTime[1] = rtcDayNames[weekday * 3 + 1];
    pszDateTime[2] = rtcDayNames[weekday * 3 + 2];
    pszDateTime[3] = ',';
    pszDateTime[4] = ' ';
    rtcFormatTwoDigits(pszDateTime + 5, date.day);
    pszDateTime[7] = ' ';
    pszDateTime[8] = rtcMonthNames[(date.month - 1) * 3];
    pszDateTime[9] = rtcMonthNames[(date.month - 1) * 3 + 1];
    pszDateTime[10] = rtcMonthNames[(date.month - 1) * 3 + 2];
    pszDateTime[11] = ' ';
    p = rtcFormatFourDigits(pszDateTime + 12, date.year);
    *p++ = ' ';
    p = rtcFormatTwoDigits(p, date.hour);
    *p++ = ':';
    p = rtcFormatTwoDigits(p, date.minutes);
    *p++ = ':';
    p = rtcFormatTwoDigits(p, date.seconds);
    *p++ = ' ';

    tz = iTimeZoneMinutes;
    if (tz < 0) {
        *p++ = '-';
        tz = -tz;
    } else {
        *p++ = '+';
    }
    p = rtcFormatTwoDigits(p, tz / 60);
    p = rtcFormatTwoDigits(p, tz % 60);
    *p = '\0';

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

/**
 * Format a tick as an RFC 3339 (ISO 8601) date-time string.
 *
 * Produces "YYYY-MM-DDTHH:MM:SS.ffZ" when @p iTimeZoneMinutes is zero, or
 * "...+HH:MM" / "...-HH:MM" otherwise (fractional part is hundredths of a
 * second). The caller's buffer must hold at least 26 bytes.
 *
 * @param pszDateTime     Receives the formatted, NUL-terminated string.
 * @param pUtc            The tick to format, or NULL for the current tick.
 * @param iTimeZoneMinutes Offset from UTC in minutes shown in the string and
 *                         added to the tick before breaking it down.
 *
 * @return SCE_ERROR_OK, or SCE_ERROR_PRIV_REQUIRED on a bad pointer.
 */
// Subroutine sceRtc_0498FB3C - Address 0x00003770 - Aliases: sceRtc_driver_1FCE9E23
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcFormatRFC3339(char *pszDateTime, const u64 *pUtc, int iTimeZoneMinutes)
{
    s32 oldK1 = pspShiftK1();
    pspTime date;
    u64 tick;
    char *p;
    s32 tz;

    if (!pspK1PtrOk(pszDateTime) || !pspK1PtrOk(pUtc)) {
        pspSetK1(oldK1);
        return SCE_ERROR_PRIV_REQUIRED;
    }

    if (pUtc == NULL)
        sceRtcGetCurrentTick(&tick);
    else
        tick = *pUtc;

    sceRtcTickAddMinutes(&tick, &tick, iTimeZoneMinutes);
    sceRtcSetTick(&date, &tick);

    p = rtcFormatFourDigits(pszDateTime, date.year);
    *p++ = '-';
    p = rtcFormatTwoDigits(p, date.month);
    *p++ = '-';
    p = rtcFormatTwoDigits(p, date.day);
    *p++ = 'T';
    p = rtcFormatTwoDigits(p, date.hour);
    *p++ = ':';
    p = rtcFormatTwoDigits(p, date.minutes);
    *p++ = ':';
    p = rtcFormatTwoDigits(p, date.seconds);
    *p++ = '.';
    p = rtcFormatTwoDigits(p, date.microseconds / 10000);

    tz = iTimeZoneMinutes;
    if (tz == 0) {
        *p++ = 'Z';
        *p = '\0';
    } else {
        if (tz < 0) {
            *p++ = '-';
            tz = -tz;
        } else {
            *p++ = '+';
        }
        p = rtcFormatTwoDigits(p, tz / 60);
        *p++ = ':';
        p = rtcFormatTwoDigits(p, tz % 60);
        *p = '\0';
    }

    pspSetK1(oldK1);
    return SCE_ERROR_OK;
}

// Subroutine sub_00003948 - Address 0x00003948
// Write @p value as two zero-padded decimal digits at @p dst, returning the
// position just past them.
static char *rtcFormatTwoDigits(char *dst, s32 value)
{
    dst[0] = (char)(value / 10 + '0');
    dst[1] = (char)(value % 10 + '0');
    return dst + 2;
}

// Subroutine sub_000039B0 - Address 0x000039B0
// Write @p value as four zero-padded decimal digits at @p dst, returning the
// position just past them.
static char *rtcFormatFourDigits(char *dst, s32 value)
{
    dst[0] = (char)(value / 1000 + '0');
    dst[1] = (char)(value / 100 % 10 + '0');
    dst[2] = (char)(value / 10 % 10 + '0');
    dst[3] = (char)(value % 10 + '0');
    return dst + 4;
}

// Subroutine sceRtc_7DE6711B - Address 0x00003A70 - Aliases: sceRtc_driver_27FAEC90
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcFormatRFC2822LocalTime(char *pszDateTime, const u64 *pUtc)
{
    (void)pszDateTime;
    (void)pUtc;
    int oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_INVALID_POINTER;

    if (pspK1PtrOk(pszDateTime)) {
        if (pspK1PtrOk(pUtc))
            res = sceRtcFormatRFC2822(pszDateTime, pUtc, ctx.dUnk + ctx.cUnk);
    }

    pspSetK1(oldK1);
    return res;
}

// DONE! ASM OK!
// Subroutine sceRtc_27F98543 - Address 0x00003AD8 - Aliases: sceRtc_driver_8DED141A
// Exported in sceRtc
// Exported in sceRtc_driver
s32 sceRtcFormatRFC3339LocalTime(char *pszDateTime, const u64 *pUtc)
{
    int oldK1 = pspShiftK1();
    s32 res = SCE_ERROR_PRIV_REQUIRED;

    if (pspK1PtrOk(pszDateTime)) {
        if (pspK1PtrOk(pUtc))
            res = sceRtcFormatRFC3339(pszDateTime, pUtc, ctx.dUnk + ctx.cUnk);
    }

    pspSetK1(oldK1);
    return res;
}

/* Register the kernel's libc time-function hooks (SysclibForKernel export). */
extern s32 sceKernelRegisterRtcFunc(void *clockFunc, void *timeFunc,
                                    void *getTimeOfDayFunc, void *secureTickFunc);

u32 clockHandler(void);
void timeHandler(u32 *out);

/**
 * gettimeofday() backend: break the current tick into a time of day.
 *
 * @param tv Receives {seconds since midnight, microseconds}, when not NULL.
 * @param tz Receives a zeroed {minuteswest, dsttime} pair, when not NULL.
 *
 * @return SCE_ERROR_OK.
 */
// Address - 0x00003B40
int getTimeOfDayHandler(u32 *tv, u32 *tz)
{
    pspTime date;
    u64 tick;

    sceRtcGetCurrentTick(&tick);
    sceRtcSetTick(&date, &tick);

    if (tv != NULL) {
        tv[0] = date.hour * 3600 + date.minutes * 60 + date.seconds;
        tv[1] = date.microseconds;
    }
    if (tz != NULL) {
        tz[0] = 0;
        tz[1] = 0;
    }
    return SCE_ERROR_OK;
}

// Subroutine sub_00003BCC - Address 0x00003BCC
void registerFunctions(void)
{
    sceKernelRegisterRtcFunc((void *)clockHandler, (void *)timeHandler,
                             (void *)getTimeOfDayHandler,
                             (void *)sceRtcGetCurrentSecureTick);
}

/**
 * clock() backend: the low 32 bits of the current tick.
 *
 * @return The current tick's low word (microseconds).
 */
// Address 0x00003C04
u32 clockHandler(void)
{
    u64 tick;

    sceRtcGetCurrentTick(&tick);
    return ((u32 *)&tick)[0];
}

/**
 * time() backend: the current time in Unix seconds.
 *
 * @param out Receives the current time_t value, when not NULL.
 */
// Address 0x00003C24
void timeHandler(u32 *out)
{
    pspTime date;
    u64 tick;
    u32 t;

    sceRtcGetCurrentTick(&tick);
    sceRtcSetTick(&date, &tick);
    sceRtcGetTime_t(&date, &t);
    if (out != NULL)
        *out = t;
}
