/* Copyright (C) 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/* DMA manager: hands out DMA operations and schedules them on the 16 channels of the two PL080 DMA controllers. */

#include <common_imp.h>
#include <common/hardware.h>
#include <dmacman.h>
#include <interruptman.h>
#include <sysmem_kdebug.h>
#include <sysmem_suspend_kernel.h>
#include <sysmem_sysclib.h>
#include <threadman_kernel.h>

SCE_MODULE_INFO("sceDMAManager", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
    | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 8);
SCE_MODULE_BOOTSTART("_sceDmacManModuleStart");
SCE_MODULE_REBOOT_BEFORE("_sceDmacManModuleRebootBefore");
SCE_SDK_VERSION(SDK_VERSION);

int sceKernelDmaExit(void *arg0, s32 arg1, s32 arg2, s32 arg3)
    __attribute__((alias("_sceDmacManModuleRebootBefore")));

/* DMA controller register blocks (PL080_REGS) and their channel registers (PL080_CHREGS). */
#define DMAC0_BASE              (0xBC900000)
#define DMAC1_BASE              (0xBCA00000)
/* System controller: bus clock enable; bit 5 = DMAC0, bit 6 = DMAC1. */
#define SYSREG_BUS_CLOCK_ADDR   (0xBC100050)

/* sceKernelDmaOperation.uiFlag */
#define DMA_OP_QUEUED           (0x0001)
#define DMA_OP_RUNNING          (0x0002)
#define DMA_OP_ERROR            (0x0010)
#define DMA_OP_ABORTED          (0x0020)
#define DMA_OP_DONE             (0x0040)
#define DMA_OP_ASSIGNED         (0x0100)
#define DMA_OP_FREE             (0x1000)

typedef struct {
    sceKernelDmaOperation *chOp[16];    // 0x000: operation running on each channel
    sceKernelDmaOperation ops[32];      // 0x040
    u32 excludeMask;                    // 0x840
    u32 reserveMask;                    // 0x844
    u32 usedMask;                       // 0x848
    sceKernelDmaOperation *freeList;    // 0x84C
    sceKernelDmaOperation *queueHead;   // 0x850
    sceKernelDmaOperation *queueTail;   // 0x854
    s32 (*ddrFlush)(s32);               // 0x858
    SceUID evFlag;                      // 0x85C
} __attribute__((aligned(64))) SceDmacMan;

SceDmacMan g_dmacman; // 0x00002000

static void dmaOpAbort(sceKernelDmaOperation *op);
static s32 dmaIntrHandler(s32 intrNum, void *arg);
static s32 dmaOpSchedule(void);
static s32 dmaSuspendHandler(s32 unk, void *param);
static s32 dmaResumeHandler(s32 unk, void *param);
static s32 dmaDummyDdrFlush(s32 arg);
static void dmacClkEnable(s32 dmac);

static inline void dmacClkDisable(s32 dmac)
{
    s32 intr = sceKernelCpuSuspendIntr();

    HW(SYSREG_BUS_CLOCK_ADDR) &= ~(0x20 << dmac);
    sceKernelCpuResumeIntr(intr);
}

/* Reverses the bit order of 'value' (the 'bitrev' instruction). */
static inline u32 dmacBitrev(u32 value)
{
    u32 ret;

    __asm__ ("bitrev %0, %1" : "=r" (ret) : "r" (value));
    return ret;
}

/* Enables the clock of a DMA controller, and resets the controller if the clock was off. */
static inline void dmacClkEnableInline(s32 dmac)
{
    u32 bit = 0x20 << dmac;
    u32 clk = HW(SYSREG_BUS_CLOCK_ADDR);
    u32 base;
    s32 i;

    if ((clk & bit) == 0) {
        HW(SYSREG_BUS_CLOCK_ADDR) = clk | bit;
        base = dmac != 0 ? DMAC1_BASE : DMAC0_BASE;
        HW(base + 0x30) |= 1;
        HW(base + 0x34) = 0;
        for (i = 0; i < 8; i++) {
            HW(base + 0x100 + i * 0x20) = 0;
            HW(base + 0x104 + i * 0x20) = 0;
            HW(base + 0x108 + i * 0x20) = 0;
            HW(base + 0x10C + i * 0x20) = 0;
            HW(base + 0x110 + i * 0x20) = 0;
        }
        HW(base + 8) = 0xFF;
        HW(base + 0x10) = 0xFF;
    }
}

