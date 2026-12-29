/* Copyright (C) The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * uofw/src/kd/lfatfs/lfatfs.c
 *
 * sceLFatFs_Driver - FAT filesystem driver for the internal NAND flash.
 *
 * This module layers a FAT12/FAT16 filesystem ("flashfat") on top of a logical
 * block-translation device ("lflash") that maps logical sectors onto the raw
 * NAND pages via a Logical Page Table (LPT) stored in the flash itself. The two
 * IoFileMgr device drivers it registers are:
 *   - "lflash"   : block device, 512-byte sectors (sceNand-backed, LPT remapping)
 *   - "flashfat" : FAT filesystem mounted on the lflash partitions
 * The VSH/kernel assign "flash0:".."flash3:" and "flashfat0:".."flashfat5:" onto
 * the "lflash0:0,N" partitions.
 *
 * Reversed from the retail 6.60 lfatfs.prx; offsets in comments ("// 0xNNNN")
 * refer to addresses in that image's .text.
 */

#include <common_imp.h>
#include <interruptman.h>
#include <iofilemgr_kernel.h>
#include <lowio_nand.h>
#include <lowio_sysreg.h>
#include <sysmem_kdebug.h>
#include <sysmem_sysclib.h>
#include <threadman_kernel.h>

SCE_MODULE_INFO("sceLFatFs_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                | SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 0x14);
SCE_SDK_VERSION(SDK_VERSION);
SCE_MODULE_START_THREAD_PARAMETER(3, 0x20, 0x10000, 0);

SCE_MODULE_BOOTSTART("lfatfsInit");
SCE_MODULE_STOP("lfatfsEnd");
SCE_MODULE_REBOOT_BEFORE("lfatfsRebootBefore");
SCE_MODULE_REBOOT_PHASE("lfatfsRebootPhase");

/*
 * ---------------------------------------------------------------------------
 * Imports not declared by uofw headers yet (resolved from exports.exp / NID).
 * ---------------------------------------------------------------------------
 */
/* IoFileMgrForKernel */
extern int sceIoAddDrv(SceIoDeviceTable *drv);
extern int sceIoDelDrv(const char *drvName);
/* KDebugForKernel */
extern int sceKernelIsToolMode(void);
/* sceSuspendForKernel */
extern int sceKernelPowerLockForUser(int lockType);
extern int sceKernelPowerUnlockForUser(int lockType);
/* ThreadManForKernel (not declared by a uofw header yet) */
extern int sceKernelCheckThreadKernelStack(void);

/*
 * ---------------------------------------------------------------------------
 * Forward declarations
 * ---------------------------------------------------------------------------
 */
/* flashfat (FAT filesystem) device operations */
static int   lfatfsDrvInit(SceIoDeviceEntry *dev);
static int   lfatfsDrvExit(SceIoDeviceEntry *dev);
static int   lfatfsDrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode);
static int   lfatfsDrvClose(SceIoIob *iob);
static SceSSize lfatfsDrvRead(SceIoIob *iob, void *data, SceSize size);
static SceSSize lfatfsDrvWrite(SceIoIob *iob, const void *data, SceSize size);
static SceOff lfatfsDrvLseek(SceIoIob *iob, SceOff offset, int whence);
static int   lfatfsDrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);
static int   lfatfsDrvRemove(SceIoIob *iob, char *path);
static int   lfatfsDrvMkdir(SceIoIob *iob, char *path, SceMode mode);
static int   lfatfsDrvRmdir(SceIoIob *iob, char *path);
static int   lfatfsDrvDopen(SceIoIob *iob, char *path);
static int   lfatfsDrvDclose(SceIoIob *iob);
static int   lfatfsDrvDread(SceIoIob *iob, SceIoDirent *dir);
static int   lfatfsDrvGetstat(SceIoIob *iob, char *path, SceIoStat *stat);
static int   lfatfsDrvChstat(SceIoIob *iob, char *path, SceIoStat *stat, u32 bits);
static int   lfatfsDrvRename(SceIoIob *iob, const char *oldName, const char *newName);
static int   lfatfsDrvChdir(SceIoIob *iob, char *path);
static int   lfatfsDrvMount(SceIoIob *iob, const char *blockDev, const char *fs, int mode, void *unk1, int unk2);
static int   lfatfsDrvUmount(SceIoIob *iob, char *blockDev);
static int   lfatfsDrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);
static int   lfatfsDrvCancel(SceIoIob *iob);

/*
 * Per-open handle for the lflash block device (retail, 0x20 bytes). Sixteen of
 * these live in a table inside LflashDev; lflashDrvOpen hands one to IoFileMgr
 * through SceIoIob::i_private, and lflashFindScramble walks the table to recover
 * the NAND scramble keys for a logical page. baseSector/sectorCount describe the
 * partition the handle maps.
 */
typedef struct {
    u32 unk00;              /* +0x00 : non-zero while the handle is bound to a partition */
    u32 unk04;              /* +0x04 : partition id, reported verbatim by ioctl 0x3d001 */
    u32 baseSector;         /* +0x08 : first logical sector of the partition */
    u32 sectorCount;        /* +0x0c : mapped region size, in 512-byte sectors */
    u32 unk10;              /* +0x10 */
    u32 unk14;              /* +0x14 */
    u32 scramble0;          /* +0x18 : scramble key for the [base, base+ppb) range */
    u32 scramble1;          /* +0x1c : scramble key for the [base, base+count) range */
} LflashHandle;

/*
 * Free-block list node (retail, allocated from LflashDev::nodePool). Each zone
 * keeps a doubly-linked list of erased blocks ready for allocation.
 */
typedef struct LflashFreeNode {
    struct LflashFreeNode *next;    /* +0x00 */
    struct LflashFreeNode *prev;    /* +0x04 */
    u16 block;                      /* +0x08 : physical block number */
} LflashFreeNode;

/*
 * Per-zone block-translation state (retail, 0x1c bytes; the array lives at
 * LflashDev+0x34). The NAND is split into a few zones, each mapping a contiguous
 * logical-block range onto a contiguous physical-block range through its own
 * Logical Page Table, with a free list of spare blocks for copy-on-write updates.
 */
typedef struct {
    u32 unk00;              /* +0x00 */
    u16 baseLogical;        /* +0x04 : first logical block of the zone */
    u16 physBlockStart;     /* +0x06 : first physical block of the zone */
    u16 endLogical;         /* +0x08 : one past the last logical block */
    u16 physBlockEnd;       /* +0x0a : one past the last physical block */
    u16 *lpt;               /* +0x0c : Logical Page Table (logical block -> physical) */
    u32 freeCount;          /* +0x10 : number of blocks on the free list */
    LflashFreeNode *freeHead;   /* +0x14 */
    LflashFreeNode *freeTail;   /* +0x18 */
} LflashZone;

/*
 * State of the "lflash" raw block device (retail .data+0x448). Geometry and the
 * access semaphore are filled in by lflashDrvInit; the zone table, buffers and
 * the free-node pool are set up when a partition is mounted. Offsets in the
 * comments are the retail struct offsets.
 */
