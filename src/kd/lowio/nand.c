/* Copyright (C) 2011, 2012, 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* lowio, NAND (0xBD101000). */

#include <common_imp.h>
#include <interruptman.h>
#include <lowio_nand.h>
#include <lowio_sysreg.h>
#include <sysmem_kdebug.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <threadman_kernel.h>

#include "lowio_int.h"

typedef struct {
    u8 id[2];               /* 0x0 */
    u8 unk2;                /* 0x2 */
    u8 makerBlocks;         /* 0x3 */
    u16 pageSize;           /* 0x4 */
    u16 pagesPerBlock;      /* 0x6 */
    s32 totalBlocks;        /* 0x8 */
} SceNandChip;

typedef struct {
    s32 pageSize;           /* 0x0 */
    s32 pagesPerBlock;      /* 0x4 */
    s32 totalBlocks;        /* 0x8 */
    u8 manufacturer;        /* 0xC */
    u8 device;              /* 0xD */
    u8 makerBlocks;         /* 0xE */
} SceNandProp;

typedef struct {
    SceUID mutexId;         /* 0x00 */
    SceUID eventId;         /* 0x04 */
    s32 clockEnabled;       /* 0x08 */
    void *sm1Ops;           /* 0x0C */
    s32 state;              /* 0x10 */
    s32 status;             /* 0x14 */
    s32 len;                /* 0x18 */
    u32 ppn;                /* 0x1C */
    u8 *user;               /* 0x20 */
    u8 *spare;              /* 0x24 */
    u32 mode;               /* 0x28 */
    s32 writeEnabled;       /* 0x2C */
    u32 writeEnableTime;    /* 0x30 */
    s32 notReady;           /* 0x34 */
    u32 hwConfig;           /* 0x38 */
    u32 scramble;           /* 0x3C */
} SceNand;

/* The part of the table returned by sceKernelSm1ReferOperations() used here. */
typedef struct {
    u8 unk0[0xC];
    s32 (*isClockInUse)(void);  /* 0xC */
} SceNandSm1Ops;

/* States of the interrupt driven transfer (SceNand.state). */
#define NAND_STATE_IDLE         (-1)
#define NAND_STATE_WAIT         0   /* nandWaitReady() */
#define NAND_STATE_READ_START   1   /* waiting for the chip before a read */
#define NAND_STATE_WRITE_START  2   /* waiting for the chip before a write */
#define NAND_STATE_READ         3
#define NAND_STATE_WRITE        4

#define HW_NAND_INTR_STATUS     0xBD101038
#define HW_NAND_CONFIG          0xBD101200
#define HW_NAND_DATA            0xBD101300

/* Scratchpad-like 0x200 bytes the NAND FIFO data is copied through. */
#define NAND_SCRATCH            0x9FF00000

static s32 nandHwInit(void);
static s32 nandIsReady(void);
static s32 nandIntrHandler(void);
static s32 nandSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);
static s32 nandReadFromFifo(u32 mode, u32 ppn, u8 *user, u8 *spare);
static s32 nandWriteToFifo(u32 mode, u32 ppn, u8 *user, u8 *spare);
static s32 nandWaitReady(void);
static s32 nandEccDecode(u8 *buf, u16 ecc, s32 correct);

static SceNand g_nand;                                          /* 0xD9C4 */
static u8 g_nandVerifyUser[0x200];                              /* 0xDA04 */
static u8 g_nandVerifySpare[0xC];                               /* 0xDC04 */
static u8 g_nandMarkUser[0x200];                                /* 0xDC10 */
static u8 g_nandMarkSpare[0xC];                                 /* 0xDE10 */
static u8 g_nandBbmUser[0x200];                                 /* 0xDE1C */
static SceNandSpare_t g_nandBbmSpare;                           /* 0xE01C */
static SceNandProp g_nandProp;                                  /* 0xE02C */

/* 0xC4A0: {id}, unk2, maker blocks, page size, pages per block, total blocks; the last entry is all zero. */
static const SceNandChip g_nandChips[24] = {
    { { 0x98, 0xE6 }, 3, 1, 0x200, 0x10, 0x400 },
    { { 0x98, 0x73 }, 3, 1, 0x200, 0x20, 0x400 },
    { { 0x98, 0x75 }, 3, 1, 0x200, 0x20, 0x800 },
    { { 0x98, 0x76 }, 3, 1, 0x200, 0x20, 0x1000 },
    { { 0x98, 0x79 }, 3, 1, 0x200, 0x20, 0x2000 },
    { { 0xEC, 0xE6 }, 3, 2, 0x200, 0x10, 0x400 },
    { { 0xEC, 0x73 }, 3, 2, 0x200, 0x20, 0x400 },
    { { 0xEC, 0x75 }, 3, 2, 0x200, 0x20, 0x800 },
    { { 0xEC, 0x76 }, 3, 2, 0x200, 0x20, 0x1000 },
    { { 0xEC, 0x79 }, 3, 2, 0x200, 0x20, 0x2000 },
    { { 0xEC, 0x71 }, 3, 2, 0x200, 0x20, 0x4000 },
    { { 0xEC, 0xDC }, 3, 2, 0x200, 0x20, 0x8000 },
    { { 0xEC, 0x39 }, 1, 2, 0x200, 0x10, 0x400 },
    { { 0xEC, 0x33 }, 1, 2, 0x200, 0x20, 0x400 },
    { { 0xEC, 0x35 }, 1, 2, 0x200, 0x20, 0x800 },
    { { 0xEC, 0x36 }, 1, 2, 0x200, 0x20, 0x1000 },
    { { 0xEC, 0x78 }, 1, 2, 0x200, 0x20, 0x2000 },
    { { 0x20, 0x35 }, 1, 2, 0x200, 0x20, 0x800 },
    { { 0x20, 0x36 }, 1, 2, 0x200, 0x20, 0x1000 },
    { { 0x20, 0x39 }, 1, 2, 0x200, 0x20, 0x2000 },
    { { 0xAD, 0x35 }, 1, 2, 0x200, 0x20, 0x800 },
    { { 0xAD, 0x36 }, 1, 2, 0x200, 0x20, 0x1000 },
    { { 0xAD, 0x39 }, 1, 2, 0x200, 0x20, 0x2000 },
    { { 0, 0 }, 0, 0, 0, 0, 0 }
};