/* Subroutine module_bootstart - Address 0x00000000 */
int _sceDmacManModuleStart(SceSize argSize __attribute__((unused)), const void *argBlock __attribute__((unused)))
{
    s32 intr;
    s32 err;
    s32 i;

    intr = sceKernelCpuSuspendIntr();
    memset(g_dmacman.ops, 0, sizeof(g_dmacman.ops));
    g_dmacman.ops[0].pNext = &g_dmacman.ops[1];
    g_dmacman.freeList = &g_dmacman.ops[0];
    for (i = 1; i < 32; i++) {
        g_dmacman.ops[i].pNext = &g_dmacman.ops[i + 1];
        g_dmacman.ops[i].evpat = 1 << i;
        g_dmacman.ops[i].pPrev = &g_dmacman.ops[i - 1];
        g_dmacman.ops[i - 1].uiFlag = DMA_OP_FREE;
    }
    g_dmacman.ops[0].evpat = 1;
    g_dmacman.ops[31].uiFlag = DMA_OP_FREE;
    g_dmacman.ops[31].pNext = NULL;
    g_dmacman.queueHead = NULL;
    g_dmacman.queueTail = NULL;
    sceKernelRegisterSuspendHandler(0x14, dmaSuspendHandler, NULL);
    sceKernelRegisterResumeHandler(0x14, dmaResumeHandler, NULL);

    err = 0;
    for (i = 0; i < 2; i++) {
        err |= sceKernelRegisterIntrHandler(22 + i, 2, dmaIntrHandler, (void *)i, NULL);
        err |= sceKernelEnableIntr(22 + i);
    }
    if (err < 0) {
        for (i = 0; i < 2; i++)
            sceKernelReleaseIntrHandler(22 + i);
        err = SCE_ERROR_KERNEL_DMAC_REQUEST_FAILED;
    }
    sceKernelDmaRegisterDdrFlush(dmaDummyDdrFlush);
    sceKernelCpuResumeIntr(intr);
    g_dmacman.evFlag = sceKernelCreateEventFlag("SceDmacmanEvflag", 0x200, 0, NULL);
    return err;
}

/* Subroutine module_reboot_before - Address 0x0000019C */
int _sceDmacManModuleRebootBefore(void *arg0 __attribute__((unused)), s32 arg1 __attribute__((unused)),
    s32 arg2 __attribute__((unused)), s32 arg3 __attribute__((unused)))
{
    s32 intr;
    s32 err;
    s32 i;
    s32 j;
    u32 base;

    intr = sceKernelCpuSuspendIntr();
    for (i = 0; i < 2; i++) {
        for (j = 0; j < 8; j++) {
            base = (i != 0 ? DMAC1_BASE + 0x100 : DMAC0_BASE + 0x100) + j * 0x20;
            HW(base + 0x10) |= 0x40000;
            while (HW(base + 0x10) & 0x20000)
                ;
            HW(base + 0x10) &= 0xFFFF3FFE;
        }
    }
    sceKernelDmaOpAllCancel();

    err = 0;
    for (i = 0; i < 2; i++) {
        base = i != 0 ? DMAC1_BASE : DMAC0_BASE;
        HW(base + 0x30) &= ~1;
        HW(base + 8) = 0xFF;
        HW(base + 0x10) = 0xFF;
        err |= sceKernelReleaseIntrHandler(22 + i);
        dmacClkDisable(i);
    }
    sceKernelCpuResumeIntr(intr);
    if (err < 0)
        return SCE_ERROR_KERNEL_DMAC_REQUEST_FAILED;
    sceKernelDeleteEventFlag(g_dmacman.evFlag);
    return 0;
}

/* Subroutine sceKernelDmaRegisterDdrFlush - Address 0x00000300 */
s32 sceKernelDmaRegisterDdrFlush(s32 (*func)(s32))
{
    if (func != NULL)
        g_dmacman.ddrFlush = func;
    else
        g_dmacman.ddrFlush = dmaDummyDdrFlush;
    return 0;
}

/* Subroutine sceKernelDmaSoftRequest - Address 0x00000328 */
s32 sceKernelDmaSoftRequest(s32 dmac, s32 line, s32 burst, s32 last)
{
    vu32 *regs = (vu32 *)(dmac == 0 ? DMAC0_BASE : DMAC1_BASE);

    if (last == 0) {
        if (burst != 0)
            regs[0x20 / 4] = 1 << line;
        else
            regs[0x24 / 4] = 1 << line;
    } else {
        if (burst != 0)
            regs[0x28 / 4] = 1 << line;
        else
            regs[0x2C / 4] = 1 << line;
    }
    pspSync();
    return 0;
}