typedef struct {
    u32 unk00;              /* +0x00 : device flags (bit0 ready, bit1 I/O error, bit3 invalid) */
    u16 cacheLogical;       /* +0x04 : logical block held in the write-back cache */
    u16 cachePhysical;      /* +0x06 : physical block backing the cache (0xffff = empty) */
    u32 unk08;              /* +0x08 */
    void *dataBuf;          /* +0x0c : block-sized data buffer for WriteBlockWithVerify */
    void *spareBuf;         /* +0x10 : per-block spare buffer for WriteBlockWithVerify */
    u32 unk14;              /* +0x14 */
    u32 unk18;              /* +0x18 */
    u32 pageSize;           /* +0x1c : NAND page size in bytes */
    u32 pageShift;          /* +0x20 : log2(pageSize) = 31 - clz(pageSize) */
    u32 pagesPerBlock;      /* +0x24 : NAND pages per block */
    u32 blockSize;          /* +0x28 : pageSize * pagesPerBlock */
    u32 unk2c;              /* +0x2c : total logical pages (geomRow[1] * pagesPerBlock) */
    u32 unk30;              /* +0x30 : geomRow[5] * pagesPerBlock */
    LflashZone *zones;      /* +0x34 : per-zone translation table */
    u32 geomIndex;          /* +0x38 : selected g_flashGeometry row */
    const u32 *geomRow;     /* +0x3c : &g_flashGeometry[geomIndex][0] */
    u32 dirty;              /* +0x40 */
    u8  reserved44[0x10];   /* +0x44..0x53 */
    u32 unk54;              /* +0x54 */
    SceUID nodePool;        /* +0x58 : fixed-pool (Fpl) for LflashFreeNode */
    u8  reserved5c[0x04];   /* +0x5c..0x5f */
    LflashHandle handles[16];   /* +0x60..0x25f : per-open handle / scramble table */
    u32 openCount;          /* +0x260 */
    SceUID sema;            /* +0x264 : "SceLFlash" access semaphore */
} LflashDev;

/*
 * Device-info structure returned by lflashDrvIoctl command 0x3d001. 68 bytes;
 * only the geometry words are filled, the rest is zeroed. Retail stores the
 * handle and device-geometry fields at the offsets named below.
 */
#define LFLASH_IOCTL_GET_INFO 0x3d001
typedef struct {
    u8  reserved00[0x10];   /* +0x00..0x0f */
    u32 unk10;              /* +0x10 : handle +0x04 */
    u32 sectorCount;        /* +0x14 : mapped region size, in 512-byte sectors */
    u32 pageSize;           /* +0x18 : NAND page size in bytes */
    u32 pageShift;          /* +0x1c : log2(pageSize) */
    u8  reserved20[0x24];   /* +0x20..0x43 */
} LflashDevInfo;

/* lflash (logical block device) operations */
static int   lflashDrvInit(SceIoDeviceEntry *dev);
static int   lflashDrvExit(SceIoDeviceEntry *dev);
static int   lflashDrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode);
static int   lflashDrvClose(SceIoIob *iob);
static SceSSize lflashDrvRead(SceIoIob *iob, void *data, SceSize size);
static SceSSize lflashDrvWrite(SceIoIob *iob, const void *data, SceSize size);
static SceOff lflashDrvLseek(SceIoIob *iob, SceOff offset, int whence);
static int   lflashDrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);
static int   lflashDrvRemove(SceIoIob *iob, char *path);
static int   lflashDrvMkdir(SceIoIob *iob, char *path, SceMode mode);
static int   lflashDrvRmdir(SceIoIob *iob, char *path);
static int   lflashDrvDopen(SceIoIob *iob, char *path);
static int   lflashDrvDclose(SceIoIob *iob);
static int   lflashDrvDread(SceIoIob *iob, SceIoDirent *dir);
static int   lflashDrvGetstat(SceIoIob *iob, char *path, SceIoStat *stat);
static int   lflashDrvChstat(SceIoIob *iob, char *path, SceIoStat *stat, u32 bits);
static int   lflashDrvRename(SceIoIob *iob, const char *oldName, const char *newName);
static int   lflashDrvChdir(SceIoIob *iob, char *path);
static int   lflashDrvMount(SceIoIob *iob, const char *blockDev, const char *fs, int mode, void *unk1, int unk2);
static int   lflashDrvUmount(SceIoIob *iob, char *blockDev);
static int   lflashDrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);
static int   lflashDrvCancel(SceIoIob *iob);

/* Internal helpers (see NOTES-lfatfs.md for the retail address map). */
static int   lfatfsInitFs(int argc, char **argv);        /* 0x05ec */
static int   lfatfsRegisterLflash(int bootArg);          /* 0x8f98 */
static int   lfatfsUnregisterLflash(void);               /* 0x8fd4 */
static int   lfatfsFlush(void);                           /* 0x8f48 */
static int   lfatfsGetUnk(void);                          /* 0x8f8c */
static int   lfatfsCloseAll(void);                        /* 0x0558 */
static int   lfatfsStartAssignThread(int bootArg);       /* 0x2948 */
static s32   lfatfsAssignThread(SceSize args, void *argp);/* 0x355c */
static int   lfatfsPermCheck(void);                       /* 0x8f08 */
static int   lflashProbeModel(u32 dipswHigh, u32 dipswLow);           /* 0xab48 */
static int   lflashResolveModel(u32 bootType, int totalBlocks,
                                u32 dipswHigh, u32 dipswLow);         /* 0xa6f4 */
static int   lflashInitGeometry(LflashDev *dev);                      /* 0x9ca0 */
static int   lflashIobPermCheck(SceIoIob *iob);                       /* 0x7b7c */
static int   lflashEnableWriteProtect(void);                         /* 0x93ac */
static int   lflashDisableWriteProtect(void);                        /* 0x942c */
/* lflash NAND block-translation core (read/flush closure). */
static int   lflashMapSector(SceIoIob *iob, u32 *sector);            /* 0xa21c */
static u16   lflashLptLookup(LflashDev *dev, u32 logical);           /* 0x7c50 */
static u32   lflashFindScramble(LflashDev *dev, u32 logical);        /* 0x933c */
static int   lflashLptStore(LflashZone *zone, u32 logical, u16 value);        /* 0xa2c8 */
static int   lflashFreeListPop(LflashDev *dev, LflashZone *zone);             /* 0xa31c */
static int   lflashFreeListPush(LflashDev *dev, LflashZone *zone, u16 block); /* 0x94ac */
static int   lflashWriteBlock(LflashDev *dev, u32 physBlock, u32 logicalBlock);/* 0xa520 */
static int   lflashEraseBlock(LflashDev *dev, LflashZone *zone, u32 block);   /* 0x7cb4 */
static int   lflashFlush(LflashDev *dev);                            /* 0x9554 */
static int   lflashReadPages(LflashDev *dev, u32 logical, void *buf);/* 0x9010 */
/* lflash cached write path (write closure). */
static u16   lflashGetBE16(const u8 *p);                             /* 0x7c2c */
static int   lflashCacheFill(LflashDev *dev, u32 physBlock, u32 scramble);        /* 0xa450 */
static void  lflashCacheStore(LflashDev *dev, u32 pageInBlock, const void *data); /* 0x7f68 */
static int   lflashCacheWritePage(LflashDev *dev, u32 sector, const void *data);  /* 0x971c */
static int   lflashSync(LflashDev *dev);                            /* 0x9dfc */
int          lfatfsAuthorize(void);                       /* 0xacec / export BED8D616 */

/*
 * ---------------------------------------------------------------------------
 * Device driver tables
 * ---------------------------------------------------------------------------
 */