/* 0xC784 */
static SceSysEventHandler g_nandSysEvent = {
    .size = sizeof(SceSysEventHandler),
    .name = "SceNand",
    .typeMask = 0x00FFFF00,
    .handler = nandSysEventHandler
};

/* Subroutine nandHwInit - Address 0x00008B30 */
static s32 nandHwInit(void)
{
    memset(&g_nand, 0, sizeof(g_nand));
    sceSysregEmcsmBusClockEnable();
    sceSysregEmcsmIoEnable();
    g_nand.mutexId = sceKernelCreateMutex("SceNand", 0x801, 0, NULL);
    g_nand.eventId = sceKernelCreateEventFlag("SceNand", 1, 0, NULL);
    g_nand.sm1Ops = sceKernelSm1ReferOperations();
    g_nand.clockEnabled = 0;
    HW(HW_NAND_INTR_STATUS) = 0x303;
    if (sceSysregGetTachyonVersion() < 0x500000)
        g_nand.hwConfig = 0x0B040205;
    else
        g_nand.hwConfig = 0x0B060309;
    HW(HW_NAND_CONFIG) = g_nand.hwConfig;
    sceKernelRegisterIntrHandler(SCE_NAND_INT, 2, nandIntrHandler, 0, NULL);
    sceKernelEnableIntr(SCE_NAND_INT);
    sceKernelRegisterSysEventHandler(&g_nandSysEvent);
    sceNandLock(0);
    if (!nandIsReady()) {
        g_nand.notReady = 1;
    } else {
        sceNandReset(NULL);
        sceNandDetectChip();
    }
    sceNandUnlock();
    return 0;
}

/* Subroutine nandIsReady - Address 0x00008C88 */
static s32 nandIsReady(void)
{
    return HW(HW_NAND_STATUS) & 1;
}

/* Subroutine nandIntrHandler - Address 0x00008C98 */
static s32 nandIntrHandler(void)
{
    u32 intr = HW(HW_NAND_INTR_STATUS);

    HW(HW_NAND_INTR_STATUS) = (intr & ~3) | (intr & (intr >> 8) & 3) | 0x300;
    pspSync();
    switch (g_nand.state) {
    case NAND_STATE_WAIT:
        break;
    case NAND_STATE_READ_START:
        g_nand.state = NAND_STATE_READ;
        if (g_nand.mode & 0x10)
            HW(HW_NAND_CONTROL) &= ~0x10000;
        else
            HW(HW_NAND_CONTROL) |= 0x10000;
        HW(HW_NAND_DMA_ADDRESS) = g_nand.ppn << 10;
        HW(HW_NAND_INTR_STATUS) &= ~0x103;
        HW(HW_NAND_DMA_CONTROL) = 0x301;
        break;
    case NAND_STATE_WRITE_START:
        g_nand.state = NAND_STATE_WRITE;
        nandWriteToFifo(g_nand.mode, g_nand.ppn, g_nand.user, g_nand.spare);
        break;
    case NAND_STATE_READ:
        g_nand.status |= nandReadFromFifo(g_nand.mode, g_nand.ppn, g_nand.user, g_nand.spare);
        g_nand.ppn++;
        if (g_nand.user != NULL)
            g_nand.user += 0x200;
        if (g_nand.spare != NULL) {
            if (g_nand.mode & 1)
                g_nand.spare += 0x10;
            else
                g_nand.spare += 0xC;
        }
        if (--g_nand.len <= 0)
            break;
        if (!nandIsReady()) {
            HW(HW_NAND_INTR_STATUS) &= ~0x203;
            if (!nandIsReady()) {
                g_nand.state = NAND_STATE_READ_START;
                break;
            }
            HW(HW_NAND_INTR_STATUS) = (HW(HW_NAND_INTR_STATUS) & ~1) | 0x202;
        }
        g_nand.state = NAND_STATE_READ;
        if (g_nand.mode & 0x10)
            HW(HW_NAND_CONTROL) &= ~0x10000;
        else
            HW(HW_NAND_CONTROL) |= 0x10000;
        HW(HW_NAND_DMA_ADDRESS) = g_nand.ppn << 10;
        HW(HW_NAND_INTR_STATUS) &= ~0x103;
        HW(HW_NAND_DMA_CONTROL) = 0x301;
        break;
    case NAND_STATE_WRITE:
        g_nand.status |= HW(HW_NAND_DMA_STATUS) != 0;
        g_nand.ppn++;
        if (g_nand.user != NULL)
            g_nand.user += 0x200;
        if (g_nand.spare != NULL) {
            if (g_nand.mode & 1)
                g_nand.spare += 0x10;
            else
                g_nand.spare += 0xC;
        }
        if (--g_nand.len <= 0)
            break;
        if (!nandIsReady()) {
            HW(HW_NAND_INTR_STATUS) &= ~0x203;
            if (!nandIsReady()) {
                g_nand.state = NAND_STATE_WRITE_START;
                break;
            }
            HW(HW_NAND_INTR_STATUS) = (HW(HW_NAND_INTR_STATUS) & ~1) | 0x202;
        }
        g_nand.state = NAND_STATE_WRITE;
        nandWriteToFifo(g_nand.mode, g_nand.ppn, g_nand.user, g_nand.spare);
        break;
    default:
        Kprintf("PANIC: EMC_SM interrupt occured!! (%08X, %08X)\n", g_nand.state, intr);
        break;
    }
    if (g_nand.len == 0) {
        sceKernelSetEventFlag(g_nand.eventId, 1);
        g_nand.state = NAND_STATE_IDLE;
    }
    return -1;
}

