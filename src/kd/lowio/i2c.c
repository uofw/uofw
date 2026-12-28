/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, I2C (0xBE200000). */

#include <common_imp.h>
#include <interruptman.h>
#include <lowio_i2c.h>
#include <sysmem_sysevent.h>
#include <threadman_kernel.h>

#include "lowio_int.h"

#define HW_I2C_STATUS       HW(0xBE200000)
#define HW_I2C_COMMAND      HW(0xBE200004)  /* bit 15: busy */
#define HW_I2C_LENGTH       HW(0xBE200008)  /* bit 15: busy */
#define HW_I2C_DATA         HW(0xBE20000C)  /* FIFO */
#define HW_I2C_CLOCK1       HW(0xBE200010)  /* bit 15: busy */
#define HW_I2C_CLOCK2       HW(0xBE200014)  /* bit 15: busy */
#define HW_I2C_UNK1C        HW(0xBE20001C)  /* bit 15: busy */
#define HW_I2C_RESET        HW(0xBE200020)
#define HW_I2C_INTR         HW(0xBE200028)  /* bit 0: transfer done, bit 15: busy */
#define HW_I2C_UNK2C        HW(0xBE20002C)

#define I2C_WAIT(reg)                   \
    while (((reg) & 0x8000) != 0)       \
        sceKernelDelayThread(100)

typedef struct {
    void *unk0;                                                 /* 0x00 */
    void (*transmitStart)(u32 addr, u8 *data, s32 size);        /* 0x04 */
    void (*transmitEnd)(u32 status);                            /* 0x08 */
    void (*receiveStart)(u32 addr, s32 size);                   /* 0x0C */
    void (*receiveEnd)(u32 status, u8 *data, s32 size);         /* 0x10 */
    void (*transmitReceiveStart)(u32 txAddr, u8 *txData, s32 txSize, u32 rxAddr, s32 rxSize); /* 0x14 */
    void (*transmitReceiveEnd)(u32 status, u8 *data, s32 size); /* 0x18 */
} SceI2cDebugHandlers;

typedef struct {
    SceUID eventId;                     /* 0x00 */
    SceUID mutexId;                     /* 0x04 */
    s32 pollingMode;                    /* 0x08 */
    s32 busy;                           /* 0x0C */
    SceI2cDebugHandlers *debugHandlers; /* 0x10 */
    u32 clock1;                         /* 0x14 */
    u32 clock2;                         /* 0x18 */
    u16 status;                         /* 0x1C */
} SceI2c;

static s32 i2cSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static s32 i2cIntrHandler(void);
static s32 i2cWaitTransfer(void);
static s32 i2cApplyClock(void);

/* 0xC6C4 */
static SceSysEventHandler g_i2cSysEvent = {
    sizeof(SceSysEventHandler), "SceI2c", 0x00FFFF00, i2cSysEventHandler, 0, 0, NULL, { 0 }
};

static SceI2c g_i2c; /* 0xC84C */

static inline s32 i2cLock(void)
{
    if (g_i2c.pollingMode == 0) {
        s32 ret = sceKernelLockMutex(g_i2c.mutexId, 1, 0);

        if (ret < 0)
            return ret;
    }
    g_i2c.busy = 1;
    return 0;
}

static inline void i2cUnlock(void)
{
    if (g_i2c.pollingMode == 0) {
        if (sceKernelUnlockMutex(g_i2c.mutexId, 1) < 0)
            return;
    }
    g_i2c.busy = 0;
}

/* Subroutine i2cSysEventHandler - Address 0x00003C5C */
static s32 i2cSysEventHandler(s32 eventId, char *eventName __attribute__((unused)),
    void *param __attribute__((unused)), s32 *result __attribute__((unused)))
{
    switch (eventId) {
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_4:
        sysregI2cIoDisable();
        sysregI2cClkDisable();
        break;
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE1_2:
        if (g_i2c.busy != 0)
            return -1;
        return 0;
    case SCE_SYSTEM_RESUME_EVENT_MELT:
        g_i2c.pollingMode = 0;
        break;
    case SCE_SYSTEM_RESUME_EVENT_PHASE0_4:
        sysregI2cClkEnable();
        sysregI2cIoEnable();
        sceI2cSetClock(g_i2c.clock1, g_i2c.clock2);
        break;
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_15:
        g_i2c.pollingMode = 1;
        break;
    }
    return 0;
}