/* flashfat FAT filesystem driver, retail funcs @0xb6f4 */
static SceIoDeviceFunction g_flashfatDrvFuncs = {
    lfatfsDrvInit, lfatfsDrvExit, lfatfsDrvOpen, lfatfsDrvClose,
    lfatfsDrvRead, lfatfsDrvWrite, lfatfsDrvLseek, lfatfsDrvIoctl,
    lfatfsDrvRemove, lfatfsDrvMkdir, lfatfsDrvRmdir, lfatfsDrvDopen,
    lfatfsDrvDclose, lfatfsDrvDread, lfatfsDrvGetstat, lfatfsDrvChstat,
    lfatfsDrvRename, lfatfsDrvChdir, lfatfsDrvMount, lfatfsDrvUmount,
    lfatfsDrvDevctl, lfatfsDrvCancel
};
/* retail drv @0xb74c: devtype 0x001e0010, dt_size 1, "FAT over Flash" */
static SceIoDeviceTable g_flashfatDrv = {
    "flashfat", 0x001e0010, 1, "FAT over Flash", &g_flashfatDrvFuncs
};

/* lflash logical block driver, retail funcs @data+0x29c */
static SceIoDeviceFunction g_lflashDrvFuncs = {
    lflashDrvInit, lflashDrvExit, lflashDrvOpen, lflashDrvClose,
    lflashDrvRead, lflashDrvWrite, lflashDrvLseek, lflashDrvIoctl,
    lflashDrvRemove, lflashDrvMkdir, lflashDrvRmdir, lflashDrvDopen,
    lflashDrvDclose, lflashDrvDread, lflashDrvGetstat, lflashDrvChstat,
    lflashDrvRename, lflashDrvChdir, lflashDrvMount, lflashDrvUmount,
    lflashDrvDevctl, lflashDrvCancel
};
/* retail drv @0xb760: devtype 4 (block), sector size 0x200 */
static SceIoDeviceTable g_lflashDrv = {
    "lflash", 4, 0x200, NULL, &g_lflashDrvFuncs
};

/*
 * ---------------------------------------------------------------------------
 * Static data (verified byte-for-byte against retail .data).
 * ---------------------------------------------------------------------------
 */
/* Default argv passed to lfatfsInitFs() by module_start (retail rodata @0xb568). */
static const char *const g_defaultArgv[4] = { "fatfs", "-unit=16", "-node=4", "-buf=4" };

/*
 * FAT 8.3 short-name character map, indexed by (ch - 0x20) over 0x20..0xFF.
 * 0x00 = character illegal in a short name (replaced by '_' / forces LFN),
 * 0x01 = character illegal in 8.3 but legal in a long name,
 * 0x02 = space/dot separator, otherwise the up-cased code point. Retail .data+0x70.
 */
static const u8 g_shortNameMap[256] __attribute__((unused)) = {
    /* 0x20 */ 0x02,0x21,0x00,0x23,0x24,0x25,0x26,0x27,0x28,0x29,0x00,0x01,0x01,0x2d,0x02,0x00,
    /* 0x30 */ 0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x00,0x01,0x00,0x01,0x00,0x00,
    /* 0x40 */ 0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x4f,
    /* 0x50 */ 0x50,0x51,0x52,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x01,0x00,0x01,0x5e,0x5f,
    /* 0x60 */ 0x60,0x41,0x42,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x4f,
    /* 0x70 */ 0x50,0x51,0x52,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x7b,0x00,0x7d,0x7e,0x00,
    /* 0x80 */ 0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
    /* 0x90 */ 0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,
    /* 0xa0 */ 0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,
    /* 0xb0 */ 0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xbb,0xbc,0xbd,0xbe,0xbf,
    /* 0xc0 */ 0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xcb,0xcc,0xcd,0xce,0xcf,
    /* 0xd0 */ 0xd0,0xd1,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,
    /* 0xe0 */ 0xe0,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef,
    /* 0xf0 */ 0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff,
    /* guard (indices 0x100..0x11F reachable via up-cased DBCS) */
    0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,
    0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,0x3f,
};

/* Identity map over 0x20..0xFF (long-name character table). Retail .data+0x170. */
static const u8 g_longNameMap[224] __attribute__((unused)) = {
    0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f,
    0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,
    0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x4f,
    0x50,0x51,0x52,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x5b,0x5c,0x5d,0x5e,0x5f,
    0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,
    0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x7b,0x7c,0x7d,0x7e,0x7f,
    0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
    0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,
    0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,
    0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xbb,0xbc,0xbd,0xbe,0xbf,
    0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xcb,0xcc,0xcd,0xce,0xcf,
    0xd0,0xd1,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,
    0xe0,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef,
    0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff,
};

/*
 * Flash geometry presets, selected by NAND size. Each row describes one layout.
 * Retail .data+0x254. Field meanings decoded in cluster 2.
 */
static const u32 g_flashGeometry[3][6] = {
    { 0x0800, 0x07c0, 0x04, 0x01f0, 0x01e0, 0x0780 },
    { 0x1000, 0x0fc0, 0x08, 0x01f8, 0x01e0, 0x0f00 },
    { 0x1000, 0x0f80, 0x08, 0x01f0, 0x01e0, 0x0f00 },
};

/* 16-byte MD5 key used for LPT integrity (retail .data+0x2f4). */
static const u8 g_lptKey[16] __attribute__((unused)) = {
    0xfe,0xf0,0x52,0x21,0xfe,0x8a,0x69,0x22,0x1c,0xd9,0x56,0x47,0x7a,0xeb,0x7c,0xca
};

/*
 * ---------------------------------------------------------------------------
 * Globals (runtime state).
 * ---------------------------------------------------------------------------
 */
static SceUID g_vpl = -1;              /* data+0x00 : buffer VPL */
static SceUID g_mutex = -1;            /* data+0x04 : driver mutex */
static SceUID g_assignThreadId = -1;   /* data+0x250 : "SceLfatfsAssign" thread */

/* Boot argument captured by lfatfsRegisterLflash (retail .data+0x440). */
static int g_bootArg;

/* State of the "lflash" raw block device (retail .data+0x448). */
static LflashDev g_lflashDev;

/*
 * ---------------------------------------------------------------------------
 * Module lifecycle
 * ---------------------------------------------------------------------------
 */

/* module_start / 0x09ec */
int lfatfsInit(SceSize argc, const void *argp)
{
    const char *argv[4];
    int bootArg;

    memcpy(argv, g_defaultArgv, sizeof(argv));

    /* On a retail (non-tool) console the module must authorize first. */
    if (sceKernelIsToolMode() == 0) {
        if (lfatfsAuthorize() != 0)
            return 1;
    }

    bootArg = (argc == 4) ? *(const int *)argp : 13;

    if (lfatfsRegisterLflash(bootArg) < 0)
        return 1;

    if (lfatfsInitFs(2, (char **)argv) < 0) {
        lfatfsUnregisterLflash();
        return 1;
    }

    sceIoDelDrv("flashfat");
    if (sceIoAddDrv(&g_flashfatDrv) < 0) {
        int intr = sceKernelCpuSuspendIntr();
        sceKernelDeleteVpl(g_vpl);
        sceKernelCpuResumeIntr(intr);
        sceKernelDeleteMutex(g_mutex);
        return 1;
    }

    return lfatfsStartAssignThread(argc);
}

/* module_stop / sceLfatfsStop / 0x0c88 */
int lfatfsEnd(SceSize argc, const void *argp)
{
    (void)argc;
    (void)argp;
    return 0;
}

/* sceLfatfsStop (NID 0x8F0560E0) is the same entry as module_stop @0x0c88. */
int sceLfatfsStop(SceSize argc, const void *argp) __attribute__((alias("lfatfsEnd")));