/* Subroutine sceNandSetWriteProtect - Address 0x00009014 */
s32 sceNandSetWriteProtect(s32 protect)
{
    u32 status = HW(HW_NAND_STATUS);
    s32 oldProtect = ((status ^ 0x80) >> 7) & 1;

    if (protect) {
        HW(HW_NAND_STATUS) = status & ~0x80;
    } else {
        HW(HW_NAND_STATUS) = status | 0x80;
        while (!(HW(HW_NAND_STATUS) & 0x80))
            ;
        g_nand.writeEnabled = 1;
        g_nand.writeEnableTime = sceKernelGetSystemTimeLow();
    }
    return oldProtect;
}

/* Subroutine sceNandLock - Address 0x00009094 */
s32 sceNandLock(s32 writeFlag)
{
    s32 ret = sceKernelLockMutex(g_nand.mutexId, 1, NULL);

    if (ret < 0)
        return ret;
    if (g_nand.clockEnabled == 0) {
        g_nand.clockEnabled = 1;
        sceSysregEmcsmBusClockEnable();
    }
    sceNandSetWriteProtect(writeFlag == 0);
    return 0;
}

/* Subroutine sceNandUnlock - Address 0x00009114 */
s32 sceNandUnlock(void)
{
    g_nand.scramble = 0;
    sceNandSetWriteProtect(1);
    if (g_nand.sm1Ops == NULL || ((SceNandSm1Ops *)g_nand.sm1Ops)->isClockInUse() == 0) {
        g_nand.clockEnabled = 0;
        sceSysregEmcsmBusClockDisable();
    }
    return sceKernelUnlockMutex(g_nand.mutexId, 1);
}

/* Subroutine sceNandReset - Address 0x00009180 */
s32 sceNandReset(u8 *status)
{
    s32 ret;
    u32 data;

    HW(HW_NAND_INTR_STATUS) &= ~1;
    HW(HW_NAND_COMMAND) = HW_NAND_COMMAND_RESET;
    ret = nandWaitReady();
    if (ret < 0)
        return ret;
    HW(HW_NAND_COMMAND) = 0x70;
    ret = SCE_ERROR_NAND_RESET_FAILED;
    data = HW(HW_NAND_DATA);
    if (status != NULL)
        *status = data;
    HW(HW_NAND_RESET) = 1;
    if (!(data & 1))
        ret = 0;
    return ret;
}

/* Subroutine sceNandReadId - Address 0x00009208 */
s32 sceNandReadId(u8 *id, s32 len)
{
    s32 i;

    HW(HW_NAND_COMMAND) = 0x90;
    HW(HW_NAND_ADDRESS) = 0;
    for (i = 0; i < len; i++) {
        u32 data = HW(HW_NAND_DATA);

        if (id != NULL)
            id[i] = data;
    }
    HW(HW_NAND_RESET) = 1;
    return 0;
}

/* Subroutine sceNandReadAccess - Address 0x00009260 */
s32 sceNandReadAccess(u32 ppn, void *user, void *spare, u32 len, SceNandEccMode_t mode)
{
    s32 intr;
    s32 ret;

    if (len > 0x20)
        return SCE_ERROR_INVALID_SIZE;
    if ((ppn & 0x1F) + len > 0x20)
        return SCE_ERROR_NAND_INVALID_PAGE;
    if (((u32)user | (u32)spare) & 3)
        return SCE_ERROR_INVALID_POINTER;
    intr = sceKernelCpuSuspendIntr();
    g_nand.len = len;
    g_nand.user = user;
    g_nand.spare = spare;
    g_nand.status = 0;
    g_nand.ppn = ppn;
    g_nand.mode = mode;
    if (!nandIsReady()) {
        HW(HW_NAND_INTR_STATUS) &= ~0x203;
        if (!nandIsReady()) {
            g_nand.state = NAND_STATE_READ_START;
            goto resume;
        }
        HW(HW_NAND_INTR_STATUS) = (HW(HW_NAND_INTR_STATUS) & ~1) | 0x202;
    }
    g_nand.state = NAND_STATE_READ;
    if (mode & 0x10)
        HW(HW_NAND_CONTROL) &= ~0x10000;
    else
        HW(HW_NAND_CONTROL) |= 0x10000;
    HW(HW_NAND_DMA_ADDRESS) = ppn << 10;
    HW(HW_NAND_INTR_STATUS) &= ~0x103;
    HW(HW_NAND_DMA_CONTROL) = 0x301;
resume:
    sceKernelCpuResumeIntrWithSync(intr);
    ret = sceKernelWaitEventFlag(g_nand.eventId, 1, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT, NULL, NULL);
    if (ret < 0)
        return ret;
    if (g_nand.status & 1)
        return SCE_ERROR_NAND_USER_ECC;
    if (g_nand.status & 2)
        return SCE_ERROR_NAND_SPARE_ECC;
    return 0;
}

/* Subroutine sceNandWriteAccess - Address 0x00009444 */
s32 sceNandWriteAccess(u32 ppn, void *user, void *spare, u32 len, SceNandEccMode_t mode)
{
    s32 intr;
    s32 ret;

    if (len > 0x20)
        return SCE_ERROR_INVALID_SIZE;
    if ((ppn & 0x1F) + len > 0x20)
        return SCE_ERROR_NAND_INVALID_PAGE;
    if ((u32)spare & 3)
        return SCE_ERROR_INVALID_POINTER;
    if (user == NULL && !(mode & 0x10))
        return SCE_ERROR_INVALID_MODE;
    if (spare == NULL && !(mode & 0x20))
        return SCE_ERROR_INVALID_MODE;
    ret = nandWaitReady();
    if (ret < 0)
        return ret;
    intr = sceKernelCpuSuspendIntr();
    g_nand.len = len;
    g_nand.status = 0;
    g_nand.ppn = ppn;
    g_nand.user = user;
    g_nand.spare = spare;
    g_nand.mode = mode;
    if (!nandIsReady()) {
        HW(HW_NAND_INTR_STATUS) &= ~0x203;
        if (!nandIsReady()) {
            g_nand.state = NAND_STATE_WRITE_START;
            goto resume;
        }
        HW(HW_NAND_INTR_STATUS) = (HW(HW_NAND_INTR_STATUS) & ~1) | 0x202;
    }
    g_nand.state = NAND_STATE_WRITE;
    nandWriteToFifo(mode, ppn, user, spare);
resume:
    sceKernelCpuResumeIntrWithSync(intr);
    ret = sceKernelWaitEventFlag(g_nand.eventId, 1, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT, NULL, NULL);
    if (ret < 0)
        return ret;
    if (g_nand.status != 0)
        return SCE_ERROR_NAND_WRITE_FAILED;
    return 0;
}