/* Subroutine sceI2cSetClock - Address 0x00003D24 */
s32 sceI2cSetClock(s32 clock1, s32 clock2)
{
    g_i2c.clock2 = clock2;
    g_i2c.clock1 = clock1;
    return 0;
}

/* Subroutine sceI2cMasterTransmit - Address 0x00003D3C */
s32 sceI2cMasterTransmit(u32 addr, u8 *data, s32 size)
{
    s32 ret;
    s32 res;
    s32 i;

    if ((u32)size >= 16)
        return SCE_ERROR_INVALID_SIZE;

    ret = i2cLock();
    if (ret < 0)
        return ret;

    if (g_i2c.debugHandlers != NULL)
        g_i2c.debugHandlers->transmitStart(addr, data, size);

    i2cApplyClock();

    I2C_WAIT(HW_I2C_LENGTH);
    HW_I2C_LENGTH = size;
    I2C_WAIT(HW_I2C_LENGTH);

    HW_I2C_DATA = addr;
    for (i = 0; i < size; i++)
        HW_I2C_DATA = data[i];

    I2C_WAIT(HW_I2C_COMMAND);
    HW_I2C_COMMAND = 0x87;
    I2C_WAIT(HW_I2C_COMMAND);

    i2cWaitTransfer();

    res = SCE_ERROR_I2C_TRANSMIT;
    if ((g_i2c.status & 0x20) == 0)
        res = 0;

    if (g_i2c.debugHandlers != NULL)
        g_i2c.debugHandlers->transmitEnd(g_i2c.status);

    HW_I2C_UNK1C = 0;
    I2C_WAIT(HW_I2C_UNK1C);

    i2cUnlock();
    return res;
}