/* VAR export (NID 0xE63DDEB5), retail .data value 0. */
int sceLFatFs_driver_E63DDEB5 = 0;

/* module_reboot_before / 0x0b0c */
int lfatfsRebootBefore(void *arg, s32 arg1, s32 arg2, s32 arg3)
{
    int unk;
    (void)arg1;
    (void)arg2;
    (void)arg3;

    lfatfsCloseAll();
    sceIoUnassign("flash0:");
    sceIoUnassign("flash1:");
    sceIoUnassign("flash2:");
    sceIoUnassign("flash3:");
    lfatfsFlush();
    /* 0x839c: tear down lflash layer. */
    lflashDrvExit(NULL);
    unk = lfatfsGetUnk();

    /* Preserve state across the reboot into the reboot argument block, when the
       caller provided a slot for it (arg->+0x2c != 0). */
    {
        int *a = (int *)arg;
        int *slot = (int *)a[11]; /* arg+0x2c */
        int *src = (int *)unk;
        if (slot != NULL && src != NULL) {
            slot[63] = (int)src;        /* +0xfc */
            slot[62] = src[4];          /* +0xf8 <- src+0x10 */
            slot[64] = src[2];          /* +0x100 <- src+0x08 */
            slot[65] = src[14];         /* +0x104 <- src+0x38 */
        }
    }
    return 0;
}

/* module_reboot_phase / 0x0ba4 */
int lfatfsRebootPhase(int phase, void *arg2, int arg3, int arg4)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    if (phase == 1) {
        sceKernelUnlockMutex(g_mutex, 1);
        sceKernelPowerUnlockForUser(0);
    } else if (phase == 2) {
        sceKernelPowerLockForUser(0);
        if (sceKernelLockMutex(g_mutex, 1, 0) == 0)
            lfatfsCloseAll();
        else
            sceKernelPowerUnlockForUser(0);
    }
    return 0;
}

/* sceLfatfsWaitReady / 0x0c4c */
int sceLfatfsWaitReady(void)
{
    if (g_assignThreadId >= 0)
        return sceKernelWaitThreadEnd(g_assignThreadId, NULL);
    return 0;
}

/* sceLFatFs_driver_F1FBA85F / 0x8ffc */
int sceLFatFs_driver_F1FBA85F(void)
{
    return 0;
}

/* sceLFatFs_driver_F28896C0 / 0x9004 : report module version (6.60). */
int sceLFatFs_driver_F28896C0(void)
{
    return 0x06060010;
}

/*
 * ---------------------------------------------------------------------------
 * lflash driver (un)registration
 * ---------------------------------------------------------------------------
 */

/* 0x8f98 : (re)register the "lflash" block device. */
static int lfatfsRegisterLflash(int bootArg)
{
    g_bootArg = bootArg;
    sceIoDelDrv("lflash");
    sceIoAddDrv(&g_lflashDrv);
    return 0;
}

/* 0x8fd4 : unregister the "lflash" block device. */
static int lfatfsUnregisterLflash(void)
{
    sceIoDelDrv(g_lflashDrv.dt_string);
    return 0;
}

/*
 * ---------------------------------------------------------------------------
 * "SceLfatfsAssign" background thread : mounts the flash partitions.
 * ---------------------------------------------------------------------------
 */

/* 0x2948 */
static int lfatfsStartAssignThread(int bootArg)
{
    if (bootArg == 0)
        return 0;
    g_assignThreadId = sceKernelCreateThread("SceLfatfsAssign", lfatfsAssignThread,
                                             100, 1024, 0x100000, NULL);
    if (g_assignThreadId >= 0)
        sceKernelStartThread(g_assignThreadId, 0, NULL);
    return 0;
}

/* 0x355c : assign flashN: + flashfatN: onto the lflash partitions. */
static s32 lfatfsAssignThread(SceSize args, void *argp)
{
    (void)args;
    (void)argp;
    /* TODO: reverse full assign sequence from 0x355c. */
    return 0;
}

/*
 * ---------------------------------------------------------------------------
 * Stubs to be reversed (see NOTES-lfatfs.md cluster plan).
 * ---------------------------------------------------------------------------
 */
int lfatfsAuthorize(void) { return 0; }                                /* 0xacec */

/* sceLFatFs_driver_BED8D616 (NID 0xBED8D616) is the entry @0xacec. */
int sceLFatFs_driver_BED8D616(void) __attribute__((alias("lfatfsAuthorize")));
static int lfatfsInitFs(int argc, char **argv) { (void)argc; (void)argv; return 0; } /* 0x05ec */
static int lfatfsFlush(void) { return 0; }                             /* 0x8f48 */
static int lfatfsGetUnk(void) { return 0; }                            /* 0x8f8c */
static int lfatfsCloseAll(void) { return 0; }                          /* 0x0558 */

/* --- flashfat ops (0x1a60..0x293c) --- */
static int lfatfsDrvInit(SceIoDeviceEntry *dev) { (void)dev; return 0; }
static int lfatfsDrvExit(SceIoDeviceEntry *dev) { (void)dev; return 0; }
static int lfatfsDrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode) { (void)iob; (void)path; (void)flags; (void)mode; return 0; }
static int lfatfsDrvClose(SceIoIob *iob) { (void)iob; return 0; }
static SceSSize lfatfsDrvRead(SceIoIob *iob, void *data, SceSize size) { (void)iob; (void)data; (void)size; return 0; }
static SceSSize lfatfsDrvWrite(SceIoIob *iob, const void *data, SceSize size) { (void)iob; (void)data; (void)size; return 0; }
static SceOff lfatfsDrvLseek(SceIoIob *iob, SceOff offset, int whence) { (void)iob; (void)offset; (void)whence; return 0; }
static int lfatfsDrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen) { (void)iob; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen; return 0; }
static int lfatfsDrvRemove(SceIoIob *iob, char *path) { (void)iob; (void)path; return 0; }
static int lfatfsDrvMkdir(SceIoIob *iob, char *path, SceMode mode) { (void)iob; (void)path; (void)mode; return 0; }
static int lfatfsDrvRmdir(SceIoIob *iob, char *path) { (void)iob; (void)path; return 0; }
static int lfatfsDrvDopen(SceIoIob *iob, char *path) { (void)iob; (void)path; return 0; }
static int lfatfsDrvDclose(SceIoIob *iob) { (void)iob; return 0; }
static int lfatfsDrvDread(SceIoIob *iob, SceIoDirent *dir) { (void)iob; (void)dir; return 0; }
static int lfatfsDrvGetstat(SceIoIob *iob, char *path, SceIoStat *stat) { (void)iob; (void)path; (void)stat; return 0; }
static int lfatfsDrvChstat(SceIoIob *iob, char *path, SceIoStat *stat, u32 bits) { (void)iob; (void)path; (void)stat; (void)bits; return 0; }
static int lfatfsDrvRename(SceIoIob *iob, const char *oldName, const char *newName) { (void)iob; (void)oldName; (void)newName; return 0; }
static int lfatfsDrvChdir(SceIoIob *iob, char *path) { (void)iob; (void)path; return 0; }
static int lfatfsDrvMount(SceIoIob *iob, const char *blockDev, const char *fs, int mode, void *unk1, int unk2) { (void)iob; (void)blockDev; (void)fs; (void)mode; (void)unk1; (void)unk2; return 0; }
static int lfatfsDrvUmount(SceIoIob *iob, char *blockDev) { (void)iob; (void)blockDev; return 0; }
static int lfatfsDrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen) { (void)iob; (void)dev; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen; return 0; }
static int lfatfsDrvCancel(SceIoIob *iob) { (void)iob; return 0; }