/* Subroutine sceNandEraseBlock - Address 0x00009608 */
s32 sceNandEraseBlock(u32 ppn)
{
    s32 ret;
    s8 status;

    ret = nandWaitReady();
    if (ret < 0)
        return ret;
    if (g_nand.writeEnabled) {
        g_nand.writeEnabled = 0;
        /* Give the write enable signal time to settle. */
        if (sceKernelGetSystemTimeLow() - g_nand.writeEnableTime < 10)
            sceKernelDelayThread(10);
    }
    HW(HW_NAND_COMMAND) = 0x60;
    HW(HW_NAND_ADDRESS) = ppn << 10;
    HW(HW_NAND_INTR_STATUS) &= ~1;
    HW(HW_NAND_COMMAND) = 0xD0;
    ret = nandWaitReady();
    if (ret < 0)
        return ret;
    HW(HW_NAND_COMMAND) = 0x70;
    status = HW(HW_NAND_DATA);
    HW(HW_NAND_RESET) = 1;
    if (status >= 0)
        return SCE_ERROR_NAND_WRITE_PROTECTED;
    if (status & 1)
        return SCE_ERROR_NAND_ERASE_FAILED;
    return 0;
}

/* Subroutine sceNandReadExtraOnly - Address 0x0000970C */
s32 sceNandReadExtraOnly(u32 ppn, void *spare, u32 len)
{
    u8 *buf = spare;
    s32 ret;
    s32 i;
    s32 j;

    if (len > 0x20)
        return SCE_ERROR_INVALID_SIZE;
    if ((ppn & 0x1F) + len > 0x20)
        return SCE_ERROR_NAND_INVALID_PAGE;
    if (buf == NULL)
        return SCE_ERROR_INVALID_POINTER;
    ret = 0;
    for (i = 0; i < (s32)len; i++) {
        ret = nandWaitReady();
        if (ret < 0)
            break;
        HW(HW_NAND_COMMAND) = 0x50;
        HW(HW_NAND_ADDRESS) = ppn << 10;
        for (j = 0; j < 4; j++) {
            u32 data = HW(HW_NAND_DATA);

            buf[0] = data;
            buf[1] = data >> 8;
            buf[2] = data >> 16;
            buf[3] = data >> 24;
            buf += 4;
        }
        ppn++;
    }
    HW(HW_NAND_RESET) = 1;
    return ret;
}

/* Subroutine nandInit - Address 0x00009814 */
s32 nandInit(void)
{
    nandHwInit();
    return 0;
}

/* Subroutine nandEnd - Address 0x00009834 */
s32 nandEnd(void)
{
    sceNandLock(0);
    sceKernelUnregisterSysEventHandler(&g_nandSysEvent);
    sceKernelDeleteMutex(g_nand.mutexId);
    sceKernelDeleteEventFlag(g_nand.eventId);
    sceKernelReleaseIntrHandler(SCE_NAND_INT);
    return 0;
}

/* Subroutine sceNandReadStatus - Address 0x00009888 */
s32 sceNandReadStatus(void)
{
    u8 status;

    HW(HW_NAND_COMMAND) = 0x70;
    status = HW(HW_NAND_DATA);
    HW(HW_NAND_RESET) = 1;
    return status;
}

/* Subroutine sceNandSetScramble - Address 0x000098BC */
s32 sceNandSetScramble(u32 scramble)
{
    g_nand.scramble = scramble;
    return 0;
}

/* Subroutine sceNandReadPages - Address 0x000098CC */
s32 sceNandReadPages(u32 ppn, void *user, void *spare, u32 len)
{
    s32 ret = sceNandReadAccess(ppn, user, spare, len, 0);

    if (spare == NULL && ret == (s32)SCE_ERROR_NAND_SPARE_ECC)
        ret = 0;
    return ret;
}

/* Subroutine sceNandWritePages - Address 0x00009910 */
s32 sceNandWritePages(u32 ppn, void *user, void *spare, u32 len)
{
    u32 mode = (user != NULL) ? 0 : NO_AUTO_USER_ECC;

    if (spare == NULL)
        mode |= NO_AUTO_SPARE_ECC;
    return sceNandWriteAccess(ppn, user, spare, len, mode);
}

/* Subroutine sceNandReadPagesRawExtra - Address 0x00009938 */
s32 sceNandReadPagesRawExtra(u32 ppn, void *user, void *spare, u32 len)
{
    return sceNandReadAccess(ppn, user, spare, len, NO_AUTO_SPARE_ECC);
}

/* Subroutine sceNandWritePagesRawExtra - Address 0x00009954 */
s32 sceNandWritePagesRawExtra(u32 ppn, void *user, void *spare, u32 len)
{
    u32 mode = (user != NULL) ? NO_AUTO_SPARE_ECC : (NO_AUTO_USER_ECC | NO_AUTO_SPARE_ECC);

    return sceNandWriteAccess(ppn, user, spare, len, mode);
}

/* Subroutine sceNandReadPagesRawAll - Address 0x00009978 */
s32 sceNandReadPagesRawAll(u32 ppn, void *user, void *spare, u32 len)
{
    return sceNandReadAccess(ppn, user, spare, len, NO_AUTO_USER_ECC | NO_AUTO_SPARE_ECC | USER_ECC_IN_SPARE);
}