/* Subroutine sceI2cMasterReceive - Address 0x00003FD4 */
s32 sceI2cMasterReceive(u32 addr, u8 *data, s32 size)
{
    s32 ret;
    s32 i;

    if ((u32)(size - 1) >= 16)
        return SCE_ERROR_INVALID_SIZE;

    ret = i2cLock();
    if (ret < 0)
        return ret;

    if (g_i2c.debugHandlers != NULL)
        g_i2c.debugHandlers->receiveStart(addr, size);

    i2cApplyClock();

    I2C_WAIT(HW_I2C_LENGTH);
    HW_I2C_LENGTH = 0;
    I2C_WAIT(HW_I2C_LENGTH);

    HW_I2C_DATA = addr | 1;

    I2C_WAIT(HW_I2C_COMMAND);
    HW_I2C_COMMAND = 0x85;
    I2C_WAIT(HW_I2C_COMMAND);

    i2cWaitTransfer();

    if ((g_i2c.status & 0x20) == 0) {
        I2C_WAIT(HW_I2C_LENGTH);
        HW_I2C_LENGTH = size - 1;
        I2C_WAIT(HW_I2C_LENGTH);

        I2C_WAIT(HW_I2C_COMMAND);
        HW_I2C_COMMAND = 0x8A;
        I2C_WAIT(HW_I2C_COMMAND);

        i2cWaitTransfer();

        if ((g_i2c.status & 0x20) == 0) {
            for (i = 0; i < size; i++)
                data[i] = HW_I2C_DATA;

            if (g_i2c.debugHandlers != NULL)
                g_i2c.debugHandlers->receiveEnd(g_i2c.status, data, size);

            HW_I2C_UNK1C = 0;
            I2C_WAIT(HW_I2C_UNK1C);

            i2cUnlock();
            return ret;
        } else {
            if (g_i2c.debugHandlers != NULL)
                g_i2c.debugHandlers->receiveEnd(g_i2c.status, NULL, 1);

            HW_I2C_UNK1C = 0;
            I2C_WAIT(HW_I2C_UNK1C);

            i2cUnlock();
            return SCE_ERROR_I2C_RECEIVE;
        }
    } else {
        if (g_i2c.debugHandlers != NULL)
            g_i2c.debugHandlers->receiveEnd(g_i2c.status, NULL, 0);

        HW_I2C_UNK1C = 0;
        I2C_WAIT(HW_I2C_UNK1C);

        i2cUnlock();
        return SCE_ERROR_I2C_TRANSMIT;
    }
}
/* Subroutine sceI2cMasterTransmitReceive - Address 0x000044A8 */
s32 sceI2cMasterTransmitReceive(u32 txAddr, u8 *txData, s32 txSize, u32 rxAddr, u8 *rxData, s32 rxSize)
{
    s32 ret;
    s32 i;

    if (txSize < 1 || txSize > 15 || rxSize < 1 || rxSize > 16)
        return SCE_ERROR_INVALID_SIZE;

    ret = i2cLock();
    if (ret < 0)
        return ret;

    if (g_i2c.debugHandlers != NULL)
        g_i2c.debugHandlers->transmitReceiveStart(txAddr, txData, txSize, rxAddr, rxSize);

    i2cApplyClock();

    I2C_WAIT(HW_I2C_LENGTH);
    HW_I2C_LENGTH = txSize;
    I2C_WAIT(HW_I2C_LENGTH);

    HW_I2C_DATA = txAddr;
    for (i = 0; i < txSize; i++)
        HW_I2C_DATA = txData[i];

    I2C_WAIT(HW_I2C_COMMAND);
    HW_I2C_COMMAND = 0x85;
    I2C_WAIT(HW_I2C_COMMAND);

    i2cWaitTransfer();

    if ((g_i2c.status & 0x20) == 0) {
        I2C_WAIT(HW_I2C_LENGTH);
        HW_I2C_LENGTH = 0;
        I2C_WAIT(HW_I2C_LENGTH);

        HW_I2C_DATA = rxAddr | 1;

        I2C_WAIT(HW_I2C_COMMAND);
        HW_I2C_COMMAND = 0x85;
        I2C_WAIT(HW_I2C_COMMAND);

        i2cWaitTransfer();

        if ((g_i2c.status & 0x20) == 0) {
            I2C_WAIT(HW_I2C_LENGTH);
            HW_I2C_LENGTH = rxSize - 1;
            I2C_WAIT(HW_I2C_LENGTH);

            I2C_WAIT(HW_I2C_COMMAND);
            HW_I2C_COMMAND = 0x8A;
            I2C_WAIT(HW_I2C_COMMAND);

            i2cWaitTransfer();

            if ((g_i2c.status & 0x20) == 0) {
                for (i = 0; i < rxSize; i++)
                    rxData[i] = HW_I2C_DATA;

                if (g_i2c.debugHandlers != NULL)
                    g_i2c.debugHandlers->transmitReceiveEnd(g_i2c.status, rxData, rxSize);

                HW_I2C_UNK1C = 0;
                I2C_WAIT(HW_I2C_UNK1C);

                i2cUnlock();
                return ret;
            } else {
                if (g_i2c.debugHandlers != NULL)
                    g_i2c.debugHandlers->transmitReceiveEnd(g_i2c.status, NULL, 2);

                HW_I2C_UNK1C = 0;
                I2C_WAIT(HW_I2C_UNK1C);

                i2cUnlock();
                return SCE_ERROR_I2C_RECEIVE;
            }
        } else {
            if (g_i2c.debugHandlers != NULL)
                g_i2c.debugHandlers->transmitReceiveEnd(g_i2c.status, NULL, 1);

            HW_I2C_UNK1C = 0;
            I2C_WAIT(HW_I2C_UNK1C);

            i2cUnlock();
            return SCE_ERROR_I2C_TRANSMIT;
        }
    } else {
        if (g_i2c.debugHandlers != NULL)
            g_i2c.debugHandlers->transmitReceiveEnd(g_i2c.status, NULL, 0);

        HW_I2C_UNK1C = 0;
        I2C_WAIT(HW_I2C_UNK1C);

        i2cUnlock();
        return SCE_ERROR_I2C_TRANSMIT;
    }
}