/*
 * Permission gate (retail 0x8f08): user-mode callers below VSH level are denied.
 * Kernel-mode callers (k1 >= 0) always pass.
 */
static int lfatfsPermCheck(void)
{
    if (pspK1IsUserMode()) {
        if (sceKernelGetUserLevel() < SCE_USER_LEVEL_VSH)
            return SCE_ERROR_ERRNO_NO_PERM;
    }
    return 0;
}

/*
 * --- lflash ops (0x84a8..0x9238) ---
 * The lflash block device exposes only init/exit/open/close/read/write/lseek/
 * ioctl/devctl; every directory and metadata operation is unsupported.
 */
/*
 * 0xab48 : pick a model code from the Tachyon revision and the hardware DIP
 * switches. The returned code (0x01010000 / 0x01020000 / 0x02020000) selects a
 * flash geometry row further down.
 */
static int lflashProbeModel(u32 dipswHigh, u32 dipswLow)
{
    if (sceSysregGetTachyonVersion() > 0x004FFFFF)
        return 0x01020000;

    if (((dipswLow >> 30) & 1) == 0 && ((dipswLow >> 28) & 1) == 0)
        return 0x01010000;

    if ((dipswHigh >> 31) & 1)
        return 0x01010000;

    return ((dipswHigh >> 30) & 1) ? 0x01020000 : 0x02020000;
}

/*
 * 0xa6f4 : resolve the final model code. A non-zero boot argument overrides the
 * hardware probe; a code of 0x02000000 is refined by the NAND block count.
 */
static int lflashResolveModel(u32 bootType, int totalBlocks,
                              u32 dipswHigh, u32 dipswLow)
{
    int code = (int)bootType;

    if (bootType == 0)
        code = lflashProbeModel(dipswHigh, dipswLow);

    if (code == 0x02000000)
        return ((totalBlocks ^ 0x1000) != 0) ? 0x01010000 : 0x01020000;

    return code;
}

/*
 * 0x9ca0 : query the NAND geometry, choose a g_flashGeometry row from the model
 * code and precompute the byte sizes the block device works with.
 */
static int lflashInitGeometry(LflashDev *dev)
{
    u32 pageSize;
    int pagesPerBlock;
    int totalBlocks;
    u32 bootType;
    u32 dipswHigh;
    u32 dipswLow;
    int code;
    int geomIndex;

    sceNandLock(0);
    sceNandReadStatus();
    sceNandUnlock();

    sceNandLock(0);
    pageSize = sceNandGetPageSize();
    sceNandUnlock();
    dev->pageSize = pageSize;
    dev->pageShift = 31 - __builtin_clz(pageSize);

    sceNandLock(0);
    pagesPerBlock = sceNandGetPagesPerBlock();
    totalBlocks = sceNandGetTotalBlocks();
    dev->pagesPerBlock = pagesPerBlock;
    sceNandUnlock();

    bootType = g_bootArg & 0xFFFF0000;
    dipswHigh = sceKernelDipswHigh32();
    dipswLow = sceKernelDipswLow32();
    code = lflashResolveModel(bootType, totalBlocks, dipswHigh, dipswLow);

    if (code == 0x01020000)
        geomIndex = 1;
    else if (code == 0x02020000)
        geomIndex = 2;
    else
        geomIndex = 0;

    dev->geomIndex = geomIndex;
    dev->geomRow = g_flashGeometry[geomIndex];

    dev->blockSize = pageSize * pagesPerBlock;
    dev->unk2c = dev->geomRow[1] * pagesPerBlock;
    dev->unk30 = dev->geomRow[5] * pagesPerBlock;
    dev->dirty = 0;
    return 0;
}

/*
 * 0x7b7c : permission gate shared by the lflash open/close/read/write/lseek/ioctl
 * leaves. A user-mode caller below VSH privilege is rejected outright; otherwise
 * the request is allowed only for an IOB opened at VSH or kernel privilege.
 */
static int lflashIobPermCheck(SceIoIob *iob)
{
    int level;

    if (pspK1IsUserMode() && sceKernelGetUserLevel() < SCE_USER_LEVEL_VSH)
        return SCE_ERROR_ERRNO_NO_PERM;

    level = sceIoGetIobUserLevel(iob);
    if (level == SCE_USER_LEVEL_VSH || level == 8 /* kernel */)
        return 0;
    return SCE_ERROR_ERRNO_NO_PERM;
}

/*
 * 0x84a8 : initialize the lflash block device. VSH-level permission is required
 * from user mode; the NAND geometry is read and an access semaphore created.
 */
static int lflashDrvInit(SceIoDeviceEntry *dev)
{
    LflashDev *d = &g_lflashDev;
    int ret;

    (void)dev;

    if (pspK1IsUserMode() && sceKernelGetUserLevel() < SCE_USER_LEVEL_VSH)
        return SCE_ERROR_ERRNO_NO_PERM;

    ret = lflashInitGeometry(d);
    if (ret < 0)
        return ret;

    /* Reject a geometry row that claims fewer than four reserved blocks. */
    if (d->geomRow[2] < 4)
        return 0x80270001;

    d->sema = sceKernelCreateSema("SceLFlash", 1, 1, 1, NULL);
    return 0;
}
/* 0x9170 */
static int lflashDrvExit(SceIoDeviceEntry *dev)
{
    (void)dev;
    return (lfatfsPermCheck() != 0) ? SCE_ERROR_ERRNO_NO_PERM : 0;
}
static int lflashDrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode) { (void)iob; (void)path; (void)flags; (void)mode; return 0; }
/*
 * 0x9dfc : flush the write-back cache and drop one reference on the pending-sync
 * count. The flush result is intentionally discarded, so the call always
 * succeeds.
 */
static int lflashSync(LflashDev *dev)
{
    lflashFlush(dev);
    if (dev->dirty != 0)
        dev->dirty--;
    return 0;
}

/*
 * 0x8644 : close an open lflash handle. The last close of a ready device clears
 * the device flags and syncs; an earlier close just drops the open count. Either
 * way the cache is flushed and one pending-sync reference is dropped before
 * returning.
 */
static int lflashDrvClose(SceIoIob *iob)
{
    LflashDev *dev = &g_lflashDev;
    LflashHandle *h;
    int ret;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    if (iob == NULL) {
        ret = lflashSync(dev);
        return (ret < 0) ? ret : 0;
    }

    ret = sceKernelWaitSema(dev->sema, 1, NULL);
    h = (LflashHandle *)iob->i_private;
    if (ret < 0)
        return ret;

    if (h == NULL || h->unk00 == 0 || !(dev->unk00 & 1)) {
        sceKernelSignalSema(dev->sema, 1);
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    }

    if ((int)(dev->openCount - 1) <= 0) {
        dev->unk00 &= ~0x1bU;
        ret = lflashSync(dev);
        if (ret < 0) {
            sceKernelSignalSema(dev->sema, 1);
            return ret;
        }
    } else {
        dev->openCount--;
    }

    ret = sceKernelSignalSema(dev->sema, 1);
    if (ret < 0)
        return ret;
    if (dev->dirty != 0)
        dev->dirty--;
    ret = lflashFlush(dev);
    return (ret < 0) ? ret : 0;
}
/*
 * ---------------------------------------------------------------------------
 * lflash NAND block-translation core
 *
 * The block device never addresses the NAND directly: a logical block is mapped
 * to a physical block through a per-zone Logical Page Table (LPT), and a one-block
 * write-back cache holds the block currently being modified. Reads translate and
 * fetch straight from the flash; writes copy into a fresh (free-listed) block,
 * update the LPT and recycle the old block - the copy-on-write that spreads NAND
 * wear. Every raw NAND page address is offset by (pagesPerBlock << 6), i.e. past
 * the 64 reserved physical blocks at the start of the device.
 * ---------------------------------------------------------------------------
 */