/* Subroutine sceNandWritePagesRawAll - Address 0x00009994 */
s32 sceNandWritePagesRawAll(u32 ppn, void *user, void *spare, u32 len)
{
    return sceNandWriteAccess(ppn, user, spare, len, NO_AUTO_USER_ECC | NO_AUTO_SPARE_ECC | USER_ECC_IN_SPARE);
}

/* Subroutine nandSysEventHandler - Address 0x000099B0 */
static s32 nandSysEventHandler(s32 eventId, char *eventName __attribute__((unused)),
    void *param __attribute__((unused)), s32 *result __attribute__((unused)))
{
    switch (eventId) {
    case SCE_SYSTEM_SUSPEND_EVENT_PHASE0_4:
        break;
    case SCE_SYSTEM_RESUME_EVENT_PHASE0_4:
        sceSysregEmcsmBusClockEnable();
        sceSysregEmcsmIoEnable();
        HW(HW_NAND_INTR_STATUS) = 0x303;
        HW(HW_NAND_CONFIG) = g_nand.hwConfig;
        sceNandSetWriteProtect(0);
        if (g_nand.sm1Ops != NULL && ((SceNandSm1Ops *)g_nand.sm1Ops)->isClockInUse() != 0) {
            g_nand.clockEnabled = 1;
        } else {
            g_nand.clockEnabled = 0;
            sceSysregEmcsmBusClockDisable();
        }
        break;
    }
    return 0;
}

/* The 'bitrev' instruction: reverse the order of the bits. */
static inline u32 nandBitrev(u32 value)
{
    u32 ret;

    asm ("bitrev %0, %1" : "=r" (ret) : "r" (value));
    return ret;
}

/* Subroutine nandReadFromFifo - Address 0x00009A58 */
static s32 nandReadFromFifo(u32 mode, u32 ppn, u8 *user, u8 *spare)
{
    u32 buf[4];     /* user ECC word, then the 12 bytes of the spare area */
    u8 *bytes = (u8 *)buf;
    s32 ret = 0;

    if (user != NULL) {
        u32 *src = (u32 *)NAND_SCRATCH;
        u32 *dst = (u32 *)user;
        s32 i;

        pspCache(0x19, (void *)(NAND_SCRATCH + 0x000));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x040));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x080));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x0C0));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x100));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x140));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x180));
        pspCache(0x19, (void *)(NAND_SCRATCH + 0x1C0));
        /* Cached destination: allocate the lines which are fully overwritten. */
        if ((0xD3 >> ((u32)user >> 29)) & 1) {
            if (((u32)user & 0x3F) == 0)
                pspCache(0x18, user);
            pspCache(0x18, user + 0x40);
            pspCache(0x18, user + 0x80);
            pspCache(0x18, user + 0xC0);
            pspCache(0x18, user + 0x100);
            pspCache(0x18, user + 0x140);
            pspCache(0x18, user + 0x180);
            if (((u32)user & 0x3F) == 0)
                pspCache(0x18, user + 0x1C0);
        }
        if (g_nand.scramble != 0) {
            u32 key = (g_nand.scramble >> 21) | (g_nand.scramble << 11);
            u32 state = ((ppn >> 17) | (ppn << 15)) ^ (key * 7);
            u32 *end = dst + 128;

            src = (u32 *)(NAND_SCRATCH | (((ppn ^ key) & 0x1F) << 4));
            do {
                u32 w0 = src[0];
                u32 w1 = src[1];
                u32 w2 = src[2];
                u32 w3 = src[3];

                src += 4;
                w0 -= state;
                state += w0;
                dst[0] = w0;
                w1 -= state;
                state ^= w1;
                dst[1] = w1;
                w2 -= state;
                state -= w2;
                dst[2] = w2;
                w3 -= state;
                state += w3;
                dst[3] = w3;
                state += key;
                dst += 4;
                src = (u32 *)((u32)src & ~0x200);
                state = nandBitrev(state);
            } while (dst != end);
        } else {
            for (i = 0; i < 128; i++)
                *dst++ = *src++;
        }
    }
    if (!(mode & NO_AUTO_USER_ECC) && HW(HW_NAND_DMA_STATUS) != 0)
        ret = 1;
    buf[0] = HW(HW_NAND_DMA_ECC);
    buf[1] = HW(HW_NAND_DMA_SPARE0);
    buf[2] = HW(HW_NAND_DMA_SPARE1);
    buf[3] = HW(HW_NAND_DMA_SPARE2);
    if (!(mode & NO_AUTO_SPARE_ECC)) {
        if (sceNandCorrectEcc(&bytes[4], (bytes[12] | (bytes[13] << 8)) & 0xFFF) == -3)
            ret |= 2;
    }
    if (spare != NULL) {
        u32 *out = (u32 *)spare;

        if (mode & USER_ECC_IN_SPARE) {
            out[0] = buf[0];
            out[1] = buf[1];
            out[2] = buf[2];
            out[3] = buf[3];
        } else {
            out[0] = buf[1];
            out[1] = buf[2];
            out[2] = buf[3];
        }
    }
    return ret;
}