/* Subroutine sceKernelDmaOpFree - Address 0x00000388 */
s32 sceKernelDmaOpFree(sceKernelDmaOperation *op)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    if (op == NULL) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    }
    if (op->uiFlag & DMA_OP_FREE) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    }
    if (op->uiFlag & DMA_OP_QUEUED) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_QUEUED;
    }
    if (op->uiFlag & DMA_OP_RUNNING) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
    }
    op->pPrev = NULL;
    op->pNext = g_dmacman.freeList;
    op->dmaCh = -1;
    op->HeadLLI = NULL;
    op->uiSrcAddr = 0;
    op->cbfunc = NULL;
    op->uiDestAddr = 0;
    op->uiLLI = 0;
    op->uiControl = 0;
    op->uiConfiguration = 0;
    if (g_dmacman.freeList != NULL)
        g_dmacman.freeList->pPrev = op;
    op->uiFlag = DMA_OP_FREE;
    g_dmacman.freeList = op;
    sceKernelClearEventFlag(g_dmacman.evFlag, ~op->evpat);
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceKernelDmaOpEnQueue - Address 0x00000488 */
int sceKernelDmaOpEnQueue(sceKernelDmaOperation *op)
{
    sceKernelDmaOperation *cur;
    s32 intr;
    s32 err = 0;

    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    if (op->pParent != NULL)
        return SCE_ERROR_KERNEL_DMAC_CHILD_OPERATION;
    intr = sceKernelCpuSuspendIntr();
    cur = op;
    do {
        if (cur->uiFlag & DMA_OP_QUEUED) {
            sceKernelCpuResumeIntr(intr);
            return SCE_ERROR_KERNEL_DMAC_OP_QUEUED;
        }
        if (cur->uiFlag & DMA_OP_FREE) {
            sceKernelCpuResumeIntr(intr);
            return SCE_ERROR_KERNEL_DMAC_OP_FREED;
        }
        if (!(cur->uiFlag & DMA_OP_ASSIGNED)) {
            sceKernelCpuResumeIntr(intr);
            return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
        }
        if (cur->uiFlag & DMA_OP_RUNNING) {
            sceKernelCpuResumeIntr(intr);
            return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
        }
        if (cur->uiFlag & (DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE))
            err = SCE_ERROR_KERNEL_DMAC_OP_USED;
        if (err < 0) {
            sceKernelCpuResumeIntr(intr);
            return err;
        }
        cur = cur->pChild;
    } while (cur != NULL);

    if (g_dmacman.queueHead == NULL)
        g_dmacman.queueHead = op;
    op->pNext = NULL;
    op->pPrev = g_dmacman.queueTail;
    if (g_dmacman.queueTail != NULL)
        g_dmacman.queueTail->pNext = op;
    g_dmacman.queueTail = op;
    op->uiFlag |= DMA_OP_QUEUED;
    dmaOpSchedule();
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceKernelDmaOpDeQueue - Address 0x000005D4 */
int sceKernelDmaOpDeQueue(sceKernelDmaOperation *op)
{
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    if (op == NULL) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    }
    if (op->uiFlag & DMA_OP_FREE) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    }
    if (!(op->uiFlag & DMA_OP_ASSIGNED)) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
    }
    if (op->uiFlag & DMA_OP_RUNNING) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
    }
    if (!(op->uiFlag & DMA_OP_QUEUED)) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_QUEUED;
    }
    if (op->pPrev != NULL)
        op->pPrev->pNext = op->pNext;
    if (op->pNext != NULL)
        op->pNext->pPrev = op->pPrev;
    if (g_dmacman.queueTail == op)
        g_dmacman.queueTail = op->pPrev;
    if (g_dmacman.queueHead == op)
        g_dmacman.queueHead = op->pNext;
    op->pPrev = NULL;
    op->uiFlag &= ~DMA_OP_QUEUED;
    op->pNext = NULL;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceKernelDmaOpAllCancel - Address 0x000006DC */