/*
 * Spare-area field setters (retail 0x7be4..0x7c40). The 12-byte spare that tags
 * each NAND page carries a status byte at [10], a marker at [11] and the owning
 * logical block as a big-endian 16-bit value at [2..3]. Kept out of line to match
 * the retail layout, where lflashWriteBlock calls them once per page.
 */
static void __attribute__((noinline)) lflashSpareSetValid(u8 *spare)   { spare[10] |= 0x80; } /* 0x7be4 */
static void __attribute__((noinline)) lflashSpareSetUsed(u8 *spare)    { spare[10] |= 0x60; } /* 0x7bf8 */
static void __attribute__((noinline)) lflashSpareSetData(u8 *spare)    { spare[10] |= 0x10; } /* 0x7c0c */
static void __attribute__((noinline)) lflashSpareSetMark(u8 *spare)    { spare[11] = 0xff; }  /* 0x7c20 */
/* 0x7c40 : store the logical block number big-endian at spare[2..3]. */
static void __attribute__((noinline)) lflashSpareSetLogical(u8 *spare, u32 logical)
{
    spare[3] = (u8)logical;
    spare[2] = (u8)(logical >> 8);
}

/*
 * 0x7c50 : translate a logical block to its physical block through the zone's LPT.
 * The zone is chosen by logical / geomRow[4]; an out-of-range zone or a hole in
 * the table reads back as 0xffff.
 */
static u16 lflashLptLookup(LflashDev *dev, u32 logical)
{
    u32 zoneIdx = logical / dev->geomRow[4];
    LflashZone *zone;

    if (zoneIdx >= dev->geomRow[2])
        return 0xffff;
    zone = &dev->zones[zoneIdx];
    return zone->lpt[logical - zone->baseLogical];
}

/*
 * 0x7cb4 : erase a physical block and return it to its zone's free list. The
 * block must lie inside the zone's physical range.
 */
static int lflashEraseBlock(LflashDev *dev, LflashZone *zone, u32 block)
{
    u32 ppb;
    int ret;

    if (block < zone->physBlockStart || block >= zone->physBlockEnd)
        return 0x80270001;

    ppb = dev->pagesPerBlock;
    sceNandLock(1);
    ret = sceNandEraseBlock(block * ppb + (ppb << 6));
    sceNandUnlock();
    if (ret < 0)
        return ret;

    lflashFreeListPush(dev, zone, block);
    return 0;
}

/*
 * 0x933c : find the NAND scramble key for a logical page. Each bound handle
 * registers its logical range and two scramble keys; the first key covers the
 * block being written, the second the rest of the partition.
 */
static u32 lflashFindScramble(LflashDev *dev, u32 logical)
{
    LflashHandle *h = dev->handles;
    int i;

    for (i = 0; i < 16; i++, h++) {
        if (h->unk04 == 0)
            continue;
        if (logical < h->baseSector)
            continue;
        if (logical < h->baseSector + dev->pagesPerBlock)
            return h->scramble0;
        if (logical < h->baseSector + h->sectorCount)
            return h->scramble1;
    }
    return 0;
}

/*
 * 0x9010 : read one logical page into buf. The logical block is translated
 * through the LPT (a hole yields an out-of-range address that the NAND layer
 * rejects); correctable and uncorrectable ECC statuses are reported verbatim.
 */
static int lflashReadPages(LflashDev *dev, u32 logical, void *buf)
{
    u8 spare[16];
    u32 ppb = dev->pagesPerBlock;
    u32 scramble;
    u32 block;
    u32 phys;
    u32 page;
    int ret;

    if (sceKernelCheckThreadKernelStack() < 0) {
        for (;;)
            ;
    }

    scramble = lflashFindScramble(dev, logical);
    block = (logical < dev->unk2c) ? (logical / ppb) : 0xffff;
    phys = (block == 0xffff) ? 0xffff : lflashLptLookup(dev, block);
    page = (phys == 0xffff) ? 0x80270001 : (phys * ppb + logical % ppb);

    if (sceNandLock(0) >= 0)
        sceNandSetScramble(scramble);
    ret = sceNandReadPagesRawExtra(page + (ppb << 6), buf, spare, 1);
    sceNandUnlock();

    if (ret == (int)0x80230009)
        return (int)0x80230009;
    if (ret > (int)0x80230009) {
        if (ret == 0)
            return 0;
        return ret;
    }
    if (ret == (int)0x80230003)
        return (int)0x80230003;
    return ret;
}

/*
 * 0x94ac : append a freed block to its zone's free list, taking a list node from
 * the device node pool.
 */
static int lflashFreeListPush(LflashDev *dev, LflashZone *zone, u16 block)
{
    LflashFreeNode *node;

    if (sceKernelTryAllocateFpl(dev->nodePool, (void **)&node) < 0)
        return 0x80270001;
    if (node == NULL)
        return 0x80270001;

    node->prev = NULL;
    node->next = NULL;
    node->block = block;

    if (zone->freeHead == NULL) {
        if (zone->freeTail != NULL) {
            node->next = zone->freeTail;
            zone->freeTail->prev = node;
            zone->freeTail = node;
        } else {
            zone->freeTail = node;
            zone->freeHead = node;
        }
    } else {
        node->next = zone->freeTail;
        zone->freeTail->prev = node;
        zone->freeTail = node;
    }
    zone->freeCount++;
    return 0;
}

/*
 * 0x9554 : flush the one-block write-back cache. The cached logical block is
 * written to a freshly erased block taken from the free list, the LPT is pointed
 * at the new block and the old block is erased and recycled. With an empty cache
 * (cachePhysical == 0xffff) there is nothing to do.
 */
static int lflashFlush(LflashDev *dev)
{
    u8 spare[16];
    u32 ppb;
    u32 scramble;
    u32 zoneIdx;
    LflashZone *zone;
    int i;
    int block;
    int ret;

    if (dev->cacheLogical == 0xffff)
        return 0;

    ppb = dev->pagesPerBlock;
    scramble = lflashFindScramble(dev, dev->cacheLogical * ppb);

    for (i = 0; i < 12; i++)
        spare[i] = 0xff;
    spare[10] &= ~0x10;

    if (sceNandLock(1) >= 0)
        sceNandSetScramble(scramble);
    sceNandWritePagesRawExtra(dev->cachePhysical * ppb + (ppb << 6), NULL, spare, 1);
    sceNandUnlock();

    zoneIdx = dev->cachePhysical / dev->geomRow[3];
    zone = (zoneIdx < dev->geomRow[2]) ? &dev->zones[zoneIdx] : NULL;
    if (zone == NULL)
        return 0x80270001;

    for (;;) {
        block = lflashFreeListPop(dev, zone);
        if (block == 0xffff)
            return 0x80270001;

        sceNandLock(1);
        ret = sceNandEraseBlock(block * ppb + (ppb << 6));
        sceNandUnlock();
        if (ret < 0)
            continue;

        if (lflashWriteBlock(dev, block, dev->cacheLogical) < 0)
            continue;

        lflashLptStore(zone, dev->cacheLogical, (u16)block);
        lflashEraseBlock(dev, zone, dev->cachePhysical);
        break;
    }

    dev->cachePhysical = 0xffff;
    dev->cacheLogical = 0xffff;
    return 0;
}