/* Subroutine nandWriteToFifo - Address 0x00009C7C */
static s32 nandWriteToFifo(u32 mode, u32 ppn, u8 *user, u8 *spare)
{
    u32 *dst = (u32 *)NAND_SCRATCH;
    s32 i;

    pspCache(0x18, (void *)(NAND_SCRATCH + 0x000));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x040));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x080));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x0C0));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x100));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x140));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x180));
    pspCache(0x18, (void *)(NAND_SCRATCH + 0x1C0));
    if (user != NULL) {
        u32 *src = (u32 *)user;

        if (g_nand.scramble != 0) {
            u32 key = (g_nand.scramble >> 21) | (g_nand.scramble << 11);
            u32 state = ((ppn >> 17) | (ppn << 15)) ^ (key * 7);
            u32 *end = src + 128;

            dst = (u32 *)(NAND_SCRATCH | (((ppn ^ key) & 0x1F) << 4));
            do {
                u32 w0 = src[0];
                u32 w1 = src[1];
                u32 w2 = src[2];
                u32 w3 = src[3];

                src += 4;
                dst[0] = w0 + state;
                state += w0;
                dst[1] = w1 + state;
                state ^= w1;
                dst[2] = w2 + state;
                state -= w2;
                dst[3] = w3 + state;
                state += w3;
                state += key;
                dst += 4;
                dst = (u32 *)((u32)dst & ~0x200);
                state = nandBitrev(state);
            } while (src != end);
        } else {
            for (i = 0; i < 128; i++)
                *dst++ = *src++;
        }
    } else {
        for (i = 0; i < 128; i++)
            *dst++ = 0xFFFFFFFF;
    }
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x000));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x040));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x080));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x0C0));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x100));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x140));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x180));
    pspCache(0x1B, (void *)(NAND_SCRATCH + 0x1C0));
    if (!(mode & NO_AUTO_USER_ECC)) {
        HW(HW_NAND_CONTROL) |= 0x20000;
    } else {
        u32 userEcc = 0xFFFFFFFF;

        if ((mode & USER_ECC_IN_SPARE) & (spare != NULL))
            userEcc = (spare[2] << 16) | (spare[1] << 8) | spare[0];
        HW(HW_NAND_DMA_ECC) = userEcc;
        HW(HW_NAND_CONTROL) &= ~0x20000;
    }
    if (spare != NULL) {
        u32 *in;

        if (mode & USER_ECC_IN_SPARE)
            spare += 4;
        in = (u32 *)spare;
        if (!(mode & NO_AUTO_SPARE_ECC)) {
            u32 data[2];
            s32 ecc;

            data[0] = in[0];
            data[1] = in[1];
            ecc = sceNandCalcEcc((u8 *)data);
            HW(HW_NAND_DMA_SPARE0) = data[0];
            HW(HW_NAND_DMA_SPARE1) = data[1];
            HW(HW_NAND_DMA_SPARE2) = ecc | 0xFFFFF000;
        } else {
            HW(HW_NAND_DMA_SPARE0) = in[0];
            HW(HW_NAND_DMA_SPARE1) = in[1];
            HW(HW_NAND_DMA_SPARE2) = in[2];
        }
    } else {
        HW(HW_NAND_DMA_SPARE0) = 0xFFFFFFFF;
        HW(HW_NAND_DMA_SPARE1) = 0xFFFFFFFF;
        HW(HW_NAND_DMA_SPARE2) = 0xFFFFFFFF;
    }
    HW(HW_NAND_DMA_ADDRESS) = ppn << 10;
    HW(HW_NAND_INTR_STATUS) &= ~0x103;
    HW(HW_NAND_DMA_CONTROL) = 0x303;
    return 0;
}

/* Subroutine nandWaitReady - Address 0x00009EEC */
static s32 nandWaitReady(void)
{
    s32 intr;
    s32 ret;
    s32 i;

    if (nandIsReady())
        return 0;
    if (sceKernelIsIntrContext()) {
        while (!nandIsReady()) {
            for (i = 999; i >= 0; i--)
                asm volatile ("");
        }
        return 0;
    }
    intr = sceKernelCpuSuspendIntr();
    g_nand.state = NAND_STATE_WAIT;
    g_nand.len = 0;
    if (!nandIsReady()) {
        HW(HW_NAND_INTR_STATUS) &= ~0x203;
        if (!nandIsReady()) {
            sceKernelCpuResumeIntrWithSync(intr);
            ret = sceKernelWaitEventFlag(g_nand.eventId, 1, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
                NULL, NULL);
            return pspMin(ret, 0);
        }
        HW(HW_NAND_INTR_STATUS) = (HW(HW_NAND_INTR_STATUS) & ~1) | 0x202;
    }
    g_nand.state = NAND_STATE_IDLE;
    sceKernelCpuResumeIntrWithSync(intr);
    return 0;
}

/* Subroutine sceNandDetectChip - Address 0x0000A010 */
s32 sceNandDetectChip(void)
{
    u8 id[2];
    s32 ret;
    s32 found;
    s32 i;

    ret = sceNandReadId(id, 2);
    if (ret < 0)
        return ret;
    g_nandProp.totalBlocks = 0;
    g_nandProp.device = id[1];
    g_nandProp.pageSize = 0;
    g_nandProp.pagesPerBlock = 0;
    g_nandProp.manufacturer = id[0];
    found = 0;
    /* The last (all zero) entry is not looked at. */
    for (i = 0; i < 23; i++) {
        if (g_nandChips[i].id[0] == id[0] && g_nandChips[i].id[1] == id[1]) {
            found = 1;
            break;
        }
    }
    if (!found)
        return SCE_ERROR_NOT_SUPPORTED;
    g_nandProp.pageSize = g_nandChips[i].pageSize;
    g_nandProp.pagesPerBlock = g_nandChips[i].pagesPerBlock;
    g_nandProp.totalBlocks = g_nandChips[i].totalBlocks;
    g_nandProp.makerBlocks = g_nandChips[i].makerBlocks;
    if (sceSysregGetTachyonVersion() < 0x500000)
        g_nandProp.makerBlocks = 1;
    if (g_nandProp.pageSize == 0x200 && g_nandProp.pagesPerBlock == 0x20)
        return 0;
    return SCE_ERROR_NOT_IMPLEMENTED;
}

/* Subroutine sceNandWriteBlockWithVerify - Address 0x0000A134 */
s32 sceNandWriteBlockWithVerify(u32 ppn, void *user, void *spare)
{
    s32 ret;
    s32 i = 0;

    do {
        ret = sceNandEraseBlockWithRetry(ppn);
        i++;
        if (ret >= 0) {
            ret = sceNandWritePages(ppn, user, spare, g_nandProp.pagesPerBlock);
            if (ret > 0)
                ret = 0;
        }
        if (ret < 0)
            return ret;
        ret = sceNandVerifyBlockWithRetry(ppn, user, spare);
        if (ret >= 0)
            return 0;
    } while (i < 4);
    return ret;
}