s32 sceKernelDmaOpAllCancel(void)
{
    sceKernelDmaOperation *op;
    sceKernelDmaOperation *next;
    s32 intr;
    s32 i;

    if (g_dmacman.queueHead == NULL)
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_QUEUED;
    intr = sceKernelCpuSuspendIntr();
    for (i = 0; i < 16; i++) {
        if (g_dmacman.chOp[i] != NULL) {
            sceKernelCpuResumeIntr(intr);
            return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
        }
    }
    op = g_dmacman.queueHead;
    while (op != NULL) {
        next = op->pNext;
        op->pPrev = NULL;
        op->pNext = NULL;
        op = next;
    }
    g_dmacman.queueTail = NULL;
    g_dmacman.queueHead = NULL;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceKernelDmaOpSetCallback - Address 0x00000798 */
int sceKernelDmaOpSetCallback(sceKernelDmaOperation *op, int (*func)(int, int), int cookie)
{
    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    if (op->uiFlag & DMA_OP_FREE)
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    if (!(op->uiFlag & DMA_OP_ASSIGNED))
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
    if (op->uiFlag & DMA_OP_RUNNING)
        return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
    if (op->uiFlag & (DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE))
        return SCE_ERROR_KERNEL_DMAC_OP_USED;
    op->pCookie = (void *)cookie;
    op->cbfunc = (void *)func;
    return 0;
}

/* Subroutine sceKernelDmaOpSetupMemcpy - Address 0x00000808 */
s32 sceKernelDmaOpSetupMemcpy(sceKernelDmaOperation *op, s32 dst, s32 src, s32 size)
{
    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    if (op->uiFlag & DMA_OP_FREE)
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    if (!(op->uiFlag & DMA_OP_ASSIGNED))
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
    if (op->uiFlag & DMA_OP_RUNNING)
        return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
    if (op->uiFlag & (DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE))
        return SCE_ERROR_KERNEL_DMAC_OP_USED;
    if ((u32)size >= 0x1000)
        return SCE_ERROR_KERNEL_DMAC_TOO_MUCH_SIZE;
    op->uiSrcAddr = src;
    op->uiDestAddr = dst;
    op->uiLLI = 0;
    op->uiControl = size | 0x8C4BF000;
    op->uiConfiguration |= 0xC001;
    return 0;
}

/* Subroutine sceKernelDmaOpSetupNormal - Address 0x000008A8 */
s32 sceKernelDmaOpSetupNormal(sceKernelDmaOperation *op, s32 config, u32 dst, u32 src, u32 control)
{
    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    if (op->uiFlag & DMA_OP_FREE)
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    if (!(op->uiFlag & DMA_OP_ASSIGNED))
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
    if (op->uiFlag & DMA_OP_RUNNING)
        return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
    if (op->uiFlag & (DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE))
        return SCE_ERROR_KERNEL_DMAC_OP_USED;
    op->uiSrcAddr = src;
    op->uiDestAddr = dst;
    op->uiLLI = 0;
    op->uiControl = control | 0x80000000;
    op->uiConfiguration |= config | 0xC001;
    return 0;
}

/* Subroutine sceKernelDmaOpSetupLink - Address 0x00000938 */
int sceKernelDmaOpSetupLink(sceKernelDmaOperation *op, int config, u32 *lli)
{
    PL080_LLI *head;
    PL080_LLI *end;
    u32 align;
    u32 flags;

    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    flags = op->uiFlag & (DMA_OP_FREE | DMA_OP_ASSIGNED | DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE | DMA_OP_RUNNING);
    if (flags != DMA_OP_ASSIGNED) {
        if (op->uiFlag & DMA_OP_FREE)
            return SCE_ERROR_KERNEL_DMAC_OP_FREED;
        /* The firmware tests the whole mask here, not only DMA_OP_ASSIGNED. */
        if (flags != 0)
            return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
        if (op->uiFlag & DMA_OP_RUNNING)
            return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
        return SCE_ERROR_KERNEL_DMAC_OP_USED;
    }

    op->uiConfiguration |= config | 0xC001;
    align = (u32)lli & 3;
    if (align == 0) {
        end = KUNCACHED(lli);
        while (end->LLI != 0)
            end = KUNCACHED(end->LLI);
        op->EndLLI = end;
        end->Control |= 0x80000000;
        head = KUNCACHED(lli);
    } else {
        lli = (u32 *)((u32)lli - align);
        head = KCACHED(lli);
    }
    op->HeadLLI = head;
    op->uiSrcAddr = head->SrcAddr;
    op->uiDestAddr = head->DestAddr;
    op->uiLLI = head->LLI;
    op->uiControl = head->Control;
    if (align == 0)
        g_dmacman.ddrFlush(4);
    return 0;
}

/* Subroutine sceKernelDmaOpSync - Address 0x00000A64 */
s32 sceKernelDmaOpSync(sceKernelDmaOperation *op, s32 mode, u32 timeout)
{
    s32 ret;

    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    if (op->uiFlag & DMA_OP_FREE)
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    if (!(op->uiFlag & DMA_OP_ASSIGNED))
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
    if (op->uiFlag & DMA_OP_ABORTED)
        return SCE_ERROR_KERNEL_DMAC_OP_ABORTED;

    switch (mode) {
    case 0:
        if (op->uiFlag & DMA_OP_DONE)
            return 0;
        if (op->uiFlag & DMA_OP_ERROR)
            return SCE_ERROR_KERNEL_DMAC_OP_ERROR;
        if (op->uiFlag & DMA_OP_QUEUED)
            return SCE_ERROR_KERNEL_DMAC_OP_QUEUED;
        if (op->uiFlag & DMA_OP_RUNNING)
            return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
        return SCE_ERROR_KERNEL_DMAC_OP_NOT_QUEUED;
    case 1:
        ret = sceKernelWaitEventFlag(g_dmacman.evFlag, op->evpat, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
            NULL, NULL);
        if (ret == 0)
            return 0;
        return SCE_ERROR_KERNEL_ERROR;
    case 2:
        ret = sceKernelWaitEventFlag(g_dmacman.evFlag, op->evpat, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT,
            NULL, &timeout);
        if (ret == 0)
            return 0;
        if (ret == (s32)SCE_ERROR_KERNEL_WAIT_TIMEOUT) {
            dmaOpAbort(op);
            return SCE_ERROR_KERNEL_DMAC_OP_TIMEOUT;
        }
        return SCE_ERROR_KERNEL_ERROR;
    default:
        return SCE_ERROR_KERNEL_ERROR;
    }
}

/* Subroutine dmaOpAbort - Address 0x00000BCC */
static void dmaOpAbort(sceKernelDmaOperation *op)
{
    u32 ch = op->dmaCh;
    u32 regs = ((ch >> 3) != 0 ? DMAC1_BASE + 0x100 : DMAC0_BASE + 0x100) + (ch & 7) * 0x20;
    u32 base;

    HW(regs + 0x10) &= ~1;
    while (HW(regs + 0x10) & 1)
        ;
    base = (ch >> 3) != 0 ? DMAC1_BASE : DMAC0_BASE;
    g_dmacman.usedMask &= ~(1 << ch);
    op->uiFlag = DMA_OP_ABORTED;
    op->dmaCh = -1;
    g_dmacman.chOp[ch] = NULL;
    HW(base + 8) = 1 << (ch & 7);
    HW(base + 0x10) = 1 << (ch & 7);
}

/* Subroutine sceKernelDmaOpQuit - Address 0x00000C70 */
int sceKernelDmaOpQuit(sceKernelDmaOperation *op)
{
    s32 intr;
    int ret = 0;

    intr = sceKernelCpuSuspendIntr();
    if (op == NULL)
        ret = SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    else if (op->uiFlag & DMA_OP_FREE)
        ret = SCE_ERROR_KERNEL_DMAC_OP_FREED;
    else if (!(op->uiFlag & DMA_OP_ASSIGNED))
        ret = SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
    else if (op->uiFlag & DMA_OP_DONE)
        ret = SCE_ERROR_KERNEL_DMAC_OP_NOT_QUEUED;
    else if (op->uiFlag & DMA_OP_QUEUED)
        ret = SCE_ERROR_KERNEL_DMAC_OP_QUEUED;
    else if (op->uiFlag & DMA_OP_ERROR)
        ret = SCE_ERROR_KERNEL_DMAC_OP_ERROR;
    else if (op->uiFlag & DMA_OP_ABORTED)
        ret = SCE_ERROR_KERNEL_DMAC_OP_ABORTED;
    else if (!(op->uiFlag & DMA_OP_RUNNING))
        ret = SCE_ERROR_KERNEL_ERROR;
    else
        dmaOpAbort(op);
    sceKernelCpuResumeIntrWithSync(intr);
    return ret;
}

/* Subroutine sceKernelDmaOpConcatenate - Address 0x00000D80 */
int sceKernelDmaOpConcatenate(sceKernelDmaOperation *op, void *lli)
{
    PL080_LLI *end;
    PL080_LLI *prevEnd;
    s32 intr;
    u32 flags;
    u32 regs;
    u32 cfg;
    u32 mode;
    int ret;

    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    end = KUNCACHED(lli);
    while (end->LLI != 0)
        end = KUNCACHED(end->LLI);
    end->Control |= 0x80000000;

    intr = sceKernelCpuSuspendIntr();
    flags = op->uiFlag;
    if ((flags & (DMA_OP_FREE | DMA_OP_ASSIGNED | DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE)) != DMA_OP_ASSIGNED) {
        ret = SCE_ERROR_KERNEL_DMAC_OP_USED;
        if (flags & DMA_OP_FREE)
            ret = SCE_ERROR_KERNEL_DMAC_OP_FREED;
        if (!(flags & DMA_OP_ASSIGNED))
            ret = SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
        sceKernelCpuResumeIntr(intr);
        return ret;
    }

    ret = 0;
    if (flags & DMA_OP_RUNNING) {
        regs = (((u32)op->dmaCh >> 3) != 0 ? DMAC1_BASE + 0x100 : DMAC0_BASE + 0x100) + (op->dmaCh & 7) * 0x20;
        /* Halt the channel while its chain is modified. */
        cfg = HW(regs + 0x10);
        HW(regs + 0x10) = cfg | 0x40000;
        if (HW(regs + 8) != 0) {
            prevEnd = op->EndLLI;
            op->EndLLI = end;
            prevEnd->LLI = (u32)lli;
        } else {
            mode = cfg & 0x1003800;
            if (mode == 0x1000000 || mode == 0x1001000 || mode == 0x1003000) {
                ret = SCE_ERROR_KERNEL_DMAC_REQUEST_FAILED;
            } else {
                while (HW(regs + 0x10) & 0x20000)
                    ;
                if ((HW(regs + 0xC) & 0xFFF) == 0) {
                    ret = SCE_ERROR_KERNEL_DMAC_OP_USED;
                } else {
                    HW(regs + 0x10) &= ~1;
                    while (HW(regs + 0x10) & 1)
                        ;
                    HW(regs + 8) = (u32)lli;
                    cfg = HW(regs + 0x10);
                    op->EndLLI = end;
                    HW(regs + 0x10) = cfg | 1;
                }
            }
        }
        HW(regs + 0x10) &= ~0x40000;
    } else if (flags & DMA_OP_QUEUED) {
        prevEnd = op->EndLLI;
        op->EndLLI = end;
        prevEnd->LLI = (u32)lli;
    } else {
        ret = SCE_ERROR_KERNEL_ERROR;
    }
    g_dmacman.ddrFlush(4);
    sceKernelCpuResumeIntrWithSync(intr);
    return ret;
}

/* Subroutine sceKernelDmaOpAssignMultiple - Address 0x00000FC0 */
s32 sceKernelDmaOpAssignMultiple(sceKernelDmaOperation **ops, s32 num)
{
    s32 intr;
    s32 count;
    u32 mask;
    u32 i;

    if ((u32)(num - 2) > 14)
        return SCE_ERROR_KERNEL_DMAC_REQUEST_DENIED;
    mask = ops[0]->uiChMask[0];
    count = num;
    for (i = 0; (s32)i < 16; i++)
        count -= (mask >> i) & 1;
    if (count < 0)
        return SCE_ERROR_KERNEL_DMAC_REQUEST_DENIED;

    /* The last operation is not checked. */
    for (i = 0; i < (u32)(num - 1); i++) {
        if (ops[i] == NULL)
            return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
        if (ops[i]->uiFlag & DMA_OP_FREE)
            return SCE_ERROR_KERNEL_DMAC_OP_FREED;
        if (!(ops[i]->uiFlag & DMA_OP_ASSIGNED))
            return SCE_ERROR_KERNEL_DMAC_OP_NOT_ASSIGNED;
        if (ops[i]->uiFlag & DMA_OP_QUEUED)
            return SCE_ERROR_KERNEL_DMAC_OP_QUEUED;
        if (ops[i]->uiFlag & DMA_OP_RUNNING)
            return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
        if (ops[i]->uiFlag & (DMA_OP_ERROR | DMA_OP_ABORTED | DMA_OP_DONE))
            return SCE_ERROR_KERNEL_DMAC_OP_USED;
    }

    intr = sceKernelCpuSuspendIntr();
    for (i = 0; i < (u32)(num - 1); i++) {
        ops[i]->pChild = ops[i + 1];
        ops[i + 1]->pParent = ops[i];
        ops[i]->pNext = NULL;
        ops[i]->pPrev = NULL;
        ops[i + 1]->uiChMask[0] = ops[0]->uiChMask[0];
    }
    ops[0]->uiChMask[1] = num;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine dmaIntrHandler - Address 0x00001148 */
static s32 dmaIntrHandler(s32 intrNum __attribute__((unused)), void *arg)
{
    sceKernelDmaOperation *op;
    PL080_LLI *head;
    s32 dmac = (s32)arg;
    s32 intr;
    s32 pending;
    s32 status;
    u32 tcStatus;
    u32 errStatus;
    u32 bits;
    u32 regs;
    u32 x;
    s32 i;
    s32 ch;

    intr = sceKernelCpuSuspendIntr();
    tcStatus = HW((dmac != 0 ? DMAC1_BASE : DMAC0_BASE) + 4);
    errStatus = HW((dmac != 0 ? DMAC1_BASE : DMAC0_BASE) + 0xC);
    bits = 0;
    pending = (errStatus | tcStatus) & 0xFF;

    for (i = 0; ; i++) {
        if (!(pending & (1 << i))) {
            if (pending < (1 << i))
                break;
            continue;
        }
        ch = dmac * 8 + i;
        op = g_dmacman.chOp[ch];
        if (op == NULL) {
            if (!(g_dmacman.excludeMask & (1 << ch)))
                Kprintf("Fatal error: Stray interrupt occurred\n");
            continue;
        }

        regs = (dmac != 0 ? DMAC1_BASE + 0x100 : DMAC0_BASE + 0x100) + i * 0x20;
        op->uiSrcAddr = HW(regs);
        op->uiDestAddr = HW(regs + 4);
        op->uiLLI = HW(regs + 8);
        op->uiControl = HW(regs + 0xC);
        op->uiConfiguration = HW(regs + 0x10);

        if (tcStatus & (1 << i)) {
            if (HW(regs + 8) == 0 && !(HW(regs + 0x10) & 1)) {
                g_dmacman.usedMask &= ~(1 << ch);
                bits |= op->evpat;
                op->uiFlag = (op->uiFlag | DMA_OP_DONE) & ~DMA_OP_RUNNING;
                op->dmaCh = -1;
                g_dmacman.chOp[ch] = NULL;
            }
            HW((dmac != 0 ? DMAC1_BASE : DMAC0_BASE) + 8) = 1 << i;
            status = 0;
        } else {
            if (HW(regs + 8) != 0 && (HW(regs + 0x10) & 1))
                dmaOpAbort(op);
            g_dmacman.usedMask &= ~(1 << ch);
            bits |= op->evpat;
            op->uiFlag = (op->uiFlag | DMA_OP_DONE) & ~DMA_OP_RUNNING;
            op->dmaCh = -1;
            g_dmacman.chOp[ch] = NULL;
            HW((dmac != 0 ? DMAC1_BASE : DMAC0_BASE) + 0x10) = 1 << i;
            status = -1;
        }

        if (op->cbfunc != NULL && op->cbfunc(op, status, ch, op->pCookie) == 1) {
            /* The callback asks to run the operation again. */
            head = op->HeadLLI;
            if (head != NULL) {
                op->uiLLI = head->LLI;
                op->uiSrcAddr = head->SrcAddr;
                op->uiDestAddr = head->DestAddr;
                op->uiControl = head->Control;
            }
            if (g_dmacman.queueHead == NULL)
                g_dmacman.queueHead = op;
            op->pNext = NULL;
            op->pPrev = g_dmacman.queueTail;
            if (g_dmacman.queueTail != NULL)
                g_dmacman.queueTail->pNext = op;
            g_dmacman.queueTail = op;
            op->uiFlag |= DMA_OP_QUEUED;
        }
    }

    sceKernelSetEventFlag(g_dmacman.evFlag, bits);
    if (g_dmacman.queueHead == NULL)
        dmaOpSchedule();
    x = g_dmacman.excludeMask | g_dmacman.usedMask;
    if (!(x & 0xFF))
        dmacClkDisable(0);
    if (!(x & 0xFF00))
        dmacClkDisable(1);
    sceKernelCpuResumeIntr(intr);
    return -1;
}

/* Subroutine dmaOpSchedule - Address 0x000014F4 */
static s32 dmaOpSchedule(void)
{
    sceKernelDmaOperation *op;
    sceKernelDmaOperation *cur;
    sceKernelDmaOperation *next;
    sceKernelDmaOperation *prev;
    u32 busy;
    u32 freeMask;
    u32 regs;
    s32 count;
    s32 ch;
    s32 i;

    busy = g_dmacman.excludeMask | g_dmacman.usedMask;
    op = g_dmacman.queueHead;
    while (op != NULL && (busy ^ 0xFFFF) != 0) {
        if (op->pChild != NULL && op->pParent == NULL) {
            freeMask = op->uiChMask[0] & ~busy;
            count = op->uiChMask[1];
            for (i = 0; i < 16; i++)
                count -= (freeMask >> i) & 1;
            if (count < 0) {
                /* Move the next operation in front of this one and try it instead. */
                next = op->pNext;
                if (next == NULL)
                    break;
                prev = op->pPrev;
                cur = next->pNext;
                next->pPrev = prev;
                op->pPrev = next;
                prev = next->pPrev;
                op->pNext = cur;
                if (prev != NULL)
                    prev->pNext = next;
                else
                    g_dmacman.queueHead = next;
                if (next->pNext != NULL)
                    op->pNext->pPrev = op;
                else
                    g_dmacman.queueTail = op;
                next->pNext = op;
                op = next;
                continue;
            }
            /* Give the free channels to the operations of the chain, in order. */
            cur = op;
            ch = 0;
            do {
                if (freeMask & (1 << ch)) {
                    g_dmacman.chOp[ch] = cur;
                    busy |= 1 << ch;
                    cur->dmaCh = ch;
                    cur = cur->pChild;
                }
                ch++;
            } while (cur != NULL);
        }

        cur = op;
        do {
            ch = cur->dmaCh;
            if (ch < 0) {
                ch = pspClz(dmacBitrev(cur->uiChMask[0] & ~busy));
                if (ch >= 16)
                    break;
                g_dmacman.chOp[ch] = cur;
                busy |= 1 << ch;
                cur->dmaCh = ch;
            }
            dmacClkEnableInline((u32)ch >> 3);
            regs = (((u32)ch >> 3) != 0 ? DMAC1_BASE + 0x100 : DMAC0_BASE + 0x100) + (ch & 7) * 0x20;
            HW(regs) = cur->uiSrcAddr;
            HW(regs + 4) = cur->uiDestAddr;
            HW(regs + 8) = cur->uiLLI;
            HW(regs + 0xC) = cur->uiControl;
            cur->uiFlag |= DMA_OP_RUNNING;
            HW(regs + 0x10) = cur->uiConfiguration;
            if (cur->pParent == NULL) {
                cur->uiFlag &= ~DMA_OP_QUEUED;
                if (g_dmacman.queueTail == cur)
                    g_dmacman.queueTail = cur->pPrev;
                if (g_dmacman.queueHead == cur)
                    g_dmacman.queueHead = cur->pNext;
                prev = cur->pPrev;
                if (prev != NULL) {
                    cur->pPrev = NULL;
                    prev->pNext = cur->pNext;
                }
                /* pPrev was cleared above: the next operation gets a NULL pPrev. */
                next = cur->pNext;
                if (next != NULL) {
                    prev = cur->pPrev;
                    cur->pNext = NULL;
                    next->pPrev = prev;
                }
            }
            cur = cur->pChild;
        } while (cur != NULL);
        op = op->pNext;
    }
    g_dmacman.usedMask = busy & ~g_dmacman.excludeMask;
    return 0;
}

/* Subroutine sceKernelDmaChExclude - Address 0x00001804 */
s32 sceKernelDmaChExclude(u32 ch, s32 exclude)
{
    s32 intr;
    u32 bit = 1 << ch;

    if (ch >= 16)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    intr = sceKernelCpuSuspendIntr();
    if (g_dmacman.reserveMask & bit) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_CHANNEL_RESERVED;
    }
    if (!exclude) {
        g_dmacman.excludeMask &= ~bit;
    } else {
        g_dmacman.excludeMask |= bit;
        dmacClkEnable(ch >> 3);
    }
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceKernelDmaChReserve - Address 0x000018CC */
s32 sceKernelDmaChReserve(u32 ch, s32 reserve)
{
    s32 intr;
    u32 bit;

    intr = sceKernelCpuSuspendIntr();
    bit = 1 << ch;
    if (g_dmacman.excludeMask & bit) {
        sceKernelCpuResumeIntr(intr);
        return SCE_ERROR_KERNEL_DMAC_CHANNEL_EXCLUDED;
    }
    if (reserve >= 0)
        g_dmacman.reserveMask |= bit;
    else
        g_dmacman.reserveMask &= ~bit;
    sceKernelCpuResumeIntr(intr);
    return 0;
}

/* Subroutine sceKernelDmaOpAlloc - Address 0x00001964 */
sceKernelDmaOperation *sceKernelDmaOpAlloc(void)
{
    sceKernelDmaOperation *op;
    s32 intr;

    intr = sceKernelCpuSuspendIntr();
    op = g_dmacman.freeList;
    if (op == NULL || !(op->uiFlag & DMA_OP_FREE)) {
        sceKernelCpuResumeIntr(intr);
        return NULL;
    }
    op->uiFlag = 0;
    g_dmacman.freeList = op->pNext;
    op->uiChMask[0] = 0xFFFF;
    op->cbfunc = NULL;
    op->dmaCh = -1;
    op->pChild = NULL;
    op->pParent = NULL;
    sceKernelCpuResumeIntr(intr);
    return op;
}

/* Subroutine sceKernelDmaOpAssign - Address 0x000019E8 */
int sceKernelDmaOpAssign(sceKernelDmaOperation *op, int mask0, int mask1, int config,
    int unused __attribute__((unused)))
{
    if (op == NULL)
        return SCE_ERROR_KERNEL_DMAC_INVALID_ARGUMENT;
    if (op->uiFlag & DMA_OP_FREE)
        return SCE_ERROR_KERNEL_DMAC_OP_FREED;
    if (op->uiFlag & DMA_OP_QUEUED)
        return SCE_ERROR_KERNEL_DMAC_OP_QUEUED;
    if (op->uiFlag & DMA_OP_RUNNING)
        return SCE_ERROR_KERNEL_DMAC_OP_RUNNING;
    op->uiConfiguration = config;
    op->uiChMask[0] = (mask0 & 0xFF) | ((mask1 & 0xFF) << 8);
    op->uiFlag = DMA_OP_ASSIGNED;
    return 0;
}

/* Subroutine sceKernelDmaOpLLIConcatenate - Address 0x00001A60 */
s32 sceKernelDmaOpLLIConcatenate(sceKernelDmaOperation *op, PL080_LLI *lli)
{
    PL080_LLI *end;

    op->EndLLI->LLI = (u32)lli;
    g_dmacman.ddrFlush(4);
    end = KUNCACHED(lli);
    while (end->LLI != 0)
        end = KUNCACHED(end->LLI);
    op->EndLLI = end;
    return 0;
}

/* Subroutine sceKernelDmaOnDebugMode - Address 0x00001ADC */
s32 sceKernelDmaOnDebugMode(void)
{
    return 0;
}

/* Subroutine dmaSuspendHandler - Address 0x00001AE4 */
static s32 dmaSuspendHandler(s32 unk __attribute__((unused)), void *param __attribute__((unused)))
{
    s32 i;

    for (i = 0; i < 16; i++) {
        if (g_dmacman.chOp[i] != NULL)
            dmaOpAbort(g_dmacman.chOp[i]);
    }
    g_dmacman.usedMask = 0;
    sceKernelDmaOpAllCancel();
    for (i = 0; i < 2; i++)
        sceKernelDisableIntr(22 + i);
    return 0;
}

/* Subroutine dmaResumeHandler - Address 0x00001B74 */
static s32 dmaResumeHandler(s32 unk __attribute__((unused)), void *param __attribute__((unused)))
{
    s32 i;

    if (g_dmacman.excludeMask & 0xFF00)
        dmacClkEnable(1);
    if (g_dmacman.excludeMask & 0xFF)
        dmacClkEnable(0);
    for (i = 0; i < 2; i++)
        sceKernelEnableIntr(22 + i);
    return 0;
}

/* Subroutine dmaDummyDdrFlush - Address 0x00001BF4 */
static s32 dmaDummyDdrFlush(s32 arg __attribute__((unused)))
{
    s32 ra;

    pspSync();
    /* Uncached read of the caller's code. */
    ra = pspGetRa();
    HW(ra | (((ra >> 31) + 2) << 29));
    return 0;
}

/* Subroutine dmacClkEnable - Address 0x00001C14 */
static void dmacClkEnable(s32 dmac)
{
    dmacClkEnableInline(dmac);
}