/*
 * 0xa21c : translate the IOB's file position to an absolute logical sector. The
 * device must be ready; a torn-down or error state maps to the matching errno.
 */
static int lflashMapSector(SceIoIob *iob, u32 *sector)
{
    LflashHandle *h = (LflashHandle *)iob->i_private;
    u32 flags;

    if (h == NULL || h->unk00 == 0)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    flags = g_lflashDev.unk00;
    if ((flags & 1) == 0)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    if (flags & 2)
        return SCE_ERROR_ERRNO_IO_ERROR;
    if (flags & 8)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    *sector = h->baseSector + (u32)(iob->i_fpos >> g_lflashDev.pageShift);
    return 0;
}

/*
 * 0xa2c8 : record the physical block backing a logical block in the zone's LPT.
 */
static int lflashLptStore(LflashZone *zone, u32 logical, u16 value)
{
    if (zone == NULL)
        return 0x80270001;
    if (logical < zone->baseLogical)
        return 0x80270001;
    if (logical >= zone->endLogical)
        return 0x80270001;

    zone->lpt[logical - zone->baseLogical] = value;
    return 0;
}

/*
 * 0xa31c : pop the head block off a zone's free list, releasing the list node
 * back to the device node pool. An empty list returns 1.
 */
static int lflashFreeListPop(LflashDev *dev, LflashZone *zone)
{
    LflashFreeNode *head;
    u16 block;

    if (zone->freeCount == 0)
        return 1;

    head = zone->freeHead;
    block = head->block;
    if (head->prev != NULL)
        head->prev->next = NULL;

    zone->freeCount--;
    if (zone->freeCount != 0)
        zone->freeHead = head->prev;
    else {
        zone->freeTail = NULL;
        zone->freeHead = NULL;
    }

    sceKernelFreeFpl(dev->nodePool, head);
    return block;
}

/*
 * 0xa520 : write the device data buffer into a physical block with verification,
 * tagging every page's spare with the owning logical block.
 */
static int lflashWriteBlock(LflashDev *dev, u32 physBlock, u32 logicalBlock)
{
    u32 ppb = dev->pagesPerBlock;
    u32 scramble = lflashFindScramble(dev, logicalBlock * ppb);
    u8 *spare = (u8 *)dev->spareBuf;
    u32 i;
    int ret;

    for (i = 0; i < ppb; i++) {
        lflashSpareSetValid(spare);
        lflashSpareSetUsed(spare);
        lflashSpareSetData(spare);
        lflashSpareSetMark(spare);
        lflashSpareSetLogical(spare, logicalBlock);
        spare += 12;
    }

    if (sceNandLock(1) >= 0)
        sceNandSetScramble(scramble);
    ret = sceNandWriteBlockWithVerify(physBlock * ppb + (ppb << 6), dev->dataBuf, dev->spareBuf);
    sceNandUnlock();
    return (ret < 0) ? ret : 0;
}

/*
 * 0x8778 : read from an open lflash handle. The request must be whole pages and
 * stay inside the handle's sector range; the cache is flushed first, then each
 * page is translated and fetched. The IOB position advances by the byte count.
 */
static SceSSize lflashDrvRead(SceIoIob *iob, void *data, SceSize size)
{
    LflashDev *dev = &g_lflashDev;
    LflashHandle *h = (LflashHandle *)iob->i_private;
    SceOff end;
    u32 sector;
    u32 pages;
    int ret;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    end = iob->i_fpos + size;
    if (((end >> 9) + ((end & 0x1FF) != 0)) >= h->sectorCount)
        return SCE_ERROR_ERRNO_NO_PERM;

    ret = lflashMapSector(iob, &sector);
    if (ret < 0)
        return ret;

    if (size & (dev->pageSize - 1))
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    pages = size / dev->pageSize;

    ret = sceKernelWaitSema(dev->sema, 1, NULL);
    if (ret < 0)
        return ret;

    ret = lflashFlush(dev);
    if (ret < 0)
        return ret;

    while ((int)pages > 0) {
        lflashReadPages(dev, sector, data);
        sector++;
        data = (char *)data + dev->pageSize;
        pages--;
    }

    ret = sceKernelSignalSema(dev->sema, 1);
    if (ret < 0)
        return ret;

    iob->i_fpos += size;
    return size;
}
/* 0x7c2c : read the big-endian logical-page number stored in a spare area. */
static u16 lflashGetBE16(const u8 *p)
{
    return (u16)((p[2] << 8) | p[3]);
}

/*
 * 0xa450 : fill the write-back cache from one physical block. Correctable and
 * uncorrectable ECC statuses are reported to the caller (which treats them as a
 * successful fill); the spare area is sampled on either ECC path.
 */
static int lflashCacheFill(LflashDev *dev, u32 physBlock, u32 scramble)
{
    u32 ppb = dev->pagesPerBlock;
    u32 base = (physBlock & 0xffff) * ppb;
    int ret;

    if (sceNandLock(0) >= 0)
        sceNandSetScramble(scramble);
    ret = sceNandReadBlockWithRetry(base + (ppb << 6), dev->dataBuf, dev->spareBuf);
    sceNandUnlock();

    if (ret < 0) {
        if (ret == (int)0x80230003) {
            lflashGetBE16((const u8 *)dev->spareBuf);
            return (int)0x80230003;
        }
        if (ret == (int)0x80230009) {
            lflashGetBE16((const u8 *)dev->spareBuf);
            return (int)0x80230009;
        }
        return ret;
    }
    return 0;
}

/* 0x7f68 : copy one page of user data into the cached block buffer. */
static void lflashCacheStore(LflashDev *dev, u32 pageInBlock, const void *data)
{
    u32 pageSize = dev->pageSize;
    memcpy((char *)dev->dataBuf + pageInBlock * pageSize, data, pageSize);
}

/*
 * 0x971c : write one logical page through the write-back cache. A miss flushes
 * the current cache, translates the logical block through the LPT and refills
 * the cache from the NAND (ECC statuses counting as a good fill); the page is
 * then overwritten in the cache, to be flushed back on the next miss.
 */
static int lflashCacheWritePage(LflashDev *dev, u32 sector, const void *data)
{
    u32 ppb = dev->pagesPerBlock;
    u32 scramble = lflashFindScramble(dev, sector);
    u16 block;
    u16 phys;
    int ret = 0;

    block = (sector < dev->unk2c) ? (u16)(sector / ppb) : 0xffff;
    if (block == 0xffff)
        return (int)0x80270001;

    if (dev->cacheLogical != block) {
        ret = lflashFlush(dev);
        if (ret < 0)
            return ret;

        phys = lflashLptLookup(dev, block);
        if (phys == 0xffff)
            return (int)0x80270001;

        ret = lflashCacheFill(dev, phys, scramble);
        if (ret < 0) {
            if (ret != (int)0x80230003 && ret != (int)0x80230009)
                return ret;
            ret = 0;
        }

        dev->cacheLogical = block;
        dev->cachePhysical = phys;
    }

    lflashCacheStore(dev, sector % ppb, data);
    return ret;
}

/*
 * 0x8944 : write to an open lflash handle. Like the read path the request must
 * stay inside the handle's sector range, but writes pass through the write-back
 * cache and no flush is forced up front. The IOB position advances by the byte
 * count; the number of whole pages written is returned.
 */