/* Subroutine sceNandReadBlockWithRetry - Address 0x0000A1E8 */
s32 sceNandReadBlockWithRetry(u32 ppn, void *user, void *spare)
{
    s32 ret;
    s32 i = 0;

    do {
        ret = sceNandReadPages(ppn, user, spare, g_nandProp.pagesPerBlock);
        i++;
        if (ret >= 0)
            return 0;
    } while (i < 4);
    return ret;
}

/* Subroutine sceNandVerifyBlockWithRetry - Address 0x0000A26C */
s32 sceNandVerifyBlockWithRetry(u32 ppn, void *user, void *spare)
{
    s32 ret;
    s32 retry;
    s32 i;

    for (i = 0; i < g_nandProp.pagesPerBlock; i++) {
        retry = 0;
        do {
            ret = sceNandReadPages(ppn + i, g_nandVerifyUser, g_nandVerifySpare, 1);
            if (ret < 0) {
                if (++retry >= 4)
                    return ret;
            }
            if (user != NULL
                && memcmp(g_nandVerifyUser, (u8 *)user + g_nandProp.pageSize * i, g_nandProp.pageSize) != 0)
                return SCE_ERROR_NAND_VERIFY_FAILED;
            if (spare != NULL && memcmp(g_nandVerifySpare, (u8 *)spare + i * 0xC, 8) != 0)
                return SCE_ERROR_NAND_VERIFY_FAILED;
        } while (ret < 0);
    }
    return 0;
}

/* Subroutine sceNandEraseBlockWithRetry - Address 0x0000A3BC */
s32 sceNandEraseBlockWithRetry(u32 ppn)
{
    s32 ret = SCE_ERROR_NAND_INVALID_PAGE;
    s32 i = 0;

    if (ppn % g_nandProp.pagesPerBlock == 0) {
        do {
            ret = sceNandEraseBlock(ppn);
            i++;
            if (ret >= 0)
                return 0;
        } while (i < 4);
    }
    return ret;
}

/* Subroutine sceNandIsBadBlock - Address 0x0000A430 */
s32 sceNandIsBadBlock(u32 ppn)
{
    SceNandSpare_t spare;
    s32 ret = SCE_ERROR_NAND_INVALID_PAGE;
    s32 i = 0;

    if (ppn % g_nandProp.pagesPerBlock == 0) {
        do {
            ret = sceNandReadPagesRawAll(ppn, NULL, &spare, 1);
            i++;
            if (ret >= 0)
                return spare.block_stat != 0xFF;
        } while (i < 4);
    }
    return ret;
}

/* Subroutine sceNandDoMarkAsBadBlock - Address 0x0000A4BC */
s32 sceNandDoMarkAsBadBlock(u32 ppn)
{
    s32 ret;
    s32 retry;
    s32 i;

    if (ppn % g_nandProp.pagesPerBlock != 0)
        return SCE_ERROR_NAND_INVALID_PAGE;
    memset(g_nandMarkUser, 0, sizeof(g_nandMarkUser));
    memset(g_nandMarkSpare, 0xFF, sizeof(g_nandMarkSpare));
    g_nandMarkSpare[1] = 0xF0;  /* block status */
    retry = 0;                  /* shared by all the pages of the block */
    for (i = 0; i < g_nandProp.pagesPerBlock; i++) {
        do {
            ret = sceNandWritePages(ppn + i, g_nandMarkUser, g_nandMarkSpare, 1);
        } while (ret < 0 && ++retry < 4);
    }
    return 0;
}

/* Subroutine sceNandDumpWearBBMSize - Address 0x0000A5C8 */
s32 sceNandDumpWearBBMSize(void)
{
    s32 count = 0;
    s32 ret;
    s32 i;

    for (i = 0; i < g_nandProp.totalBlocks; i++) {
        s32 bad = 0;

        ret = sceNandDetectChipMakersBBM(i * g_nandProp.pagesPerBlock);
        if (ret < 0)
            return ret;
        if (ret == 1) {
            count++;
        } else {
            if (sceNandTestBlock(i * g_nandProp.pagesPerBlock) < 0) {
                sceNandDoMarkAsBadBlock(i * g_nandProp.pagesPerBlock);
                bad = 1;
            }
            if (bad)
                count++;
        }
    }
    return count;
}

/* Subroutine sceNandCountChipMakersBBM - Address 0x0000A6B4 */
s32 sceNandCountChipMakersBBM(void)
{
    s32 count = 0;
    s32 ret;
    s32 i;

    for (i = 0; i < g_nandProp.totalBlocks; i++) {
        ret = sceNandDetectChipMakersBBM(i * g_nandProp.pagesPerBlock);
        count += (ret == 1);
        if (ret < 0)
            return ret;
    }
    return count;
}

/* Subroutine sceNandDetectChipMakersBBM - Address 0x0000A748 */
s32 sceNandDetectChipMakersBBM(u32 ppn)
{
    s32 bad = 0;
    s32 ret;
    s32 retry;
    s32 i;

    for (i = 0; i < g_nandProp.makerBlocks; i++) {
        retry = 0;
        do {
            ret = sceNandReadPagesRawAll(ppn + i, g_nandBbmUser, &g_nandBbmSpare, 1);
            retry++;
        } while (ret < 0 && retry < 4);
        if (ret < 0)
            return ret;
        if (g_nandBbmSpare.block_stat != 0xFF)
            bad = 1;
        if (bad)
            return 1;
    }
    return 0;
}

/* Subroutine sceNandEraseAllBlock - Address 0x0000A840 */
s32 sceNandEraseAllBlock(void)
{
    s32 count = 0;
    s32 ret;
    s32 i;

    for (i = 0; i < g_nandProp.totalBlocks; i++) {
        ret = sceNandEraseBlockWithRetry(i * g_nandProp.pagesPerBlock);
        count += (ret < 0);
        if (ret == (s32)SCE_ERROR_NAND_WRITE_PROTECTED) {
            count = SCE_ERROR_NAND_WRITE_PROTECTED;
            break;
        }
    }
    return count;
}