/* Subroutine i2cInit - Address 0x00004B50 */
s32 i2cInit(void)
{
    __builtin_memset(&g_i2c, 0, sizeof(g_i2c));

    sysregI2cClkEnable();
    sysregI2cIoEnable();
    sceI2cSetClock(9, 9);

    g_i2c.mutexId = sceKernelCreateMutex("SceI2c", 1, 0, 0);
    g_i2c.eventId = sceKernelCreateEventFlag("SceI2c", 1, 0, 0);
    sceKernelRegisterIntrHandler(SCE_I2C_INT, 2, i2cIntrHandler, 0, 0);
    sceKernelRegisterSysEventHandler(&g_i2cSysEvent);
    return 0;
}

/* Subroutine i2cEnd - Address 0x00004C20 */
s32 i2cEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_i2cSysEvent);
    sceKernelReleaseIntrHandler(SCE_I2C_INT);
    sceKernelDeleteMutex(g_i2c.mutexId);
    sceKernelDeleteEventFlag(g_i2c.eventId);
    return 0;
}

/* Subroutine sceI2cSetDebugHandlers - Address 0x00004C6C */
s32 sceI2cSetDebugHandlers(void *handlers)
{
    g_i2c.debugHandlers = handlers;
    return 0;
}

/* Subroutine sceI2cSetPollingMode - Address 0x00004C7C */
s32 sceI2cSetPollingMode(s32 pollingMode)
{
    g_i2c.pollingMode = pollingMode;
    return 0;
}

/* Subroutine sceI2cReset - Address 0x00004C8C */
s32 sceI2cReset(void)
{
    HW_I2C_RESET = 1;
    sceKernelDelayThread(100);
    HW_I2C_RESET = 0;
    return 0;
}

/* Subroutine i2cIntrHandler - Address 0x00004CC8 */
static s32 i2cIntrHandler(void)
{
    HW_I2C_INTR = 1;
    g_i2c.status = HW_I2C_STATUS;
    sceKernelDisableIntr(SCE_I2C_INT);
    sceKernelSetEventFlag(g_i2c.eventId, 1);
    return -1;
}

/* Subroutine i2cWaitTransfer - Address 0x00004D20 */
static s32 i2cWaitTransfer(void)
{
    u32 outBits;

    if (g_i2c.pollingMode != 0) {
        while ((HW_I2C_INTR & 1) == 0)
            ;
        HW_I2C_INTR = 1;
        while ((HW_I2C_INTR & 0x8000) != 0)
            ;
        g_i2c.status = HW_I2C_STATUS;
    } else {
        sceKernelEnableIntr(SCE_I2C_INT);
        sceKernelWaitEventFlag(g_i2c.eventId, 1, SCE_KERNEL_EW_CLEAR | SCE_KERNEL_EW_OR, &outBits, 0);
        sceKernelDisableIntr(SCE_I2C_INT);
    }
    return 0;
}

/* Subroutine i2cApplyClock - Address 0x00004DC0 */
static s32 i2cApplyClock(void)
{
    s32 clock;

    HW_I2C_UNK1C = 1;
    I2C_WAIT(HW_I2C_UNK1C);
    HW_I2C_UNK2C = 1;

    clock = g_i2c.clock1;
    if (HW_I2C_CLOCK1 != clock) {
        I2C_WAIT(HW_I2C_CLOCK1);
        HW_I2C_CLOCK1 = clock;
        I2C_WAIT(HW_I2C_CLOCK1);
    }

    clock = g_i2c.clock2;
    if (HW_I2C_CLOCK2 != clock) {
        I2C_WAIT(HW_I2C_CLOCK2);
        HW_I2C_CLOCK2 = clock;
        I2C_WAIT(HW_I2C_CLOCK2);
    }
    return 0;
}