static SceSSize lflashDrvWrite(SceIoIob *iob, const void *data, SceSize size)
{
    LflashDev *dev = &g_lflashDev;
    LflashHandle *h = (LflashHandle *)iob->i_private;
    SceOff end;
    u32 sector;
    u32 pages;
    SceSize written = 0;
    int ret;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    end = iob->i_fpos + size;
    if (((end >> 9) + ((end & 0x1FF) != 0)) >= h->sectorCount)
        return SCE_ERROR_ERRNO_NO_PERM;

    ret = lflashMapSector(iob, &sector);
    if (ret < 0)
        return ret;

    pages = size / dev->pageSize;

    ret = sceKernelWaitSema(dev->sema, 1, NULL);
    if (ret < 0)
        return ret;

    while ((int)pages > 0) {
        lflashCacheWritePage(dev, sector, data);
        sector++;
        data = (const char *)data + dev->pageSize;
        written += dev->pageSize;
        pages--;
    }

    ret = sceKernelSignalSema(dev->sema, 1);
    if (ret < 0)
        return ret;

    iob->i_fpos += size;
    return written;
}
/*
 * 0x8af4 : seek within an open lflash handle. Only SEEK_SET and SEEK_CUR are
 * supported; the resulting position must stay inside the handle's sector range
 * (rounded up to whole 512-byte sectors). The position lives in the IOB.
 */
static SceOff lflashDrvLseek(SceIoIob *iob, SceOff offset, int whence)
{
    LflashHandle *h = (LflashHandle *)iob->i_private;
    SceOff newpos;
    SceOff result;
    s32 ret;

    if (lflashIobPermCheck(iob) != 0)
        return (s32)SCE_ERROR_ERRNO_NO_PERM;

    ret = sceKernelWaitSema(g_lflashDev.sema, 1, NULL);
    if (ret < 0)
        return ret;

    switch (whence) {
    case 0: /* SEEK_SET */
        newpos = offset;
        break;
    case 1: /* SEEK_CUR */
        newpos = iob->i_fpos + offset;
        break;
    default:
        result = (s32)SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        goto out;
    }

    if (newpos < 0 ||
        ((newpos >> 9) + ((newpos & 0x1FF) != 0)) >= h->sectorCount) {
        result = (s32)SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        goto out;
    }

    iob->i_fpos = newpos;
    result = newpos;

out:
    ret = sceKernelSignalSema(g_lflashDev.sema, 1);
    if (ret < 0)
        return ret;
    return result;
}
/*
 * 0x8c88 : the lflash block device supports a single ioctl, command 0x3d001,
 * which reports the mapped-region geometry into a 68-byte output buffer. All
 * other commands, a short or missing output buffer are rejected.
 */
static int lflashDrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    LflashHandle *h = (LflashHandle *)iob->i_private;
    LflashDevInfo *info;

    (void)indata;
    (void)inlen;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    if (cmd != LFLASH_IOCTL_GET_INFO)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (outlen < sizeof(LflashDevInfo))
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (outdata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    info = (LflashDevInfo *)outdata;
    bzero(info, sizeof(*info));
    info->unk10 = h->unk04;
    info->sectorCount = h->sectorCount;
    info->pageSize = g_lflashDev.pageSize;
    info->pageShift = g_lflashDev.pageShift;
    return 0;
}
/* 0x919c */
static int lflashDrvRemove(SceIoIob *iob, char *path) { (void)iob; (void)path; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x91a8 */
static int lflashDrvMkdir(SceIoIob *iob, char *path, SceMode mode) { (void)iob; (void)path; (void)mode; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x91b4 */
static int lflashDrvRmdir(SceIoIob *iob, char *path) { (void)iob; (void)path; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x91c0 */
static int lflashDrvDopen(SceIoIob *iob, char *path) { (void)iob; (void)path; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x91cc */
static int lflashDrvDclose(SceIoIob *iob) { (void)iob; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x91d8 */
static int lflashDrvDread(SceIoIob *iob, SceIoDirent *dir) { (void)iob; (void)dir; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x91e4 : valid only as an error leaf; a non-NULL stat buffer maps to "not supported". */
static int lflashDrvGetstat(SceIoIob *iob, char *path, SceIoStat *stat)
{
    (void)iob; (void)path;
    return (stat != NULL) ? SCE_ERROR_ERRNO_NOT_SUPPORTED : SCE_ERROR_ERRNO_INVALID_ARGUMENT;
}
/* 0x91fc */
static int lflashDrvChstat(SceIoIob *iob, char *path, SceIoStat *stat, u32 bits) { (void)iob; (void)path; (void)stat; (void)bits; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x9208 */
static int lflashDrvRename(SceIoIob *iob, const char *oldName, const char *newName) { (void)iob; (void)oldName; (void)newName; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x9214 */
static int lflashDrvChdir(SceIoIob *iob, char *path) { (void)iob; (void)path; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x9220 */
static int lflashDrvMount(SceIoIob *iob, const char *blockDev, const char *fs, int mode, void *unk1, int unk2) { (void)iob; (void)blockDev; (void)fs; (void)mode; (void)unk1; (void)unk2; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x922c */
static int lflashDrvUmount(SceIoIob *iob, char *blockDev) { (void)iob; (void)blockDev; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/*
 * 0x93ac : engage the NAND write-protect. Toggle sceNandSetWriteProtect(1) and
 * poll the status register until the write-protect bit (bit 7) reads back clear,
 * giving up with 0x80270001 after six attempts.
 */
static int lflashEnableWriteProtect(void)
{
    int tries;

    for (tries = 0; ; ) {
        s8 status;

        sceNandLock(0);
        status = (s8)sceNandReadStatus();
        sceNandUnlock();
        tries++;

        if (status >= 0)
            return 0;
        if (tries >= 6)
            return 0x80270001;

        sceNandLock(0);
        sceNandSetWriteProtect(1);
        sceNandUnlock();
    }
}

/*
 * 0x942c : release the NAND write-protect. The mirror image of the routine above:
 * toggle sceNandSetWriteProtect(0) and poll until bit 7 reads back set.
 */
static int lflashDisableWriteProtect(void)
{
    int tries;

    for (tries = 0; ; ) {
        s8 status;

        sceNandLock(0);
        status = (s8)sceNandReadStatus();
        sceNandUnlock();
        tries++;

        if (status < 0)
            return 0;
        if (tries >= 6)
            return 0x80270001;

        sceNandLock(0);
        sceNandSetWriteProtect(0);
        sceNandUnlock();
    }
}

/*
 * 0x8d54 : the lflash block device devctl. Commands 0x3d802..0x3d807 are
 * recognised: 0x3d804 and 0x3d805 engage and release the NAND write-protect;
 * the other four are reserved no-ops (retail dispatches 0x3d802/0x3d806/0x3d807
 * through empty handlers). Any unrecognised command is silently accepted.
 */
static int lflashDrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    (void)dev;
    (void)indata;
    (void)inlen;
    (void)outdata;
    (void)outlen;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    switch (cmd) {
    case 0x3d804:
        return lflashEnableWriteProtect();
    case 0x3d805:
        return lflashDisableWriteProtect();
    case 0x3d802:
    case 0x3d803:
    case 0x3d806:
    case 0x3d807:
    default:
        return 0;
    }
}
/* 0x9238 */
static int lflashDrvCancel(SceIoIob *iob) { (void)iob; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