/* Subroutine sceNandTestBlock - Address 0x0000A8D8 */
s32 sceNandTestBlock(u32 ppn)
{
    u8 user[0x4000];    /* 32 pages */
    u8 spare[0x200];
    s32 ret;
    s32 i;
    s32 j;

    if (ppn % g_nandProp.pagesPerBlock != 0)
        return SCE_ERROR_NAND_INVALID_PAGE;
    ret = sceNandEraseBlockWithRetry(ppn);
    if (ret < 0)
        return ret;
    ret = sceNandReadPagesRawAll(ppn, user, spare, g_nandProp.pagesPerBlock);
    if (ret < 0)
        return ret;
    for (i = 0; i < g_nandProp.pagesPerBlock; i++) {
        for (j = 0; j < 0x200; j += 4) {
            if (*(u32 *)&user[i * 0x200 + j] != 0xFFFFFFFF)
                return SCE_ERROR_NAND_ERASE_FAILED;
        }
        for (j = 4; j < 16; j++) {
            if (spare[i * 16 + j] != 0xFF)
                return SCE_ERROR_NAND_ERASE_FAILED;
        }
    }
    i = 0;
    do {
        switch (i) {
        case 0:
            memset(user, 0, sizeof(user));
            memset(spare, 0, 0x180);
            break;
        case 1:
            memset(user, 0xFF, sizeof(user));
            memset(spare, 0xFF, 0x180);
            break;
        }
        ret = sceNandWriteBlockWithVerify(ppn, user, spare);
        i++;
    } while (ret >= 0 && i < 2);
    sceNandEraseBlockWithRetry(ppn);
    return ret;
}

/* Subroutine sceNandGetPageSize - Address 0x0000AA88 */
s32 sceNandGetPageSize(void)
{
    return g_nandProp.pageSize;
}

/* Subroutine sceNandGetPagesPerBlock - Address 0x0000AA94 */
s32 sceNandGetPagesPerBlock(void)
{
    return g_nandProp.pagesPerBlock;
}

/* Subroutine sceNandGetTotalBlocks - Address 0x0000AAA0 */
s32 sceNandGetTotalBlocks(void)
{
    return g_nandProp.totalBlocks;
}

/* Subroutine sceNandWriteBlock - Address 0x0000AAAC */
s32 sceNandWriteBlock(u32 ppn, void *user, void *spare)
{
    s32 ret = sceNandEraseBlockWithRetry(ppn);

    if (ret >= 0)
        ret = pspMin(sceNandWritePages(ppn, user, spare, g_nandProp.pagesPerBlock), 0);
    return ret;
}

/* Parity of the byte 'x' (0x6996 is the parity table of a nibble). */
static inline u32 nandParity(u32 x)
{
    return ((0x6996 >> (x & 0xF)) ^ (0x6996 >> (x >> 4))) & 1;
}

/* The 12 bit ECC of 8 bytes. */
static inline u32 nandComputeEcc(const u8 *buf)
{
    u32 b0 = buf[0];
    u32 b1 = buf[1];
    u32 b2 = buf[2];
    u32 b3 = buf[3];
    u32 b4 = buf[4];
    u32 b5 = buf[5];
    u32 b6 = buf[6];
    u32 b7 = buf[7];
    u32 all = b0 ^ b1 ^ b2 ^ b3 ^ b4 ^ b5 ^ b6 ^ b7;

    return nandParity(all & 0x55)
        | (nandParity(all & 0x33) << 1)
        | (nandParity(all & 0x0F) << 2)
        | (nandParity(b0 ^ b2 ^ b4 ^ b6) << 3)
        | (nandParity(b0 ^ b1 ^ b4 ^ b5) << 4)
        | (nandParity(b0 ^ b1 ^ b2 ^ b3) << 5)
        | (nandParity(all & 0xAA) << 6)
        | (nandParity(all & 0xCC) << 7)
        | (nandParity(all & 0xF0) << 8)
        | (nandParity(b1 ^ b3 ^ b5 ^ b7) << 9)
        | (nandParity(b2 ^ b3 ^ b6 ^ b7) << 10)
        | (nandParity(b4 ^ b5 ^ b6 ^ b7) << 11);
}

/* Subroutine sceNandCalcEcc - Address 0x0000AB0C */
s32 sceNandCalcEcc(u8 *buf)
{
    return nandComputeEcc(buf);
}

/* Subroutine sceNandVerifyEcc - Address 0x0000AD38 */
s32 sceNandVerifyEcc(u8 *buf, u16 ecc)
{
    return nandEccDecode(buf, ecc, 0);
}

/* Subroutine sceNandCorrectEcc - Address 0x0000AD54 */
s32 sceNandCorrectEcc(u8 *buf, u16 ecc)
{
    return nandEccDecode(buf, ecc, 1);
}

s32 sceNandCollectEcc(u8 *buf, u16 ecc) __attribute__((alias("sceNandCorrectEcc")));

/*
 * Subroutine nandEccDecode - Address 0x0000AD70
 *
 * Returns 0 if the ECC matches, -1 for a single bit error in the data, -2 for a single bit error in the ECC and
 * -3 for an error which can't be corrected.
 */
static s32 nandEccDecode(u8 *buf, u16 ecc, s32 correct)
{
    u32 diff = nandComputeEcc(buf) ^ ecc;
    u32 syndrome;
    s32 bits;
    s32 i;

    if (diff == 0)
        return 0;
    syndrome = ((diff >> 6) ^ diff) & 0x3F;
    if (syndrome == 0x3F) {
        /* The original always flips the same bit, wherever the error is. */
        if (correct)
            buf[7] ^= 0x80;
        return -1;
    }
    bits = 0;
    for (i = 0; i < 6; i++)
        bits += (syndrome >> i) & 1;
    if (bits == 1)
        return -2;
    return -3;
}
