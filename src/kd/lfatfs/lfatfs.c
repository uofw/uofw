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
#include <loadexec_kernel.h>
#include <lowio_nand.h>
#include <lowio_sysreg.h>
#include <modulemgr_init.h>
#include <rtc.h>
#include <sysmem_kdebug.h>
#include <sysmem_suspend_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_sysevent.h>
#include <sysmem_utils_kernel.h>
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
/* ThreadManForKernel (not declared by a uofw header yet) */
extern int sceKernelCheckThreadKernelStack(void);
/* sceKernelCancelMutex is declared by threadman_kernel.h; CancelSema is not. */
extern s32 sceKernelCancelSema(SceUID semaId, s32 setCount, s32 *numWaitThreads);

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
    u32 mountCount;         /* +0x40 : mount reference count (lflashMount/lflashSync) */
    u32 unk44;              /* +0x44 */
    SceUID zonePool;        /* +0x48 : fixed-pool (Fpl) for the zone descriptor array */
    SceUID descPool;        /* +0x4c : fixed-pool (Fpl) for the data/spare/page buffers */
    SceUID tempPool;        /* +0x50 : fixed-pool (Fpl) for the open scratch buffer */
    SceUID lptPool;         /* +0x54 : fixed-pool (Fpl) for the per-zone LPTs */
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

/*
 * Fixed-pool option block passed to sceKernelCreateFpl by the mount path. The
 * uofw header's SceKernelFplOptParam carries only the size word, but retail
 * passes an 8-byte block whose second word is the 64-byte allocation alignment,
 * so the closure uses this two-word local and casts it.
 */
typedef struct {
    SceSize size;           /* +0x00 : 8 */
    u32 align;              /* +0x04 : 0x40 */
} LflashFplOptParam;

/*
 * ---------------------------------------------------------------------------
 * flashfat FAT filesystem layer
 * ---------------------------------------------------------------------------
 */

/*
 * Per-volume filesystem unit (retail 628 bytes). lfatfsInitFs pre-allocates
 * "-unit=" of these; a volume claims a free one (flags bit0) when it is mounted.
 * The remaining fields (BPB geometry, FAT/root/data layout, mount block device)
 * are filled by the mount path and decoded there.
 */
typedef struct LfatfsUnit {
    u32    flags;           /* +0x000 : bit0=in use, bit1=read-only, bit2=FAT cache dirty,
                                         bit3=mounted, bit4=writable */
    SceUID fd;              /* +0x004 : lflash block-device handle (sceIoOpen) */
    s32    openCount;       /* +0x008 : open file/dir count; umount refuses while > 0 */
    u32    devHandle;       /* +0x00c : lflash info handle word (ioctl 0x3d001 +0x10) */
    u32    devSectorCount;  /* +0x010 : device capacity, 512-byte sectors (ioctl +0x14) */
    u32    devPageSize;     /* +0x014 : device page size in bytes (ioctl +0x18) */
    u32    devPageShift;    /* +0x018 : log2(devPageSize); device sector shift (ioctl +0x1c) */
    u32    devFlags;        /* +0x01c : device flags (ioctl +0x20); bit0 = read-only medium */
    u32    bytesPerSector;  /* +0x020 : BPB bytes/sector (512..4096, power of two) */
    u32    sectorShift;     /* +0x024 : log2(bytesPerSector) */
    u32    fatType;         /* +0x028 : 0xfff = FAT12, 0xffff = FAT16 */
    u32    rsvdSecCnt;      /* +0x02c : BPB reserved sector count */
    u32    maxCluster;      /* +0x030 : effective highest cluster number */
    u32    fatSize;         /* +0x034 : sectors per FAT (FATSz16 or FATSz32) */
    u32    numFats;         /* +0x038 : BPB number of FATs (>= 2) */
    u32    rootDirSector;   /* +0x03c : first root-directory sector */
    u32    rootEntCnt;      /* +0x040 : BPB root directory entry count */
    u32    dataStartSector; /* +0x044 : first data-region sector */
    u32    secPerClus;      /* +0x048 : BPB sectors per cluster (1..128, power of two) */
    u32    clusterBytes;    /* +0x04c : bytes per cluster (secPerClus << sectorShift) */
    u32    unk50;           /* +0x050 : FAT-copy index used by the single-copy flush path */
    u32    rootCluster;     /* +0x054 : root-directory pseudo-cluster (entry cluster 0 maps here) */
    u32    unk58;           /* +0x058 : pending dir-entry write-back sector base (0 = none) */
    s32    unk5c;           /* +0x05c : -1 at mount */
    u32    unk60;           /* +0x060 : 2 at mount */
    s32    fatCacheSector;  /* +0x064 : FAT-relative sector held in fatCache, -1 = none */
    u8     fatCache[0x200]; /* +0x068 : 512-byte cache of the first FAT sector */
    u32    nameMode;        /* +0x268 : name/charset match mode (1 = 8.3-only, 2 = single-byte
                                         charset [default, set at mount], other = wide) */
    s32  (*charConv)(u16);  /* +0x26c : wide->compare-charset converter (set by the charset path) */
    u32    reserved270;     /* +0x270 */
} LfatfsUnit;

/*
 * Directory / path node cache entry (retail 84 bytes). lfatfsInitFs threads
 * "-node=" of these onto a singly-linked free list through the +0x00 field.
 */
typedef struct LfatfsNode {
    struct LfatfsNode *next;    /* +0x00 : free-list link; active-list link toward head */
    struct LfatfsNode *prev;    /* +0x04 : active-list link toward tail */
    LfatfsUnit *unit;           /* +0x08 : owning mounted unit */
    u32 startCluster;           /* +0x0c : first cluster of the file (0 = empty/root) */
    u32 fileSize;               /* +0x10 : size in bytes */
    u32 position;               /* +0x14 : absolute byte position */
    u32 clusterOff;             /* +0x18 : byte offset within currentCluster */
    s32 currentCluster;         /* +0x1c : current cluster (<= 0 : not yet positioned) */
    u32 dirIndex;               /* +0x20 : running directory-entry index (dir reads) */
    u8  dirEntry[0x20];         /* +0x24 : copy of the 32-byte FAT directory entry */
    u32 entryCluster;           /* +0x44 : cluster of the dir holding this entry (write-back) */
    u32 entryOffset;            /* +0x48 : byte offset of the entry within that dir */
    u32 entryIndex;             /* +0x4c : raw entry index within the dir */
    u32 reserved50;             /* +0x50 : TBD */
} LfatfsNode;

/*
 * Sector/cluster buffer descriptor (retail 24 bytes). lfatfsInitFs allocates
 * "-buf=" descriptors followed by "-buf=" 512-byte data areas, and threads the
 * descriptors onto a doubly-linked LRU list. Each descriptor's +0x14 points at
 * its 512-byte data area.
 */
typedef struct LfatfsBuf {
    struct LfatfsBuf *next;     /* +0x00 : LRU forward link (toward MRU head) */
    struct LfatfsBuf *prev;     /* +0x04 : LRU backward link (toward LRU tail) */
    struct LfatfsUnit *unit;    /* +0x08 : owning unit, or 0 when empty */
    u32  bflags;                /* +0x0c : bit0 = locked/in use */
    s32  sector;                /* +0x10 : cached 512-byte sector number, -1 = empty */
    void *data;                 /* +0x14 : 512-byte data area */
} LfatfsBuf;

/*
 * flashfat filesystem manager (retail .data+0x310). lfatfsInitFs carves the
 * three pools out of a single VPL block and anchors their lists here.
 */
typedef struct {
    LfatfsUnit *units;          /* +0x00 (0x310) : per-volume unit array */
    int         unitCount;      /* +0x04 (0x314) : number of unit records */
    LfatfsUnit *unitScan;       /* +0x08 (0x318) : same base; mount/close cursor */
    LfatfsNode *activeTail;     /* +0x0c (0x31c) : oldest open node (active list tail) */
    LfatfsNode *activeHead;     /* +0x10 (0x320) : newest open node (active list head) */
    LfatfsNode *freeNodes;      /* +0x14 (0x324) : head of the free node list */
    LfatfsBuf  *bufList;        /* +0x18 (0x328) : buffer list head */
    LfatfsBuf  *bufListTail;    /* +0x1c (0x32c) : buffer list tail */
    LfatfsBuf  *bufLru;         /* +0x20 (0x330) : LRU head (== bufList at init) */
    LfatfsBuf  *bufEnd;         /* +0x24 (0x334) : one past the last buffer */
} LfatfsFs;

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
static int   lfatfsParseCount(const char *s);            /* inlined in 0x05ec */
static int   lfatfsRegisterLflash(int bootArg);          /* 0x8f98 */
static int   lfatfsUnregisterLflash(void);               /* 0x8fd4 */
static int   lfatfsFlush(void);                           /* 0x8f48 */
static int   lfatfsGetUnk(void);                          /* 0x8f8c */
static int   lfatfsCloseAll(void);                        /* 0x0558 */
static int   lfatfsFlushUnit(LfatfsUnit *unit);           /* 0x0d3c */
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
/* lflash mount / open closure (DrvOpen). */
static void *lflashFplAlloc(const char *name, LflashDev *dev, SceUID *outUID, u32 size); /* 0x9244 */
static void  lflashFreeZonePool(LflashDev *dev);                    /* 0x92b4 */
static void  lflashFreeTempPool(LflashDev *dev);                    /* 0x92f8 */
static void  lflashDeriveScramble(LflashHandle *h, u32 fuseLow, u32 fuseHigh, int index); /* 0x8e20 */
static int   lflashMount(LflashDev *dev);                           /* 0xa62c */
static int   lflashZoneDescAlloc(LflashDev *dev);                   /* 0x7f9c */
static int   lflashBuildZones(LflashDev *dev);                      /* 0x7d6c */
static int   lflashZoneFinalizeAll(LflashDev *dev);                 /* 0x7ee4 */
static int   lflashZoneInit(LflashDev *dev, LflashZone *zone, u32 zoneIndex); /* 0x9878 */
static int   lflashZoneScan(LflashDev *dev, u32 zoneIndex, LflashZone *zone); /* 0x9958 */
static int   lflashZoneFinalize(LflashDev *dev, LflashZone *zone);  /* 0x9b40 */
static int   lflashParseSummary(LflashDev *dev, const u8 *hdr);     /* 0x80d0 */
static int   lflashSummaryChecksum(const u8 *hdr);                  /* 0x9e98 */
static int   lflashReadSpare(LflashDev *dev, u32 pageBase, u8 *spareDst, u32 scramble); /* 0xa394 */
static int   lflashOpenWorker(SceIoIob *iob, const char *path, int flags, SceMode mode, void *buf); /* 0xa038 */
static int   lflashBindHandles(LflashDev *dev, u8 *buf, int flag);  /* 0xa758 */
static int   lflashParsePath(const char *path, int *partNum, int *partIdx, int *single); /* 0xaa9c */
static const char *lflashStrtol(const char *str, int *out);         /* 0xabc8 */
int          lfatfsAuthorize(void);                       /* 0xacec / export BED8D616 */
static int   lfatfsDrvPermCheck(void);                    /* 0x2a24 */
static s32   lfatfsSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result); /* 0x0c90 */
static int   lflashResumeRescan(const u8 *hdr);           /* 0x8288 */
static int   lflashRebootTeardown(void);                  /* 0x839c */
static int   lflashSaveZoneLpts(LflashDev *dev, u32 magic, u16 *dst);               /* 0x9e34 */
static u32   lflashBuildRebootImage(LflashDev *dev, LflashZone *zones,
                                    void *imgBase, void *end);                      /* 0x9f08 */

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

/* flashfat filesystem manager (retail .data+0x310). */
static LfatfsFs g_lfatfsFs;

/* Reboot hand-off pointer (retail .data+0x43c). lflashRebootTeardown sets this to
   the lflash data buffer holding the saved-state image; lfatfsGetUnk returns it so
   lfatfsRebootBefore can thread it into the reboot argument block. */
static void *g_lfatfsRebootArg;

/* System-event handler registered by the flashfat driver (retail .data+0x10): on
   suspend (event 0x200) it flushes and closes every mounted unit, on resume
   (0x10002) it re-scans the flash from the saved LPT summary. */
static SceSysEventHandler g_sysEvt = {
    sizeof(SceSysEventHandler),  /* +0x00 size (0x40) */
    "SceLfatfs",                 /* +0x04 name */
    0x00110202,                  /* +0x08 typeMask */
    lfatfsSysEventHandler,       /* +0x0c handler */
    0, 0, NULL, { 0, 0, 0, 0, 0, 0, 0, 0, 0 }
};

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

    /* Sony bug: retail module_start (0x09ec) tests this with `bltz` (< 0), but
       lfatfsInitFs returns 1 on every failure and never a negative value, so the
       cleanup branch is dead in retail too. Reproduced byte-faithfully. */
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
    lflashRebootTeardown();      /* 0x839c: flush lflash state into the reboot image */
    unk = lfatfsGetUnk();

    /* Preserve state across the reboot into the reboot argument block, when the
       caller provided a slot for it (arg->+0x2c != 0). */
    {
        int *a = (int *)arg;
        int *slot = (int *)a[11]; /* arg+0x2c */
        int *src = (int *)unk;
        if (slot != NULL) {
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
        sceKernelPowerUnlock(0);
    } else if (phase == 2) {
        sceKernelPowerLock(0);
        if (sceKernelLockMutex(g_mutex, 1, 0) == 0)
            lfatfsCloseAll();
        else
            sceKernelPowerUnlock(0);
    }
    return 0;
}

/*
 * ---------------------------------------------------------------------------
 * System-event (suspend/resume) handling and the reboot state hand-off.
 * ---------------------------------------------------------------------------
 */

/* Fixed address of the saved LPT blob in the reboot image (retail constants). */
#define LFLASH_REBOOT_STAGE_ADDR 0x80010000
#define LFLASH_REBOOT_LPT_MAGIC  0x885f0000

/* On-media / reboot LPT summary image built by lflashBuildRebootImage and parsed
   by lflashParseSummary. The free-list payload follows the header at +0x40. */
typedef struct {
    u32 magic1;             /* +0x00 : 0x5c2f430b */
    u32 geomIndex;          /* +0x04 : selected geometry row */
    u32 lptWords;           /* +0x08 : geomRow[4] * geomRow[2] * 2 */
    u32 payloadLen;         /* +0x0c : bytes of free-list payload */
    u32 totalSize;          /* +0x10 : payloadLen + 0x40 */
    u32 zoneFreeCount[8];   /* +0x14 : per-zone free-block count */
    u32 magic2;             /* +0x34 : 0x78a4db53 */
    u32 lptStage;           /* +0x38 : address the LPT blob was staged at */
    u32 checksum;           /* +0x3c : additive summary checksum */
} LflashRebootSummary;

/*
 * 0x0c90 : flashfat system-event handler. On suspend (event 0x200) it flushes and
 * closes every mounted unit under the driver mutex; on resume (0x10002), when the
 * power resume info carries a valid saved image, it patches the staged LPT address
 * into the summary and re-scans the flash from it.
 */
static s32 lfatfsSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result)
{
    (void)eventName;
    (void)result;

    if (eventId == 0x10002) {
        u32 *resumeInfo = ((u32 **)param)[1];   /* ((SceSysEventResumePayload*)param)->pResumeInfo */
        if (resumeInfo != NULL && resumeInfo[1] == 0x80000000) {
            u8 *summary = (u8 *)resumeInfo[0x5c / 4];
            *(u32 *)(summary + 0x38) = resumeInfo[0x64 / 4];
            lflashResumeRescan(summary);
        }
        return 0;
    }
    if (eventId == 0x200) {
        if (sceKernelLockMutex(g_mutex, 1, 0) == 0) {
            lfatfsCloseAll();
            sceKernelUnlockMutex(g_mutex, 1);
        }
    }
    return 0;
}

/*
 * 0x8288 : resume-time fast re-scan. Tries the saved LPT summary first; if it is
 * absent or corrupt, rebuilds each zone's LPT by scanning the NAND. A failed scan
 * tears the partial zone state back down and reports 0x80270001.
 */
static int lflashResumeRescan(const u8 *hdr)
{
    LflashDev *dev = &g_lflashDev;
    LflashZone *zone;
    u32 i;

    if (lflashParseSummary(dev, hdr) == 0)
        return 0;

    zone = dev->zones;
    for (i = 0; i < dev->geomRow[2]; i++) {
        if (lflashZoneScan(dev, i, zone) != 0) {
            /* drop the partially-built zone state */
            LflashZone *z = dev->zones;
            u32 j;
            for (j = 0; j < dev->geomRow[2]; j++, z++) {
                if (z->lpt != NULL) {
                    sceKernelFreeFpl(dev->lptPool, z->lpt);
                    z->lpt = NULL;
                }
            }
            if (dev->zones != NULL) {
                lflashFreeZonePool(dev);
                dev->zones = NULL;
            }
            return (int)0x80270001;
        }
        zone++;
    }
    return 0;
}

/*
 * 0x9e34 : copy every zone's LPT, zone by zone, into a flat buffer. The first
 * argument (a reboot marker) is accepted to match the caller but is unused.
 */
static int lflashSaveZoneLpts(LflashDev *dev, u32 magic, u16 *dst)
{
    const u32 *geomRow = dev->geomRow;
    LflashZone *zone = dev->zones;
    u32 zi, i;

    (void)magic;
    for (zi = 0; zi < geomRow[2]; zi++) {
        const u16 *lpt = zone->lpt;
        for (i = 0; i < geomRow[4]; i++)
            *dst++ = lpt[i];
        zone++;
    }
    return 0;
}

/*
 * 0x9f08 : serialise the zone free lists into the reboot summary image at imgBase,
 * without writing past end. Returns the total image size, or 0x80270112 if the
 * buffer is too small.
 */
static u32 lflashBuildRebootImage(LflashDev *dev, LflashZone *zones,
                                  void *imgBase, void *end)
{
    LflashRebootSummary *img = (LflashRebootSummary *)imgBase;
    const u32 *geomRow;
    u16 *cur = (u16 *)((u8 *)imgBase + 0x40);
    u32 zi;

    if ((u8 *)end < (u8 *)imgBase + 0x40)
        return 0x80270112;

    img->magic1   = 0x5c2f430b;
    geomRow       = dev->geomRow;
    img->lptStage = LFLASH_REBOOT_STAGE_ADDR;
    img->geomIndex = dev->geomIndex;
    img->magic2   = 0x78a4db53;
    img->lptWords = geomRow[4] * geomRow[2] * 2;

    for (zi = 0; zi < geomRow[2]; zi++) {
        LflashFreeNode *node;
        img->zoneFreeCount[zi] = zones->freeCount;
        if ((u8 *)end < (u8 *)cur + 8)
            return 0x80270112;
        *cur++ = (u16)zi;
        *cur++ = (u16)zones->freeCount;
        if ((u8 *)end < (u8 *)cur + zones->freeCount * 4)
            return 0x80270112;
        for (node = zones->freeHead; node != NULL; node = node->prev)
            *cur++ = node->block;
        zones++;
    }

    img->payloadLen = (u32)((u8 *)cur - ((u8 *)imgBase + 0x40));
    img->totalSize  = img->payloadLen + 0x40;
    img->checksum   = (u32)lflashSummaryChecksum((const u8 *)img);
    return img->totalSize;
}

/*
 * 0x839c : tear down the lflash layer for a reboot. Saves the zone LPTs, builds the
 * reboot summary image, hands it to LoadExecForKernel, then frees the per-zone LPT
 * pools, the scratch buffers and the zone-descriptor pool.
 */
static int lflashRebootTeardown(void)
{
    LflashDev *dev = &g_lflashDev;
    u32 total;

    lflashSaveZoneLpts(dev, LFLASH_REBOOT_LPT_MAGIC, (u16 *)LFLASH_REBOOT_STAGE_ADDR);
    total = lflashBuildRebootImage(dev, dev->zones, dev->dataBuf,
                                   (u8 *)dev->dataBuf + dev->unk08);
    LoadExecForKernel_DBD0CF1B(dev->dataBuf, (s32)total, (SceKernelRebootArgType)8);
    g_lfatfsRebootArg = dev->dataBuf;

    if (dev->geomRow[2] != 0) {
        LflashZone *zone = dev->zones;
        u32 i = 0;
        do {
            i++;
            if (zone->lpt != NULL) {
                sceKernelFreeFpl(dev->lptPool, zone->lpt);
                zone->lpt = NULL;
            }
            zone++;
        } while (i < dev->geomRow[2]);
    }
    sceKernelDeleteFpl(dev->lptPool);
    if (dev->unk18 != 0) {
        dev->unk18 = 0;
        dev->unk14 = 0;
        dev->spareBuf = NULL;
        dev->dataBuf = NULL;
    }
    if (dev->zones != NULL) {
        lflashFreeZonePool(dev);
        dev->zones = NULL;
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

/*
 * 0x2948 : start the "SceLfatfsAssign" mount thread. module_start passes its
 * own argc here; the thread is created only on an argument-less start (argc 0,
 * the normal cold boot). A start that carries a boot argument (argc 4) leaves
 * mounting to the caller and returns without creating the thread.
 */
static int lfatfsStartAssignThread(int argc)
{
    if (argc != 0)
        return 0;
    g_assignThreadId = sceKernelCreateThread("SceLfatfsAssign", lfatfsAssignThread,
                                             100, 1024, 0x100000, NULL);
    if (g_assignThreadId < 0)
        return g_assignThreadId;
    sceKernelStartThread(g_assignThreadId, 0, NULL);
    return 0;
}

/*
 * 0x355c : the "SceLfatfsAssign" thread body. It assigns the user-visible
 * "flashN:" mount points (with their "flashfatN:" FAT filesystem) onto the
 * "lflash0:0,N" block-device partitions. flash0: and flash1: are always
 * assigned; flash2: is assigned for the VSH, a game or an application, and
 * flash3: only on later hardware and only for the VSH (an application re-reads
 * the boot source instead). On any error the thread records -1 in
 * g_assignThreadId and exits. The thread never returns normally.
 */
static s32 lfatfsAssignThread(SceSize args, void *argp)
{
    int ret;
    int type;

    (void)args;
    (void)argp;

    ret = sceIoAssign("flash0:", "lflash0:0,0", "flashfat0:", 1, NULL, 0);
    if (ret < 0) {
        g_assignThreadId = -1;
        sceKernelExitDeleteThread(ret);
    }

    ret = sceIoAssign("flash1:", "lflash0:0,1", "flashfat1:", 0, NULL, 0);
    if (ret < 0) {
        g_assignThreadId = -1;
        sceKernelExitDeleteThread(ret);
    }

    type = sceKernelApplicationType();
    if (type == SCE_INIT_APPLICATION_VSH || type == SCE_INIT_APPLICATION_GAME
            || type == SCE_INIT_APPLICATION_APP) {
        ret = sceIoAssign("flash2:", "lflash0:0,2", "flashfat2:", 0, NULL, 0);
        if (ret < 0) {
            g_assignThreadId = -1;
            sceKernelExitDeleteThread(ret);
        }
    }

    if (sceSysregGetTachyonVersion() > 0x004FFFFF) {
        type = sceKernelApplicationType();
        if (type == SCE_INIT_APPLICATION_VSH) {
            ret = sceIoAssign("flash3:", "lflash0:0,3", "flashfat3:", 1, NULL, 0);
            if (ret < 0)
                pspBreak(0);        /* fatal: flash3: must assign here */
        } else if (type == SCE_INIT_APPLICATION_APP) {
            sceKernelBootFrom();
        }
    }

    g_assignThreadId = -1;
    sceKernelExitDeleteThread(0);
    return 0;   /* not reached */
}

/*
 * ---------------------------------------------------------------------------
 * Stubs to be reversed (see NOTES-lfatfs.md cluster plan).
 * ---------------------------------------------------------------------------
 */
/*
 * 0xacec : verify that the internal NAND carries a genuine lflash image. Scans
 * the first page of blocks 4..11 for the marker 0x6dc64a38 in the spare bytes
 * [8..11] (little-endian); from the matching page it reads a one-page pointer,
 * follows it to an 8-page region, MD5s the first 128 bytes and rejects the medium
 * when bytes [4..15] of the digest match the known blacklist value. Returns 0 when
 * the check passes (or when the pointer page is 0), -1 when it fails, or the
 * negative sceNand error when the lock could not be taken.
 */
/* Blacklisted genuineness digest, bytes [4..15] (retail .data+0x2f8). */
static const u8 g_lflashBlacklistMd5[12] = {
    0xfe, 0x8a, 0x69, 0x22, 0x1c, 0xd9, 0x56, 0x47, 0x7a, 0xeb, 0x7c, 0xca
};
/* Scratch buffers for the genuineness check (retail .data+0x6c0 / +0x8c0);
   declared word-aligned so the NAND page word can be read directly. */
static u32 g_lflashAuthPage[128];   /* one 512-byte page */
static u32 g_lflashAuthData[1024];  /* eight 512-byte pages */

int lfatfsAuthorize(void)
{
    u8 spare[512];
    u8 md5[16];
    int ppb;
    int ret;
    u32 page;
    int i;
    int found;

    ppb = sceNandGetPagesPerBlock();
    ret = sceNandLock(0);
    if (ret < 0)
        return ret;

    page = (u32)ppb * 4;                /* first page of block 4 */
    found = 0;
    for (i = 0; i < 8; i++) {
        ret = sceNandReadExtraOnly(page, spare, (u32)ppb);
        if (ret >= 0) {
            u32 tag = ((u32)spare[11] << 24) | ((u32)spare[10] << 16) |
                      ((u32)spare[9] << 8) | (u32)spare[8];
            if (tag == 0x6dc64a38) {
                found = 1;
                break;
            }
        }
        page += (u32)ppb;
    }
    if (!found)
        goto fail;

    if (sceNandReadPages(page, g_lflashAuthPage, NULL, 1) < 0)
        goto fail;

    page = (u32)(u16)g_lflashAuthPage[0] * (u32)ppb;
    if (page != 0) {
        if (sceNandReadPages(page, g_lflashAuthData, NULL, 8) < 0)
            goto fail;
        sceKernelUtilsMd5Digest((u8 *)g_lflashAuthData, 128, md5);
        if (memcmp(g_lflashBlacklistMd5, md5 + 4, 12) == 0)
            goto fail;
    }

    sceNandUnlock();
    return 0;

fail:
    sceNandUnlock();
    return -1;
}

/* sceLFatFs_driver_BED8D616 (NID 0xBED8D616) is the entry @0xacec. */
int sceLFatFs_driver_BED8D616(void) __attribute__((alias("lfatfsAuthorize")));
/*
 * Decimal parser for the "-x=NNN" option values (retail inlines this three
 * times inside lfatfsInitFs). Returns the parsed value, or -1 if a non-digit
 * is encountered; an empty string parses as 0.
 */
static int lfatfsParseCount(const char *s)
{
    int value = 0;

    while (*s != '\0') {
        unsigned int digit = (unsigned int)(u8)*s - '0';
        if (digit >= 10)
            return -1;
        value = value * 10 + (int)digit;
        s++;
    }
    return value;
}

/*
 * 0x05ec : parse the "-unit=/-node=/-buf=" counts, create the driver mutex and
 * the buffer VPL, then carve the per-unit (628 B), per-node (84 B) and
 * per-buffer (24 B descriptor + 512 B data) pools out of one VPL allocation and
 * thread them onto g_lfatfsFs. argv[0] is the fs name; options start at argv[1].
 */
static int lfatfsInitFs(int argc, char **argv)
{
    int unitCount = 4;
    int nodeCount = 40;
    int bufCount = 4;
    int i;
    int intr;
    SceSize total;
    void *block;
    LfatfsNode *node;
    LfatfsBuf *buf;
    u8 *data;

    for (i = 1; i < argc; i++) {
        char *arg = argv[i];
        if (strncmp(arg, "-unit=", 6) == 0) {
            if ((unitCount = lfatfsParseCount(arg + 6)) < 0)
                return 1;
        } else if (strncmp(arg, "-node=", 6) == 0) {
            if ((nodeCount = lfatfsParseCount(arg + 6)) < 0)
                return 1;
        } else if (strncmp(arg, "-buf=", 5) == 0) {
            if ((bufCount = lfatfsParseCount(arg + 5)) < 0)
                return 1;
        } else if (arg[0] != '\0') {
            return 1;   /* unrecognised, non-empty option */
        }
    }

    if (unitCount < 4 || nodeCount < 40 || bufCount < 4)
        return 1;

    total = (SceSize)(unitCount * 628 + nodeCount * 84 + bufCount * 536);

    g_mutex = sceKernelCreateMutex("SceLfatfsMutex", 0x901, 0, NULL);
    if (g_mutex <= 0)
        return 1;

    /* The VPL is created at twice the needed size and one block is carved out
       of it, so later growth has room; the alloc runs with interrupts off. */
    intr = sceKernelCpuSuspendIntr();
    g_vpl = sceKernelCreateVpl("SceLFatFs", 1, 0x101, total * 2, NULL);
    block = NULL;
    if (g_vpl > 0) {
        void *ptr = NULL;
        if (sceKernelTryAllocateVpl(g_vpl, total, &ptr) >= 0)
            block = ptr;
    }
    sceKernelCpuResumeIntr(intr);

    if (block == NULL) {
        sceKernelDeleteMutex(g_mutex);
        return 1;
    }

    /* Unit records: mark every one free. */
    g_lfatfsFs.unitCount = unitCount;
    g_lfatfsFs.units = (LfatfsUnit *)block;
    g_lfatfsFs.unitScan = (LfatfsUnit *)block;
    for (i = 0; i < unitCount; i++)
        g_lfatfsFs.units[i].flags = 0;

    /* Node records: singly-linked free list. */
    node = (LfatfsNode *)((u8 *)block + unitCount * 628);
    g_lfatfsFs.freeNodes = node;
    for (i = 0; i < nodeCount; i++)
        node[i].next = (i + 1 < nodeCount) ? &node[i + 1] : NULL;

    /* Buffer descriptors followed by their 512-byte data areas. */
    buf = (LfatfsBuf *)((u8 *)block + unitCount * 628 + nodeCount * 84);
    data = (u8 *)buf + bufCount * 24;
    g_lfatfsFs.bufList = buf;
    g_lfatfsFs.bufLru = buf;
    for (i = 0; i < bufCount; i++) {
        buf[i].next = (i + 1 < bufCount) ? &buf[i + 1] : NULL;
        buf[i].prev = (i == 0) ? NULL : &buf[i - 1];
        buf[i].bflags = 0;
        buf[i].sector = -1;
        buf[i].data = data + i * 512;
    }
    g_lfatfsFs.bufListTail = &buf[bufCount - 1];
    g_lfatfsFs.bufEnd = &buf[bufCount];

    return 0;
}
/* 0x8f48 : flush the lflash write-back cache, but only while a unit is mounted. */
static int lfatfsFlush(void)
{
    LflashDev *dev = &g_lflashDev;
    if (dev->mountCount != 0)
        return lflashFlush(dev);
    return 0;
}

/* 0x8f8c : return the reboot hand-off pointer set by lflashRebootTeardown. */
static int lfatfsGetUnk(void)
{
    return (int)g_lfatfsRebootArg;
}
/*
 * 0x0558 : flush every in-use unit's dirty FAT cache, then flush the shared
 * buffer pool. Used by the module teardown and by umount.
 */
static int lfatfsCloseAll(void)
{
    LfatfsFs *fs = &g_lfatfsFs;
    int i;

    for (i = 0; i < fs->unitCount; i++) {
        LfatfsUnit *unit = &fs->unitScan[i];
        if (unit->flags & 1)
            lfatfsFlushUnit(unit);
    }
    lfatfsFlush();
    return 0;
}

/*
 * ---------------------------------------------------------------------------
 * flashfat mount path and sector cache
 * ---------------------------------------------------------------------------
 */

/*
 * 0x3748 : read nSectors device sectors starting at the given sector of the
 * mounted block device into dst, seeking and reading on the lflash handle.
 */
static int lfatfsDevRead(LfatfsUnit *unit, void *dst, int sector, int nSectors)
{
    SceOff pos;

    if (sector < 0 || nSectors < 1)
        return SCE_ERROR_ERRNO_IO_ERROR;
    if ((s32)unit->devSectorCount < sector + nSectors)
        return SCE_ERROR_ERRNO_IO_ERROR;

    pos = sceIoLseek(unit->fd, (SceOff)sector << unit->devPageShift, SCE_SEEK_SET);
    if (pos < 0)
        return (int)pos;
    return sceIoRead(unit->fd, dst, (SceSize)nSectors << unit->devPageShift);
}

/*
 * 0x5d38 : move buffer b to the most-recently-used head of the LRU list and,
 * when out is non-NULL, hand it back through out.
 */
static int lfatfsBufTouch(LfatfsBuf **out, LfatfsBuf *b)
{
    LfatfsFs *fs = &g_lfatfsFs;

    if (out != NULL)
        *out = b;
    if (b->prev == NULL)
        return 0;                       /* already the head */
    if (b->next != NULL)
        b->next->prev = b->prev;
    else
        fs->bufListTail = b->prev;
    b->prev->next = b->next;
    b->next = fs->bufList;
    b->prev = NULL;
    fs->bufList->prev = b;
    fs->bufList = b;
    return 0;
}

/*
 * 0x390c : hand back, through out, the cache buffer holding the given 512-byte
 * sector of unit, reading it from the device on a miss. When doRead is clear
 * the reused buffer is left for the caller to overwrite.
 */
static int lfatfsBufGet(LfatfsBuf **out, LfatfsUnit *unit, int sector, int doRead)
{
    LfatfsFs  *fs = &g_lfatfsFs;
    LfatfsBuf *b;
    int span, ret, i;

    for (b = fs->bufList; b != NULL; b = b->next) {
        if (b->unit == unit && b->sector == sector)
            return lfatfsBufTouch(out, b);
    }

    b = fs->bufListTail;
    if (b == NULL)
        return SCE_ERROR_ERRNO_IO_ERROR;

    span = 9 - (int)unit->devPageShift;
    if (span >= 0) {
        /* a 512-byte cache block spans 2^span device sectors */
        if (b->bflags & 1)
            return SCE_ERROR_ERRNO_RESOURCE_UNAVAILABLE;
        b->bflags |= 1;
        b->sector = -1;
        if (doRead) {
            ret = lfatfsDevRead(unit, b->data, sector << span, 1 << span);
            if (ret < 0) {
                b->bflags &= ~1u;
                return ret;
            }
        }
        b->bflags &= ~1u;
        b->unit = unit;
        b->sector = sector;
        return lfatfsBufTouch(out, b);
    } else {
        /*
         * Device sector larger than 512 bytes (not used by the PSP lflash
         * device): one device sector spans n = 2^-span cache blocks, which
         * must be found as a contiguous run of descriptors before bufEnd.
         */
        int shift = -span;
        int n = 1 << shift;
        int base, count;
        LfatfsBuf *run;

        if (n <= 0)
            return SCE_ERROR_ERRNO_IO_ERROR;

        for (;;) {
            if (b < fs->bufEnd) {
                if (b->bflags & 1)
                    return SCE_ERROR_ERRNO_RESOURCE_UNAVAILABLE;
                count = 1;
                run = b + 1;
                while (count < n && run < fs->bufEnd) {
                    count++;
                    run++;
                }
                if (count == n)
                    break;
            }
            b = b->prev;
            if (b == NULL)
                return SCE_ERROR_ERRNO_IO_ERROR;
        }

        for (i = 0; i < n; i++) {
            b[i].sector = -1;
            b[i].bflags |= 1;
        }
        ret = 0;
        if (doRead)
            ret = lfatfsDevRead(unit, b->data, sector >> shift, 1);
        if (ret >= 0) {
            base = sector & ~(n - 1);
            for (i = 0; i < n; i++) {
                b[i].unit = unit;
                b[i].sector = base + i;
                lfatfsBufTouch((base + i) == sector ? out : NULL, &b[i]);
            }
        }
        for (i = 0; i < n; i++)
            b[i].bflags &= ~1u;
        return ret;
    }
}

/*
 * 0x3bb4 : copy len bytes starting at byteOffset of the mounted device into
 * dst, fetching each 512-byte block through the sector cache.
 */
static int lfatfsReadRange(LfatfsUnit *unit, int byteOffset, void *dst, int len)
{
    LfatfsBuf *buf;
    int sector = byteOffset >> 9;
    int off = byteOffset & 0x1ff;
    int ret, n;

    while (len > 0) {
        n = 512 - off;
        if (n > len)
            n = len;
        ret = lfatfsBufGet(&buf, unit, sector, 1);
        len -= n;
        if (ret < 0)
            return ret;
        memcpy(dst, (char *)buf->data + off, n);
        dst = (char *)dst + n;
        sector++;
        off = 0;
    }
    return 0;
}

/*
 * 0x5ca8 : query the lflash device geometry (ioctl 0x3d001) and record the
 * handle, capacity and sector size in the unit.
 */
static int lfatfsProbeGeometry(LfatfsUnit *unit)
{
    LflashDevInfo info;
    u32 devFlags;

    if (sceIoIoctl(unit->fd, LFLASH_IOCTL_GET_INFO, NULL, 0, &info, sizeof(info)) < 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    unit->devHandle      = info.unk10;
    unit->devSectorCount = info.sectorCount;
    unit->devPageSize    = info.pageSize;
    unit->devPageShift   = info.pageShift;
    /*
     * Retail also reads the word at +0x20 of the info block and raises the
     * read-only flag from its bit0; the lflash ioctl handler leaves that word
     * zero, so the flag is never set here in practice.
     */
    memcpy(&devFlags, &info.reserved20[0], sizeof(devFlags));
    unit->devFlags = devFlags;
    if (devFlags & 1)
        unit->flags |= 2;
    return 0;
}

/*
 * 0x3820 : write nSectors device sectors from src to the given sector of the
 * mounted block device. Refuses a read-only unit.
 */
static int lfatfsDevWrite(LfatfsUnit *unit, const void *src, int sector, int nSectors)
{
    SceOff pos;
    int ret;

    if (sector < 0 || nSectors < 1)
        return SCE_ERROR_ERRNO_IO_ERROR;
    if ((s32)unit->devSectorCount < sector + nSectors)
        return SCE_ERROR_ERRNO_IO_ERROR;
    if (unit->flags & 2)
        return SCE_ERROR_ERRNO_READ_ONLY;

    pos = sceIoLseek(unit->fd, (SceOff)sector << unit->devPageShift, SCE_SEEK_SET);
    if (pos < 0)
        return (int)pos;
    ret = sceIoWrite(unit->fd, src, (SceSize)nSectors << unit->devPageShift);
    return (ret < 0) ? ret : 0;
}

/*
 * 0x2afc : write len bytes from src to byteOffset of the mounted device,
 * staging each 512-byte block through the sector cache and writing it straight
 * back to the device (write-through). A NULL src zero-fills the range. A block
 * is read from the device first only when the write does not cover it whole.
 */
static int lfatfsWriteRange(LfatfsUnit *unit, int byteOffset, const void *src, int len)
{
    LfatfsBuf *buf;
    int span = 9 - (int)unit->devPageShift;
    int ret, n, doRead;

    if (span >= 0) {
        int sector = byteOffset >> 9;
        int off = byteOffset & 0x1ff;

        while (len > 0) {
            n = 512 - off;
            if (n > len)
                n = len;
            doRead = (off != 0) || (n < 512);
            ret = lfatfsBufGet(&buf, unit, sector, doRead);
            if (ret < 0)
                return ret;
            if (src != NULL) {
                memcpy((char *)buf->data + off, src, n);
                src = (const char *)src + n;
            } else {
                bzero((char *)buf->data + off, n);
            }
            ret = lfatfsDevWrite(unit, buf->data, sector << span, 1 << span);
            len -= n;
            off = 0;
            sector++;
            if (ret < 0)
                return ret;
        }
        return 0;
    } else {
        /* device sector larger than 512 bytes: not used by the PSP lflash */
        int shift = -span;
        u32 pageSize = unit->devPageSize;
        int sector = (int)((u32)byteOffset >> unit->devPageShift);
        int off = byteOffset & (int)(pageSize - 1);

        while (len > 0) {
            n = (int)pageSize - off;
            if (n > len)
                n = len;
            doRead = (off != 0) || ((u32)n < pageSize);
            ret = lfatfsBufGet(&buf, unit, sector << shift, doRead);
            if (ret < 0)
                return ret;
            if (src != NULL) {
                memcpy((char *)buf->data + off, src, n);
                src = (const char *)src + n;
            } else {
                bzero((char *)buf->data + off, n);
            }
            ret = lfatfsDevWrite(unit, buf->data, sector, 1);
            len -= n;
            off = 0;
            sector++;
            if (ret < 0)
                return ret;
        }
        return 0;
    }
}

/*
 * 0x0d3c : flush a unit's dirty FAT-sector cache back to the device. When the
 * unit is mounted the cached sector is written to every FAT copy; otherwise it
 * is written to the single copy selected by unk50. Clears the dirty bit.
 */
static int lfatfsFlushUnit(LfatfsUnit *unit)
{
    int ret;
    u32 sector;

    if (!(unit->flags & 4))             /* FAT cache not dirty */
        return 0;
    if (unit->fatCacheSector < 0)
        return 0;

    if (unit->flags & 8) {
        /* mounted: write the cached sector to each FAT copy, last to first */
        sector = (u32)unit->fatCacheSector + unit->fatSize * (unit->numFats - 1);
        while (sector >= unit->rsvdSecCnt) {
            ret = lfatfsWriteRange(unit, (int)(sector << unit->sectorShift),
                                   unit->fatCache, 512);
            if (ret < 0)
                return ret;
            sector -= unit->fatSize;
        }
    } else {
        sector = (u32)unit->fatCacheSector + unit->fatSize * unit->unk50;
        ret = lfatfsWriteRange(unit, (int)(sector << unit->sectorShift),
                               unit->fatCache, 512);
        if (ret < 0)
            return ret;
    }

    unit->flags &= ~4u;
    return 0;
}

/* returns log2(x) when x is a non-zero power of two, otherwise -1 */
static int lfatfsPow2Log2(u32 x)
{
    int e;

    if (x == 0)
        return -1;
    e = 31 - __builtin_clz(x);
    return (x == (1u << e)) ? e : -1;
}

/* arguments handed to the mount worker through sceKernelExtendKernelStack */
typedef struct {
    SceIoIob   *iob;
    const char *blockDev;
    const char *fs;
    int         mode;
    void       *unk1;
    int         unk2;
} LfatfsMountArg;

/*
 * 0x568c : the mount worker, run on an extended kernel stack. It opens the
 * block device, reads and validates the FAT12/16 BPB, derives the on-disk
 * geometry into the unit and preloads the first FAT sector.
 */
static s32 lfatfsMountWorker(void *argp)
{
    LfatfsMountArg *arg = (LfatfsMountArg *)argp;
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    int    index, openFlags, writable, ret, err;
    int    shift, cshift;
    u16    bytesPerSector, rsvdSecCnt, rootEntCnt, totSec16, fatSz16, sig;
    u8     secPerClus, numFats;
    u32    totalSectors, fatSize, scaledCap;
    u32    rootDirSector, dataStartSector, clusterCount, maxEntries;

    index = arg->iob->i_unit;
    if (index < 0 || index >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[index];
    if (unit->flags & 1)
        return SCE_ERROR_ERRNO_DEVICE_BUSY;

    bzero(unit, sizeof(*unit));
    unit->nameMode = 2;

    openFlags = 0x04000000 | ((arg->mode & 1) ? 1 : 3);
    writable  = (openFlags & 2) != 0;
    unit->fd  = sceIoOpen(arg->fs, openFlags, 0);
    if (!writable)
        unit->flags |= 2;
    if (unit->fd < 0)
        return unit->fd;

    ret = lfatfsProbeGeometry(unit);
    if (ret < 0) { err = ret; goto fail; }

    ret = lfatfsReadRange(unit, 11, &bytesPerSector, 2); if (ret < 0) { err = ret; goto fail; }
    ret = lfatfsReadRange(unit, 13, &secPerClus, 1);     if (ret < 0) { err = ret; goto fail; }
    ret = lfatfsReadRange(unit, 14, &rsvdSecCnt, 2);     if (ret < 0) { err = ret; goto fail; }
    ret = lfatfsReadRange(unit, 16, &numFats, 1);        if (ret < 0) { err = ret; goto fail; }
    ret = lfatfsReadRange(unit, 17, &rootEntCnt, 2);     if (ret < 0) { err = ret; goto fail; }
    ret = lfatfsReadRange(unit, 19, &totSec16, 2);       if (ret < 0) { err = ret; goto fail; }
    ret = lfatfsReadRange(unit, 22, &fatSz16, 2);        if (ret < 0) { err = ret; goto fail; }

    err = SCE_ERROR_ERRNO_IO_ERROR;

    shift = lfatfsPow2Log2(bytesPerSector);
    if ((u32)(shift - 9) >= 4)                /* 512, 1024, 2048 or 4096 only */
        goto fail;
    unit->bytesPerSector = bytesPerSector;
    unit->sectorShift    = shift;

    cshift = lfatfsPow2Log2(secPerClus);
    if ((u32)cshift >= 8)                     /* 1..128 sectors per cluster */
        goto fail;
    unit->clusterBytes = (u32)secPerClus << shift;
    unit->secPerClus   = secPerClus;

    if (rsvdSecCnt == 0)
        goto fail;
    if (numFats < 2)
        goto fail;
    unit->numFats    = numFats;
    unit->rootEntCnt = rootEntCnt;

    if (totSec16 != 0) {
        totalSectors = totSec16;
    } else {
        ret = lfatfsReadRange(unit, 32, &totalSectors, 4);
        if (ret < 0) { err = ret; goto fail; }
    }

    /* the volume must fit the device (converting between sector sizes) */
    if ((int)unit->sectorShift >= (int)unit->devPageShift)
        scaledCap = unit->devSectorCount >> (unit->sectorShift - unit->devPageShift);
    else
        scaledCap = unit->devSectorCount << (unit->devPageShift - unit->sectorShift);
    err = SCE_ERROR_ERRNO_IO_ERROR;
    if (scaledCap < totalSectors)
        goto fail;

    if (fatSz16 != 0) {
        fatSize = fatSz16;
    } else {
        ret = lfatfsReadRange(unit, 36, &fatSize, 4);
        if (ret < 0) { err = ret; goto fail; }
    }
    unit->fatSize = fatSize;

    unit->flags |= 8;

    ret = lfatfsReadRange(unit, bytesPerSector - 2, &sig, 2);
    if (ret < 0) { err = ret; goto fail; }
    err = SCE_ERROR_ERRNO_IO_ERROR;
    if (sig != 0xaa55)
        goto fail;

    unit->rsvdSecCnt    = rsvdSecCnt;
    rootDirSector       = rsvdSecCnt + fatSize * numFats;
    unit->rootDirSector = rootDirSector;
    dataStartSector     = rootDirSector + (((u32)rootEntCnt << 5) >> shift);
    unit->dataStartSector = dataStartSector;
    clusterCount        = (totalSectors - dataStartSector) / secPerClus;

    unit->unk5c = -1;
    unit->unk60 = 2;

    if (clusterCount < 4085u) {
        unit->fatType = 0xfff;                /* FAT12 */
    } else if (clusterCount > 0xfff4u) {
        goto fail;                             /* FAT32 is not supported */
    } else {
        unit->fatType = 0xffff;               /* FAT16 */
    }

    if (unit->fatType == 0xfff)
        maxEntries = ((fatSize << shift) * 2) / 3;
    else
        maxEntries = (fatSize << shift) / 2;
    unit->maxCluster = (clusterCount < maxEntries) ? clusterCount : maxEntries;

    if (bytesPerSector == 512) {
        ret = lfatfsReadRange(unit, (int)((u32)rsvdSecCnt << shift), unit->fatCache, 512);
        if (ret < 0) { err = ret; goto fail; }
        unit->fatCacheSector = rsvdSecCnt;
    } else {
        unit->fatCacheSector = -1;
    }

    unit->flags |= writable ? 0x11 : 0x01;
    return 0;

fail:
    sceIoClose(unit->fd);
    return err;
}

/*
 * ---------------------------------------------------------------------------
 * flashfat FAT access and file read path
 * ---------------------------------------------------------------------------
 */

/*
 * 0x3c74 : make sure the given FAT-relative sector is the one held in the
 * unit's 512-byte FAT cache, flushing a pending dirty cache first.
 */
static int lfatfsLoadFatSector(LfatfsUnit *unit, int sector)
{
    int ret;

    if (sector == unit->fatCacheSector)
        return 0;
    ret = lfatfsFlushUnit(unit);
    if (ret < 0)
        return ret;
    unit->fatCacheSector = -1;
    ret = lfatfsReadRange(unit, sector << unit->sectorShift, unit->fatCache, 512);
    if (ret < 0)
        return ret;
    unit->fatCacheSector = sector;
    return 0;
}

/*
 * 0x2e94 : read count bytes at byteOffset from the FAT that starts at
 * fatSector. With 512-byte sectors a FAT12 entry can straddle a sector
 * boundary, so the read is served from the single-sector FAT cache; larger
 * device sectors read straight through the buffer cache.
 */
static int lfatfsReadFat(LfatfsUnit *unit, int fatSector, int byteOffset, void *dst, int count)
{
    int sector, off, n, ret;

    if (unit->bytesPerSector != 512)
        return lfatfsReadRange(unit, (fatSector << unit->sectorShift) + byteOffset, dst, count);

    sector = fatSector + (byteOffset >> 9);
    if (count <= 0)
        return count;
    off = byteOffset & 0x1ff;
    while (count > 0) {
        n = 512 - off;
        if (count < n)
            n = count;
        ret = lfatfsLoadFatSector(unit, sector);
        if (ret < 0)
            return ret;
        memcpy(dst, &unit->fatCache[off], n);
        count -= n;
        dst = (u8 *)dst + n;
        sector++;
        off = 0;
    }
    return 0;
}

/*
 * 0xe3c : read the FAT entry for cluster, handling both the FAT12 (half-byte
 * packed) and FAT16 layouts. Returns the next cluster / end marker, or an
 * error for an out-of-range cluster.
 */
static int lfatfsReadFatEntry(LfatfsUnit *unit, int cluster)
{
    u8  buf[4];
    int ret, e;

    if (cluster < 2 || cluster >= (int)unit->maxCluster)
        return SCE_ERROR_ERRNO_IO_ERROR;

    if (unit->fatType == 0xfff) {
        /* FAT12 : 12 bits per entry, three bytes per two clusters */
        ret = lfatfsReadFat(unit, (int)unit->rsvdSecCnt, cluster + (cluster >> 1), buf, 2);
        if (ret < 0)
            return ret;
        if (cluster & 1)
            e = (buf[1] << 4) | (buf[0] >> 4);
        else
            e = buf[0] | ((buf[1] & 0xf) << 8);
        return e & (int)unit->fatType;
    } else if (unit->fatType == 0xffff) {
        /* FAT16 : two little-endian bytes per entry */
        ret = lfatfsReadFat(unit, (int)unit->rsvdSecCnt, cluster << 1, buf, 2);
        if (ret < 0)
            return ret;
        return (buf[0] | (buf[1] << 8)) & (int)unit->fatType;
    }
    return -1;
}

/*
 * 0x2f88 : advance node->currentCluster / node->clusterOff so that clusterOff
 * is the byte offset of node->position inside the current cluster, walking the
 * FAT chain across cluster boundaries. dirFlag treats a zero start cluster as
 * an empty directory.
 */
static int lfatfsChainWalk(LfatfsNode *node, int dirFlag)
{
    LfatfsUnit *unit = node->unit;
    int next;

    if (dirFlag && node->startCluster == 0)
        return 0;
    if (node->currentCluster <= 0) {
        node->clusterOff = node->position;
        node->currentCluster = (s32)node->startCluster;
    }
    while (node->clusterOff >= unit->clusterBytes) {
        next = lfatfsReadFatEntry(unit, node->currentCluster);
        if ((s32)((u32)next | ~unit->fatType) >= -10)
            return SCE_ERROR_ERRNO_IO_ERROR;        /* no next cluster */
        node->currentCluster = next;
        node->clusterOff -= unit->clusterBytes;
    }
    return 0;
}

/*
 * 0x2d00 : read count bytes at the given byte offset inside a cluster into dst.
 * cluster 0 is the fixed root-directory region (whose first 64 bytes are the
 * synthetic "."/".." entries built by the read worker). Whole aligned device
 * pages go straight to the block device; everything else goes through the
 * buffer cache.
 */
static int lfatfsReadData(LfatfsUnit *unit, int cluster, int offset, void *dst, int count)
{
    u32 baseSector;
    int ret;

    if (cluster == 0) {
        if (offset - 64 < 0)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        offset -= 64;
        return lfatfsReadRange(unit, (int)(unit->rootDirSector << unit->sectorShift) + offset,
                               dst, count);
    }
    if ((int)unit->clusterBytes < offset + count)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    baseSector = unit->dataStartSector + (u32)(cluster - 2) * unit->secPerClus;

    if (dst == NULL || unit->devPageSize != unit->bytesPerSector
        || count < (int)unit->clusterBytes || ((u32)dst & 3) != 0)
        return lfatfsReadRange(unit, (int)(baseSector << unit->sectorShift) + offset, dst, count);

    /* aligned fast path: unaligned head through the cache, whole device pages
       straight from the block device, trailing bytes through the cache */
    {
        u32 mask = unit->bytesPerSector - 1;
        u32 headMisalign = (u32)offset & mask;
        int pages, bytes;

        if (headMisalign != 0) {
            int head = (int)(unit->bytesPerSector - headMisalign);
            if (count < head)
                head = count;
            if (head > 0) {
                ret = lfatfsReadRange(unit, (int)(baseSector << unit->sectorShift) + offset,
                                      dst, head);
                if (ret <= 0)
                    return ret;
                count -= ret;
                baseSector += 1;
                offset += ret;
                dst = (u8 *)dst + ret;
            }
        }
        pages = count >> unit->devPageShift;
        if (pages > 0) {
            ret = lfatfsDevRead(unit, dst, (int)baseSector, pages);
            if (ret < 0)
                return ret;
            bytes = pages << unit->devPageShift;
            baseSector += (u32)pages;
            count -= bytes;
            offset += bytes;
            dst = (u8 *)dst + bytes;
        }
        if (count > 0)
            return lfatfsReadRange(unit, (int)(baseSector << unit->sectorShift) + offset,
                                   dst, count);
        return 0;
    }
}

/*
 * 0x147c : copy size bytes from the current file position into dst, crossing
 * cluster boundaries as needed, and advance the handle.
 *
 * Directory reads (dirFlag != 0) of the root directory are special: the root
 * (startCluster == rootCluster, i.e. 0) has no on-disk "."/".." entries, so
 * this function presents a 64-byte synthetic pair ahead of its real entries.
 * The root's real entries, which live in the fixed root-directory region
 * rather than the cluster-addressed data area, are read by absolute logical
 * offset (lfatfsReadData cluster 0) instead of by walking a FAT chain.
 */
static int lfatfsReadReal(LfatfsNode *node, void *dst, int size, int dirFlag)
{
    LfatfsUnit *unit;
    int total = 0, ret, avail, n, left;

    if (size <= 0)
        return 0;
    unit = node->unit;

    while (size > 0) {
        if (dirFlag && node->startCluster == unit->rootCluster)
            avail = (int)node->fileSize + 64 - (int)node->position;  /* +"."/".." */
        else
            avail = (int)node->fileSize - (int)node->position;
        n = size;
        if (avail < n) {
            if (avail <= 0)
                break;
            n = avail;
        }

        if (dirFlag && node->startCluster == unit->rootCluster) {
            /* the root directory is read one 32-byte entry at a time */
            if (n != 32)
                break;

            if ((int)node->position < 64) {
                /* synthesise the root's "." (position 0) and ".." (32) */
                u8 *d = (u8 *)dst;
                int clusters;
                u32 bytes;

                bzero(d, 32);
                memset(d, ' ', 11);
                d[11] = 0x10;                       /* ATTR_DIRECTORY */
                if (node->startCluster == 0) {
                    bytes = unit->rootEntCnt << 5;
                } else {
                    int cl = (int)node->startCluster;

                    clusters = 0;
                    while ((s32)((u32)cl | ~unit->fatType) < -10) {
                        cl = lfatfsReadFatEntry(unit, cl);
                        clusters++;
                    }
                    bytes = (u32)clusters * unit->clusterBytes;
                }
                node->fileSize = bytes;
                d[28] = (u8)bytes;
                d[29] = (u8)(bytes >> 8);
                d[30] = (u8)(bytes >> 16);
                d[31] = (u8)(bytes >> 24);
                d[0] = '.';
                if ((int)node->position > 0)
                    d[1] = '.';
                node->position += 32;
                return 32;
            }

            /* real root entries, addressed from logical offset 64 upward */
            ret = lfatfsReadData(unit, 0, (int)node->position, dst, n);
            if (ret < 0)
                return ret;
            node->position += (u32)n;
            total += n;
            dst = (u8 *)dst + n;
            size -= n;
            continue;
        }

        ret = lfatfsChainWalk(node, dirFlag);
        if (ret < 0)
            return ret;
        left = (int)unit->clusterBytes - (int)node->clusterOff;
        if (left < n)
            n = left;
        ret = lfatfsReadData(unit, node->currentCluster, (int)node->clusterOff, dst, n);
        if (ret < 0)
            return ret;
        node->clusterOff += (u32)n;
        node->position += (u32)n;
        total += n;
        dst = (u8 *)dst + n;
        size -= n;
    }
    return total;
}

/*
 * 0x29c8 : take the power lock and the driver mutex. Returns 0 holding both,
 * or the mutex error holding neither.
 */
static int lfatfsLockPower(void)
{
    int ret;

    sceKernelPowerLock(0);
    ret = sceKernelLockMutex(g_mutex, 1, 0);
    if (ret != 0)
        sceKernelPowerUnlock(0);
    return ret;
}

/* arguments handed to the read worker through sceKernelExtendKernelStack */
typedef struct {
    SceIoIob *iob;      /* +0x00 */
    void     *data;     /* +0x04 */
    int       size;     /* +0x08 */
} LfatfsReadArg;

/* 0x3384 : unpack the read request and run it on the extended kernel stack */
static s32 lfatfsReadWorker(void *argp)
{
    LfatfsReadArg *arg = (LfatfsReadArg *)argp;

    return lfatfsReadReal((LfatfsNode *)arg->iob->i_private, arg->data, arg->size, 0);
}

/*
 * flashfat path resolution (retail 0x0090..0x0550, 0x67dc, 0x3ce4) and its leaf
 * helpers.  A mounted volume's directory tree is walked from a path, a node
 * (84-byte LfatfsNode) is claimed for the located file, and the 32-byte FAT
 * directory entry plus its on-disk location are copied into it.
 *
 * Names are matched in one of two modes (unit->nameMode): mode 1 compares
 * generated 8.3 short names; the default mode 2 reassembles VFAT long-file-name
 * (LFN) entries and compares them in a single-byte compare charset.
 */

/* retail .data+0x33c : scratch for one reassembled LFN wide name. */
static u8 g_lfnScratch[256];

/*
 * 0x16c0 : claim a node from the free list for an open file on a unit, seed its
 * current/start cluster and link it at the head of the manager's active list.
 */
static LfatfsNode *lfatfsAllocNode(LfatfsUnit *unit, u32 cluster)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsNode *node = fs->freeNodes;
    LfatfsNode *oldHead;

    if (node == NULL)
        return NULL;
    fs->freeNodes = node->next;
    bzero(node, sizeof(*node));
    oldHead = fs->activeHead;
    node->unit = unit;
    unit->openCount++;
    node->prev = oldHead;
    node->startCluster = cluster;
    node->currentCluster = (s32)cluster;
    if (oldHead == NULL)
        fs->activeTail = node;
    else
        oldHead->next = node;
    fs->activeHead = node;
    node->next = NULL;
    return node;
}

/*
 * 0x175c : unlink a node from the active list, drop the unit's open count and
 * return the node to the free list.
 */
static void lfatfsFreeNode(LfatfsNode *node)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsNode *next;

    if (node == NULL)
        return;
    next = node->next;
    node->unit->openCount--;
    if (next != NULL)
        next->prev = node->prev;
    else
        fs->activeHead = node->prev;
    if (node->prev != NULL)
        node->prev->next = next;
    else
        fs->activeTail = next;
    node->next = fs->freeNodes;
    fs->freeNodes = node;
}

/*
 * 0x3040 : copy up to countBytes of a UTF-16LE source into out[] as a run of
 * 16-bit compare characters.  Returns -1 when the unit is in 8.3-only mode, or
 * (mode 2) when a source character will not fit a single byte; 0 when a NUL
 * terminator was copied; otherwise the number of bytes consumed.
 */
static int lfatfsConvChars(LfatfsUnit *unit, u8 *out, const u8 *src, int countBytes)
{
    int i;

    if (unit->nameMode == 1)
        return -1;
    for (i = 0; i < countBytes; i += 2) {
        u32 c = src[0] | ((u32)src[1] << 8);

        if (unit->nameMode == 2 && (c & 0xff00) != 0)
            return -1;
        out[1] = (u8)(c >> 8);
        out[0] = (u8)c;
        src += 2;
        if ((c & 0xffff) == 0)
            return 0;
        out += 2;
    }
    return countBytes;
}

/*
 * 0x18a4 : reassemble one VFAT long-file-name entry into the wide-name scratch.
 * The 13 UTF-16 characters live at entry offsets 1 (5), 14 (6) and 28 (2); the
 * sequence number (entry[0] & 0x3f) places them at scratch + 26*(seq-1).  The
 * name checksum at entry[13] is adopted on the last entry (bit 0x40) and must
 * match on the others.  Returns the checksum, or -1 on a malformed entry.
 */
static int lfatfsLfnReassemble(LfatfsUnit *unit, u8 *scratch, const u8 *entry, int cksum)
{
    int seq = entry[0] & 0x3f;
    int off;
    int n;

    if (seq < 1 || seq >= 10)
        return -1;
    if (entry[0] & 0x40)
        cksum = entry[13];
    else if (entry[13] != cksum)
        return -1;

    off = 26 * (seq - 1);
    n = lfatfsConvChars(unit, scratch + off, entry + 1, 10);
    if (n < 0)
        return -1;
    off += n;
    if (n == 0)
        return cksum;
    n = lfatfsConvChars(unit, scratch + off, entry + 14, 12);
    if (n < 0)
        return -1;
    off += n;
    if (n == 0)
        return cksum;
    n = lfatfsConvChars(unit, scratch + off, entry + 28, 4);
    if (n < 0)
        return -1;
    return cksum;
}

/*
 * 0x17c4 : convert the reassembled wide name in the scratch buffer, in place,
 * into the single-byte compare string used to match a path component.  Mode 2
 * keeps the low byte (or '?' for a wide character); other non-8.3 modes run
 * each character through the unit's charset converter.
 */
static void lfatfsNameBuild(LfatfsUnit *unit, u8 *scratch)
{
    u8       *dst = scratch;
    const u8 *src = scratch;

    if (unit->nameMode == 1) {
        scratch[0] = 0;
        return;
    }
    for (;;) {
        u32 c = src[0] | ((u32)src[1] << 8);

        if (c == 0)
            break;
        if (unit->nameMode == 2) {
            *dst++ = (c & 0xff00) ? (u8)'?' : (u8)c;
        } else {
            int conv = unit->charConv((u16)c);

            if (conv & 0xff00)
                *dst++ = (u8)(conv >> 8);
            *dst++ = (u8)conv;
        }
        src += 2;
    }
    *dst = 0;
}

/*
 * 0x19d0 : compare a built compare-name against one path component (delimited
 * by '/' or NUL).  Returns the pointer to that delimiter on an exact match, or
 * NULL otherwise.
 */
static const char *lfatfsNameCompare(const char *built, const char *path)
{
    while (*built != '\0') {
        if (*path == '\0' || *path == '/' || *built != *path)
            return NULL;
        built++;
        path++;
    }
    if (*path == '/' || *path == '\0')
        return path;
    return NULL;
}

/*
 * 0x1410 : compare an 11-byte generated 8.3 name (8 name + 3 extension) against
 * a directory entry's raw name field.  Returns 1 on a match, 0 otherwise.
 */
static int lfatfsNameMatch(const u8 *shortName, const u8 *entryName)
{
    int i;

    /*
     * Retail reads the generated name unsigned (lbu) but the on-disk entry
     * name sign-extended (lb), so any entry byte >= 0x80 compares as negative
     * and can never match the (always non-negative) generated byte.  Preserve
     * that quirk by sign-extending the entry side of the comparison.
     */
    for (i = 0; i < 8; i++)
        if ((int)shortName[i] != (int)(signed char)entryName[i])
            return 0;
    for (i = 8; i < 11; i++)
        if ((int)shortName[i] != (int)(signed char)entryName[i])
            return 0;
    return 1;
}

/*
 * Classify one character through the retail short-name map (g_shortNameMap,
 * .data+0x50) and return its mapped byte.  *cls receives:
 *   -1 : illegal in any short name  -> the whole component is rejected
 *    0 : copied through as the returned byte
 *    1 : illegal in 8.3            -> replace with '_'
 *    2 : space or dot             -> dropped
 *    3 : a letter that was up-cased
 * Control characters below 0x20 map to 0 in retail, i.e. they are rejected.
 */
static int lfatfsShortChar(u8 c, int *cls)
{
    u8 m;

    if (c < 0x20) { *cls = -1; return c; }
    m = g_shortNameMap[c - 0x20];
    if (m == 0)      *cls = -1;
    else if (m == 1) *cls = 1;
    else if (m == 2) *cls = 2;
    else if (m != c) *cls = 3;
    else             *cls = 0;
    return m;
}

/*
 * 0x0f24 : classify one path component and build its 11-byte 8.3 short name.
 * Returns 0 for an all-dots-or-spaces component (or, with tildeNum >= 2, any
 * name needing disambiguation); 1 when the component is already a plain 8.3
 * name (and for "." / ".." when tildeNum < 2); 2 when it is a valid 8.3 name
 * but a letter had to be up-cased; 3 when it holds a character no 8.3 name can
 * represent.  When flag is non-zero the attribute byte at dst[11] is cleared.
 */

static int lfatfsMakeShortName(const char *src, u8 *dst, int tildeNum, int flag)
{
    int len, i, dotPos = -1, kind = 1, k, cls;
    u8 m;

    memset(dst, ' ', 11);
    if (flag != 0)
        dst[11] = 0;   /* flag != 0: also clear the attribute byte at dst[11] */

    for (len = 0; src[len] != '\0' && src[len] != '/'; len++)
        ;
    /* "." and ".." are legal names that resolve to themselves */
    if (len == 1 && src[0] == '.') {
        dst[0] = '.';
        return (tildeNum < 2) ? 1 : 0;
    }
    if (len == 2 && src[0] == '.' && src[1] == '.') {
        dst[0] = dst[1] = '.';
        return (tildeNum < 2) ? 1 : 0;
    }
    /* a component built only of dots and spaces has no name */
    for (i = 0; i < len && (src[i] == '.' || src[i] == ' '); i++)
        ;
    if (i == len)
        return 0;
    /* reject the component outright if it carries a character illegal in a name */
    for (i = 0; i < len; i++) {
        lfatfsShortChar((u8)src[i], &cls);
        if (cls < 0)
            return 0;
    }

    for (i = 0; i < len; i++)
        if (src[i] == '.')
            dotPos = i;

    /* base name: the characters before the last dot (or the whole component) */
    k = 0;
    for (i = 0; i < (dotPos < 0 ? len : dotPos); i++) {
        m = (u8)lfatfsShortChar((u8)src[i], &cls);
        if (cls == 2) { kind = 3; continue; }           /* drop space / dot */
        if (k >= 8) { kind = 3; break; }
        if (cls == 1) { dst[k++] = '_'; kind = 3; continue; }
        if (cls == 3 && kind != 3) kind = 2;            /* letter up-cased */
        dst[k++] = m;
    }
    /* extension: the characters after the last dot */
    if (dotPos >= 0) {
        k = 0;
        for (i = dotPos + 1; i < len; i++) {
            m = (u8)lfatfsShortChar((u8)src[i], &cls);
            if (cls == 2) { kind = 3; continue; }
            if (k >= 3) { kind = 3; break; }
            if (cls == 1) { dst[8 + k++] = '_'; kind = 3; continue; }
            if (cls == 3 && kind != 3) kind = 2;
            dst[8 + k++] = m;
        }
    }

    if (dst[0] == ' ')
        dst[0] = '_';       /* an empty base name becomes "_" */
    if (dst[0] == 0xe5)
        dst[0] = 0x05;      /* escape the 0xE5 deleted-entry marker */

    if (kind != 3)
        return (tildeNum < 2) ? kind : 0;
    if (tildeNum == 0)
        return 3;
    /* build a "~<tildeNum>" disambiguation tail (used only by the create path):
       the "~<n>" is placed right after the significant 8.3 base characters,
       truncating the base so the whole thing still ends within the 8-char field. */
    {
        char tail[12];
        int t = 0, n = tildeNum, j, base;

        do { tail[t++] = (char)('0' + n % 10); n /= 10; } while (n);
        base = 8 - (t + 1);
        if (base < 0)
            return 0;                       /* number too large to fit */
        for (j = 0; j < base; j++)
            if (dst[j] == ' ') { base = j; break; }
        dst[base] = '~';
        for (j = 0; j < t; j++)
            dst[base + 1 + j] = (u8)tail[t - 1 - j];
        return 3;
    }
}

/*
 * 0x0090 : walk a path through the directory tree starting at dirCluster,
 * component by component, returning the located 32-byte FAT entry.  On success
 * returns >= 0 with the entry copied to outEntry and its on-disk location in
 * *outCluster / *outOffset / *outIndex; otherwise a negative SCE error.  When
 * the final component is absent, *outIndex receives the containing directory's
 * cluster (so a create can target it) and FILE_NOT_FOUND is returned.
 *
 * Names are matched either as generated 8.3 short names (unit->nameMode == 1)
 * or, by default, by reassembling VFAT long names and comparing them; the LFN
 * pass falls through to an 8.3 pass for files that carry only a short name.
 */
static int lfatfsWalkDir(SceIoIob *iob, u8 *outEntry, LfatfsUnit *unit,
                         const char *path, u32 dirCluster,
                         u32 *outCluster, u32 *outOffset, u32 *outIndex)
{
    LfatfsNode *node;
    u8   entry[32];
    u8   shortName[12];
    int  ret, lfnCksum = -1, level;

    node = lfatfsAllocNode(unit, dirCluster);
    if (node == NULL)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;

    /* directory byte length drives the end-of-scan test in lfatfsReadReal */
    if (node->startCluster == 0) {
        node->fileSize = unit->rootEntCnt << 5;
    } else if ((s32)((u32)node->startCluster | ~unit->fatType) < -10) {
        int cl = (int)node->startCluster;
        int clusters = 0;

        do {
            cl = lfatfsReadFatEntry(unit, cl);
            clusters++;
        } while ((s32)((u32)cl | ~unit->fatType) < -10);
        node->fileSize = (u32)clusters * unit->clusterBytes;
    } else {
        node->fileSize = 0;
    }

    if (unit->nameMode != 1) {
        /* VFAT long-name pass */
        for (;;) {
            ret = lfatfsReadReal(node, entry, 32, 1);
            if (ret < 0)
                goto out;
            if (ret < 32 || entry[0] == 0)
                break;
            if (entry[0] == 0xe5) { lfnCksum = -1; continue; }
            if (entry[11] == 0x0f) {                /* long-name fragment */
                if (lfnCksum == -1)
                    bzero(g_lfnScratch, 256);
                lfnCksum = lfatfsLfnReassemble(unit, g_lfnScratch, entry, lfnCksum);
                continue;
            }
            if (entry[11] & 0x08) { lfnCksum = -1; continue; }   /* volume label */
            {
                int i, cs = 0;

                for (i = 0; i < 11; i++)
                    cs = ((((cs & 1) << 7) | (cs >> 1)) + entry[i]) & 0xff;
                if (cs != lfnCksum) { lfnCksum = -1; continue; }
            }
            lfatfsNameBuild(unit, g_lfnScratch);
            {
                const char *end = lfatfsNameCompare((const char *)g_lfnScratch, path);

                if (end == NULL) { lfnCksum = -1; continue; }
                path = end;
                goto found;
            }
        }
        /* rewind the handle for the 8.3 pass */
        node->clusterOff = 0;
        node->currentCluster = (s32)node->startCluster;
        node->position = 0;
    }

    /* 8.3 short-name pass */
    ret = lfatfsMakeShortName(path, shortName, 0, 1);
    while (*path != '\0' && *path != '/')
        path++;
    if (ret == 0) {
        ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        goto out;
    }
    if (ret == 3) {
        if (outCluster != NULL)
            *outCluster = (*path == '\0') ? dirCluster : (u32)-1;
        ret = SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        goto out;
    }
    for (;;) {
        ret = lfatfsReadReal(node, entry, 32, 1);
        if (ret < 0)
            goto out;
        if (ret < 32 || entry[0] == 0) {
            if (outIndex != NULL)
                *outIndex = (*path == '\0') ? dirCluster : (u32)-1;
            ret = SCE_ERROR_ERRNO_FILE_NOT_FOUND;
            goto out;
        }
        if (entry[0] == 0xe5)
            continue;
        if (entry[11] & 0x08)
            continue;
        if (lfatfsNameMatch(shortName, entry))
            goto found;
    }

found:
    if (entry[11] & 0x06) {                 /* system / hidden: VSH or kernel only */
        level = sceIoGetIobUserLevel(iob);
        if (level != 4 && level != 8) {
            ret = SCE_ERROR_ERRNO_NO_PERM;
            goto out;
        }
    }
    if (*path == '\0' || (*path == '/' && path[1] == '\0')) {
        /* terminal component (a trailing slash is still terminal) */
        memcpy(outEntry, entry, 32);
        if (outCluster != NULL)
            *outCluster = (dirCluster != 0) ? (u32)node->currentCluster : 0;
        if (outOffset != NULL)
            *outOffset = ((dirCluster != 0) ? node->clusterOff : node->position) - 32;
        if (outIndex != NULL)
            *outIndex = node->dirIndex;
        ret = 0;
        goto out;
    }
    path++;                                 /* step over the '/' */
    if (entry[11] & 0x10) {                 /* descend into the subdirectory */
        u32 sub = (((u32)entry[20] | ((u32)entry[21] << 8)) << 16)
                | ((u32)entry[26] | ((u32)entry[27] << 8));

        if (sub == 0)
            sub = unit->rootCluster;
        lfatfsFreeNode(node);
        return lfatfsWalkDir(iob, outEntry, unit, path, sub,
                             outCluster, outOffset, outIndex);
    }
    ret = 0;                                /* a file with a path tail: stop here */

out:
    lfatfsFreeNode(node);
    return ret;
}

/*
 * 0x67dc : resolve a path to a persistent open node.  The path must be
 * absolute; "/" resolves straight to the root directory.  On success *outNode
 * holds a claimed node carrying the file's directory entry and its on-disk
 * location, *parentCluster receives the cluster of the containing directory,
 * and 0 is returned.
 */
static int lfatfsResolvePath(SceIoIob *iob, LfatfsNode **outNode, LfatfsUnit *unit,
                             const char *path, u32 *parentCluster)
{
    LfatfsNode *node;
    u8   entry[32];
    u32  cluster = 0, offset = 0, index = 0;
    int  ret, rootOnly, attr;

    rootOnly = (strcmp("/", path) == 0);
    if (!rootOnly) {
        if (path[0] != '/')
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        do { path++; } while (*path == '/');
        ret = lfatfsWalkDir(iob, entry, unit, path, unit->rootCluster,
                            &cluster, &offset, &index);
        if (ret < 0) {
            if (parentCluster != NULL)
                *parentCluster = cluster;
            return ret;
        }
    }

    {
        u32 start;

        if (rootOnly) {
            start = unit->rootCluster;
        } else {
            start = (((u32)entry[20] | ((u32)entry[21] << 8)) << 16)
                  | ((u32)entry[26] | ((u32)entry[27] << 8));
            if (start == 0)
                start = unit->rootCluster;
        }
        node = lfatfsAllocNode(unit, start);
        if (node == NULL)
            return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
        if (parentCluster != NULL)
            *parentCluster = cluster;
        node->entryCluster = cluster;
        node->entryOffset = offset;
        node->entryIndex = index;
    }

    if (rootOnly) {
        /* synthesise a "." directory entry for the root node */
        memset(node->dirEntry, ' ', 11);
        node->dirEntry[0x0b] = 0x10;                /* ATTR_DIRECTORY */
        attr = 0x10;
    } else {
        memcpy(node->dirEntry, entry, 32);
        attr = node->dirEntry[0x0b];
    }

    if (attr & 0x10) {
        if (node->startCluster == 0) {
            node->fileSize = unit->rootEntCnt << 5;
        } else if ((s32)((u32)node->startCluster | ~unit->fatType) < -10) {
            int cl = (int)node->startCluster;
            int clusters = 0;

            do {
                cl = lfatfsReadFatEntry(unit, cl);
                clusters++;
            } while ((s32)((u32)cl | ~unit->fatType) < -10);
            node->fileSize = (u32)clusters * unit->clusterBytes;
        } else {
            node->fileSize = 0;
        }
    } else {
        node->fileSize = (u32)entry[28] | ((u32)entry[29] << 8)
                       | ((u32)entry[30] << 16) | ((u32)entry[31] << 24);
    }
    *outNode = node;
    return 0;
}

/* 0x6d90 : O_CREAT handler, defined with the directory-write path below. */
static int lfatfsCreateFile(SceIoIob *iob, const char *path, SceMode mode,
                            LfatfsUnit *unit, u32 parentCluster);

/* 0x60ac : free a cluster chain (O_TRUNC), defined with the write path below. */
static int lfatfsTruncate(LfatfsUnit *unit, int startCluster);

/* 0x6fd4 : write a node's directory entry back, defined with the write path below. */
static int lfatfsNodeFlush(LfatfsNode *node, int cluster);

/*
 * 0x3ce4 : resolve path on the unit named by iob->i_unit and attach the node
 * to iob->i_private.  Honours the 8.3 attribute permission gates and rejects
 * opening a directory as a file.  The write-side branches (create, truncate,
 * and the pending directory-entry write-back) are reversed with the write path.
 */
static int lfatfsRealOpen(SceIoIob *iob, const char *path, int flags, SceMode mode)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    u32  parentCluster = 0;
    int  idx, ret, attr, level;

    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, &parentCluster);
    if (ret < 0) {
        if (ret != (int)SCE_ERROR_ERRNO_FILE_NOT_FOUND)
            return ret;
        if (!(flags & 0x200 /*O_CREAT*/) || (s32)parentCluster < 0)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        return lfatfsCreateFile(iob, path, mode, unit, parentCluster);
    }

    attr = node->dirEntry[0x0b];
    if (attr & 0x04) {                      /* SYSTEM */
        level = sceIoGetIobUserLevel(iob);
        if (level != 4 && level != 8) { lfatfsFreeNode(node); return SCE_ERROR_ERRNO_NO_PERM; }
    }
    if (attr & 0x02) {                      /* HIDDEN */
        level = sceIoGetIobUserLevel(iob);
        if (level != 4 && level != 8) { lfatfsFreeNode(node); return SCE_ERROR_ERRNO_NO_PERM; }
    }
    if (attr & 0x10) {                      /* a directory is not an openable file */
        lfatfsFreeNode(node);
        return SCE_ERROR_ERRNO_IS_DIRECTORY;
    }

    if (flags & 0x02 /*write*/) {
        if (attr & 0x01) {                  /* file is marked read-only */
            lfatfsFreeNode(node);
            return SCE_ERROR_KERNEL_ILLEGAL_ACCESS_CODE;
        }
        if (unit->flags & 0x02) {           /* volume mounted read-only */
            lfatfsFreeNode(node);
            return SCE_ERROR_ERRNO_READ_ONLY;
        }
        if (flags & 0x400 /*O_TRUNC*/) {
            /* release the whole chain and reset the entry to an empty file */
            lfatfsTruncate(unit, (int)node->startCluster);
            node->currentCluster = 0;
            node->startCluster = 0;
            node->fileSize = 0;
            ret = lfatfsNodeFlush(node, 0);
            if (ret < 0)
                return ret;         /* retail leaves the node allocated here */
        }
        if (flags & 0x100 /*O_APPEND*/) {
            node->position = node->fileSize;
            node->currentCluster = -1;
        }
        ret = lfatfsFlushUnit(unit);
        if (ret < 0) { lfatfsFreeNode(node); return ret; }
        if (unit->unk58 != 0) {
            /* commit the pending directory-entry sector (retail 0x2afc) */
            u32 info[2];

            info[0] = (u32)unit->unk5c;
            info[1] = unit->unk60;
            lfatfsWriteRange(unit, (int)(unit->unk58 << unit->sectorShift) + 488, info, 8);
        }
    }

    if (flags & 0x800 /*O_EXCL*/) {
        lfatfsFreeNode(node);
        return SCE_ERROR_ERRNO_FILE_ALREADY_EXISTS;
    }
    iob->i_private = node;
    return 0;
}

/* arguments handed to the open worker through sceKernelExtendKernelStack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
    int         flags;      /* +0x08 */
    SceMode     mode;       /* +0x0c */
} LfatfsOpenArg;

/* 0x333c : unpack the open request and run it on the extended kernel stack */
static s32 lfatfsOpenWorker(void *argp)
{
    LfatfsOpenArg *arg = (LfatfsOpenArg *)argp;

    return lfatfsRealOpen(arg->iob, arg->path, arg->flags, arg->mode);
}

/*
 * 0x3fdc : release an open node.  A node is only ever marked dirty
 * (reserved50) by the write path, which flushes its FAT and directory entry
 * here before freeing it; a read-only handle is never dirty.
 */
static int lfatfsRealClose(SceIoIob *iob)
{
    LfatfsNode *node = (LfatfsNode *)iob->i_private;
    LfatfsUnit *unit;
    int ret;

    if (node->reserved50 != 0) {        /* dirty: flush FAT and the directory entry */
        unit = node->unit;
        ret = lfatfsFlushUnit(unit);
        if (ret < 0)
            return ret;                 /* retail leaves the node allocated here */
        if (unit->unk58 != 0) {
            /* commit the pending directory-entry sector (retail 0x2afc) */
            u32 info[2];

            info[0] = (u32)unit->unk5c;
            info[1] = unit->unk60;
            lfatfsWriteRange(unit, (int)(unit->unk58 << unit->sectorShift) + 488, info, 8);
        }
        ret = lfatfsNodeFlush(node, -1);
        if (ret < 0)
            return ret;
    }
    lfatfsFreeNode(node);
    return 0;
}

/* 0x3368 : run the close on the extended kernel stack */
static s32 lfatfsCloseWorker(void *argp)
{
    return lfatfsRealClose((SceIoIob *)argp);
}

/* --- flashfat ops (0x1a60..0x293c) --- */
/*
 * 0x2a24 : VSH-level permission gate for the flashfat driver register/unregister.
 * A second, identical copy of lfatfsPermCheck (0x8f08): retail emits the check at
 * two addresses, so it is reproduced as its own function here.
 */
static int lfatfsDrvPermCheck(void)
{
    if (pspK1IsUserMode()) {
        if (sceKernelGetUserLevel() < SCE_USER_LEVEL_VSH)
            return SCE_ERROR_ERRNO_NO_PERM;
    }
    return 0;
}

/* 0x1a60 : register the suspend/resume system-event handler at driver init. */
static int lfatfsDrvInit(SceIoDeviceEntry *dev)
{
    (void)dev;
    if (lfatfsDrvPermCheck() != 0)
        return SCE_ERROR_ERRNO_NO_PERM;
    sceKernelRegisterSysEventHandler(&g_sysEvt);
    return 0;
}

/* 0x1aa0 : unregister the system-event handler at driver exit. */
static int lfatfsDrvExit(SceIoDeviceEntry *dev)
{
    (void)dev;
    if (lfatfsDrvPermCheck() != 0)
        return SCE_ERROR_ERRNO_NO_PERM;
    sceKernelUnregisterSysEventHandler(&g_sysEvt);
    return 0;
}
/*
 * 0x1ae0 : open a flashfat file. Takes the power lock and driver mutex,
 * flushes, then resolves and attaches the node on an extended kernel stack.
 */
static int lfatfsDrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode)
{
    LfatfsOpenArg arg;
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob   = iob;
    arg.path  = path;
    arg.flags = flags;
    arg.mode  = mode;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsOpenWorker, &arg);
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/*
 * 0x1bc0 : close a flashfat file. Takes the power lock and driver mutex,
 * flushes, then releases the node on an extended kernel stack.
 */
static int lfatfsDrvClose(SceIoIob *iob)
{
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsCloseWorker, iob);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/*
 * 0x1c3c : read from an open flashfat file. Takes the power lock and driver
 * mutex, flushes, then runs the read on an extended kernel stack.
 */
static SceSSize lfatfsDrvRead(SceIoIob *iob, void *data, SceSize size)
{
    LfatfsReadArg arg;
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.data = data;
    arg.size = (int)size;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsReadWorker, &arg);
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/*
 * 0x7968 : write count bytes at byteOffset into the FAT that starts at
 * fatSector - the write counterpart of lfatfsReadFat. With 512-byte sectors
 * the bytes go through the single-sector FAT cache (marking it dirty so the
 * next flush writes it back to every copy); larger device sectors are written
 * straight through lfatfsWriteRange.
 */
static int lfatfsWriteFat(LfatfsUnit *unit, int fatSector, int byteOffset, const void *src, int count)
{
    int sector, off, n, ret;

    if (unit->bytesPerSector != 512)
        return lfatfsWriteRange(unit, (fatSector << unit->sectorShift) + byteOffset, src, count);

    sector = fatSector + (byteOffset >> 9);
    if (count <= 0)
        return count;
    off = byteOffset & 0x1ff;
    while (count > 0) {
        n = 512 - off;
        if (count < n)
            n = count;
        ret = lfatfsLoadFatSector(unit, sector);
        if (ret < 0)
            return ret;
        memcpy(&unit->fatCache[off], src, n);
        unit->flags |= 4;
        count -= n;
        src = (const u8 *)src + n;
        sector++;
        off = 0;
    }
    return 0;
}

/*
 * 0x7360 : set the FAT entry for cluster to value, in whichever of FAT12 /
 * FAT16 the volume uses. FAT12 entries are 12 bits packed two-per-three-bytes,
 * so the byte that shares a cell with the neighbouring entry is read back and
 * its nibble preserved. The entry is written to every FAT copy (highest copy
 * first) when the mirror-all flag is set, otherwise to the single copy
 * selected by unit->unk50.
 */
static int lfatfsWriteFatEntry(LfatfsUnit *unit, int cluster, int value)
{
    u8  buf[2];
    int byteOffset, ret;
    u32 sector;

    if (unit->fatType == 0xfff) {
        byteOffset = cluster + (cluster >> 1);
        ret = lfatfsReadFat(unit, (int)unit->rsvdSecCnt, byteOffset, buf, 2);
        if (ret < 0)
            return ret;
        if (cluster & 1) {
            buf[0] = (u8)((buf[0] & 0x0f) | ((value & 0x0f) << 4));
            buf[1] = (u8)(value >> 4);
        } else {
            buf[0] = (u8)value;
            buf[1] = (u8)((buf[1] & 0xf0) | ((value >> 8) & 0x0f));
        }
    } else if (unit->fatType == 0xffff) {
        byteOffset = cluster << 1;
        buf[0] = (u8)value;
        buf[1] = (u8)(value >> 8);
    } else {
        return -1;
    }

    if (unit->flags & 8) {
        sector = unit->rsvdSecCnt + unit->fatSize * (unit->numFats - 1);
        while (sector >= unit->rsvdSecCnt) {
            ret = lfatfsWriteFat(unit, (int)sector, byteOffset, buf, 2);
            if (ret < 0)
                return ret;
            sector -= unit->fatSize;
        }
        return 0;
    }
    sector = unit->rsvdSecCnt + unit->fatSize * unit->unk50;
    return lfatfsWriteFat(unit, (int)sector, byteOffset, buf, 2);
}

/*
 * 0x6020 : free a cluster - clear its FAT entry to 0 - and keep the free-cluster
 * accounting in step: lower the allocation cursor to the just-freed cluster and
 * bump the cached free count. Used by the chain-free and allocation-rollback
 * paths. (The retail routine hard-wires the written value to 0.)
 */
static int lfatfsFreeCluster(LfatfsUnit *unit, int cluster)
{
    int ret;

    if (cluster < 2 || cluster >= (int)unit->maxCluster)
        return SCE_ERROR_ERRNO_IO_ERROR;
    ret = lfatfsWriteFatEntry(unit, cluster, 0);
    if (ret < 0)
        return ret;
    if ((u32)cluster < unit->unk60)
        unit->unk60 = (u32)cluster;
    if (unit->unk5c != -1)
        unit->unk5c++;
    return ret;
}

/*
 * 0x60ac : free a whole cluster chain, starting at startCluster. Walks the FAT
 * links, clearing each entry to 0, and stops at the end-of-chain / bad-link
 * marker. A start of 0 or an already-invalid cluster frees nothing. Returns 0,
 * or the first failing lfatfsFreeCluster error.
 */
static int lfatfsTruncate(LfatfsUnit *unit, int startCluster)
{
    int cl = startCluster, next, ret;

    if (startCluster == 0)
        return 0;
    if ((s32)((u32)startCluster | ~unit->fatType) >= -10)
        return 0;                   /* not a valid data cluster */

    for (;;) {
        next = lfatfsReadFatEntry(unit, cl);
        ret = lfatfsFreeCluster(unit, cl);
        if (ret < 0)
            return ret;
        if ((s32)((u32)next | ~unit->fatType) >= -10)
            return 0;               /* reached end-of-chain / bad link */
        cl = next;
    }
}

/*
 * 0x5f68 : allocate a free cluster. Scans the FAT from the search cursor for a
 * zero (free) entry, marks it end-of-chain, advances the cursor past it and
 * decrements the cached free count. Returns the cluster number, or
 * SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE when the volume is full.
 */
static int lfatfsAllocCluster(LfatfsUnit *unit)
{
    int cluster, ret;

    for (cluster = (int)unit->unk60; cluster < (int)unit->maxCluster; cluster++) {
        ret = lfatfsReadFatEntry(unit, cluster);
        if (ret < 0)
            return ret;
        if (ret == 0) {
            ret = lfatfsWriteFatEntry(unit, cluster, -8);   /* 0xfffffff8 : EOC */
            if (ret < 0)
                return ret;
            unit->unk60 = (u32)(cluster + 1);
            if (unit->unk5c != -1)
                unit->unk5c--;
            return cluster;
        }
    }
    unit->unk60 = 2;
    return SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE;
}

/*
 * 0x5d8c : write count bytes at byteOffset inside a cluster from src - the
 * write counterpart of lfatfsReadData. cluster 0 is the fixed root-directory
 * region; a NULL src zero-fills (through lfatfsWriteRange). Whole aligned
 * device pages are written straight to the block device (lfatfsDevWrite) after
 * invalidating any buffer-cache entries that overlap them; the misaligned head
 * and trailing bytes go through lfatfsWriteRange.
 */
static int lfatfsWriteDataInner(LfatfsUnit *unit, int cluster, int offset, const void *src, int count)
{
    u32 baseSector;
    int ret;

    if (cluster == 0) {
        if (offset - 64 < 0)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        offset -= 64;
        return lfatfsWriteRange(unit, (int)(unit->rootDirSector << unit->sectorShift) + offset,
                                src, count);
    }
    if ((int)unit->clusterBytes < offset + count)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    baseSector = unit->dataStartSector + (u32)(cluster - 2) * unit->secPerClus;

    if (src == NULL || unit->devPageSize != unit->bytesPerSector
        || count < (int)unit->clusterBytes || ((u32)src & 3) != 0)
        return lfatfsWriteRange(unit, (int)(baseSector << unit->sectorShift) + offset, src, count);

    /* aligned fast path: unaligned head through the cache, whole device pages
       straight to the block device (dropping any cached copies first), trailing
       bytes through the cache */
    {
        u32 mask = unit->bytesPerSector - 1;
        u32 headMisalign = (u32)offset & mask;
        int pages, bytes;

        if (headMisalign != 0) {
            int head = (int)(unit->bytesPerSector - headMisalign);
            if (count < head)
                head = count;
            if (head > 0) {
                ret = lfatfsWriteRange(unit, (int)(baseSector << unit->sectorShift) + offset,
                                       src, head);
                if (ret <= 0)
                    return ret;
                count -= ret;
                baseSector += 1;
                offset += ret;
                src = (const u8 *)src + ret;
            }
        }
        pages = count >> unit->devPageShift;
        if (pages > 0) {
            LfatfsBuf *b;
            int endSector = (int)baseSector + pages;

            for (b = g_lfatfsFs.bufList; b != NULL; b = b->next) {
                if (b->unit == unit && b->sector >= (int)baseSector && b->sector < endSector)
                    b->sector = -1;
            }
            ret = lfatfsDevWrite(unit, src, (int)baseSector, pages);
            if (ret < 0)
                return ret;
            bytes = pages << unit->devPageShift;
            baseSector += (u32)pages;
            count -= bytes;
            offset += bytes;
            src = (const u8 *)src + bytes;
        }
        if (count > 0)
            return lfatfsWriteRange(unit, (int)(baseSector << unit->sectorShift) + offset,
                                    src, count);
        return 0;
    }
}

/*
 * 0x74f0 : grow node's cluster chain by one cluster. Allocates a free cluster,
 * zero-fills it when extending a directory, links it onto the node's current
 * last cluster and (for directories) grows the stored directory size. On any
 * failure after allocation the new cluster is released again. dirFlag != 0 is
 * the directory path. Does not move the node's (currentCluster, clusterOff)
 * cursor - the next chain walk picks up the freshly linked cluster.
 */
static int lfatfsExtendChain(LfatfsNode *node, int dirFlag)
{
    LfatfsUnit *unit = node->unit;
    int newCluster, ret;

    if (dirFlag && node->startCluster == 0)
        return SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE;

    newCluster = lfatfsAllocCluster(unit);
    if (newCluster < 0)
        return newCluster;

    if (dirFlag) {
        ret = lfatfsWriteDataInner(unit, newCluster, 0, NULL, (int)unit->clusterBytes);
        if (ret < 0) {
            lfatfsFreeCluster(unit, newCluster);
            return ret;
        }
    }
    ret = lfatfsWriteFatEntry(unit, node->currentCluster, newCluster);
    if (ret < 0) {
        lfatfsFreeCluster(unit, newCluster);
        return ret;
    }
    if (dirFlag)
        node->fileSize += unit->clusterBytes;
    return 0;
}

/*
 * 0x6660 : write size bytes from data at the node's current position, crossing
 * and extending cluster boundaries as needed, and advance the handle. Returns
 * the number of bytes written, or a negative error. dirFlag != 0 is the
 * directory path: the root directory (startCluster == 0) writes 32-byte entries
 * straight into the fixed root-directory region, whose synthetic first two
 * entries (the leading 64 bytes) are off limits.
 */
static int lfatfsWriteData(LfatfsNode *node, const void *data, int size, int dirFlag)
{
    LfatfsUnit *unit = node->unit;
    int written = 0;
    int chunk, ret;

    while (size > 0) {
        if (dirFlag && node->startCluster == 0) {
            chunk = (int)(node->fileSize + 64 - node->position);
            if (chunk > size)
                chunk = size;
            if (chunk <= 0)
                break;
            if (chunk != 32)
                return SCE_ERROR_ERRNO_IO_ERROR;
            if (node->position < 64)
                return SCE_ERROR_ERRNO_IO_ERROR;
            ret = lfatfsWriteDataInner(unit, 0, (int)node->position, data, 32);
            if (ret < 0)
                return ret;
        } else {
            if (lfatfsChainWalk(node, dirFlag) < 0) {
                ret = lfatfsExtendChain(node, dirFlag);
                if (ret < 0)
                    return ret;
            }
            chunk = (int)(unit->clusterBytes - node->clusterOff);
            if (chunk > size)
                chunk = size;
            ret = lfatfsWriteDataInner(unit, node->currentCluster, (int)node->clusterOff, data, chunk);
            if (ret < 0)
                return ret;
            node->clusterOff += (u32)chunk;
        }
        size -= chunk;
        written += chunk;
        data = (const u8 *)data + chunk;
        node->position += (u32)chunk;
    }
    return written;
}

/*
 * Fill a FAT 16-bit date / time pair from the current clock (the
 * sceRtcGetCurrentClock part of 0x5c08, folded into the entry write of 0x6fd4).
 * On clock failure the entry gets the FAT epoch (1980-01-01 00:00:00); the year
 * is clamped into the 1980..2107 the format can represent.  Returns the FAT
 * creation-time "tenths" byte: a nominal 50 (0.5s) on success, 0 on failure.
 */
static int lfatfsFatNow(u16 *fatDate, u16 *fatTime)
{
    pspTime t;

    if (sceRtcGetCurrentClock(&t, 0) < 0) {
        *fatDate = (u16)((0 << 9) | (1 << 5) | 1);   /* 1980-01-01 */
        *fatTime = 0;
        return 0;
    }
    if ((u32)(t.year - 1980) >= 128)
        t.year = 1980;
    *fatDate = (u16)(((t.year - 1980) << 9) | (t.month << 5) | t.day);
    *fatTime = (u16)((t.hour << 11) | (t.minutes << 5) | (t.seconds >> 1));
    return 50;
}

/*
 * 0x6fd4 : write node's directory entry back to its slot in the parent
 * directory. The on-disk entry is re-read, its size and last-write timestamp
 * refreshed, and - when cluster >= 0 - its first-cluster fields set from
 * cluster, then the 32-byte entry is written back. cluster < 0 leaves the
 * stored first cluster untouched.
 */
static int lfatfsNodeFlush(LfatfsNode *node, int cluster)
{
    LfatfsUnit *unit = node->unit;
    u8  entry[32];
    u16 fatDate, fatTime;
    int ret;

    ret = lfatfsReadData(unit, (int)node->entryCluster, (int)node->entryOffset, entry, 32);
    if (ret < 0)
        return ret;

    entry[28] = (u8)node->fileSize;
    entry[29] = (u8)(node->fileSize >> 8);
    entry[30] = (u8)(node->fileSize >> 16);
    entry[31] = (u8)(node->fileSize >> 24);

    lfatfsFatNow(&fatDate, &fatTime);
    entry[22] = (u8)fatTime;
    entry[23] = (u8)(fatTime >> 8);
    entry[24] = (u8)fatDate;
    entry[25] = (u8)(fatDate >> 8);

    if (cluster >= 0) {
        entry[20] = (u8)((u32)cluster >> 16);
        entry[21] = (u8)((u32)cluster >> 24);
        entry[26] = (u8)cluster;
        entry[27] = (u8)((u32)cluster >> 8);
    }

    ret = lfatfsWriteDataInner(unit, (int)node->entryCluster, (int)node->entryOffset, entry, 32);
    return ret < 0 ? ret : 0;
}

/* arguments handed to the write worker through sceKernelExtendKernelStack */
typedef struct {
    SceIoIob   *iob;    /* +0x00 */
    const void *data;   /* +0x04 */
    int         size;   /* +0x08 */
} LfatfsWriteArg;

/*
 * 0x4080 : write size bytes of data to an open file at its current position.
 * Refuses a read-only file, allocates a first cluster for an empty file, writes
 * the data, grows the stored size, and persists the directory entry -
 * immediately on a write-through volume (also rewriting the cached
 * free-cluster record into its reserved slot), otherwise just marking the node
 * dirty for a later flush. Returns the number of bytes written.
 */
static int lfatfsWriteReal(SceIoIob *iob, const void *data, int size)
{
    LfatfsNode *node = (LfatfsNode *)iob->i_private;
    LfatfsUnit *unit = node->unit;
    int newCluster = 0;
    int n, ret;

    if (size <= 0)
        return 0;
    if (node->dirEntry[0x0b] & 0x1)
        return SCE_ERROR_ERRNO_OPERATION_NOT_PERMITTED;

    if (node->startCluster == 0) {
        newCluster = lfatfsAllocCluster(unit);
        if (newCluster < 0)
            return newCluster;
        node->startCluster = (u32)newCluster;
        node->currentCluster = newCluster;
    }

    n = lfatfsWriteData(node, data, size, 0);
    if (n < 0)
        return n;
    if (node->position > node->fileSize)
        node->fileSize = node->position;

    if (unit->flags & 0x10) {
        ret = lfatfsFlushUnit(unit);
        if (ret < 0)
            return ret;
        if (unit->unk58 != 0) {
            u32 info[2];

            info[0] = (u32)unit->unk5c;
            info[1] = unit->unk60;
            lfatfsWriteRange(unit, (int)(unit->unk58 << unit->sectorShift) + 488, info, 8);
        }
        ret = lfatfsNodeFlush(node, newCluster != 0 ? newCluster : -1);
        if (ret < 0)
            return ret;
    } else {
        if (newCluster != 0) {
            ret = lfatfsNodeFlush(node, newCluster);
            if (ret < 0)
                return ret;
        }
        node->reserved50 = 1;
    }
    return n;
}

/* 0x33b0 : unpack the write request and run it on the extended kernel stack */
static s32 lfatfsWriteWorker(void *argp)
{
    LfatfsWriteArg *arg = (LfatfsWriteArg *)argp;

    return lfatfsWriteReal(arg->iob, arg->data, arg->size);
}

/*
 * 0x2a64 : gate a mutating operation on the device unit and the caller's I/O
 * privilege level. Unit 1 (and units above 3) are unrestricted; units 0 and 3
 * require VSH- or kernel-level access; unit 2 requires kernel level.
 */
static int lfatfsCheckWritePerm(SceIoIob *iob)
{
    int level;

    if (iob->i_unit == 2) {
        level = sceIoGetIobUserLevel(iob);
        return (level == 8) ? 0 : SCE_ERROR_ERRNO_NO_PERM;
    }
    if (iob->i_unit >= 3) {
        if (iob->i_unit != 3)
            return 0;
    } else if (iob->i_unit != 0) {
        return 0;
    }
    level = sceIoGetIobUserLevel(iob);
    return (level == 4 || level == 8) ? 0 : SCE_ERROR_ERRNO_NO_PERM;
}

/*
 * 0x1cd4 : write to an open flashfat file. Checks the caller's write
 * permission, then - like the read path - takes the power lock and driver
 * mutex and runs the write on an extended kernel stack.
 */
static SceSSize lfatfsDrvWrite(SceIoIob *iob, const void *data, SceSize size)
{
    LfatfsWriteArg arg;
    int ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.data = data;
    arg.size = (int)size;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsWriteWorker, &arg);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}

/*
 * 0x7a70 : fill the three UTF-16 name regions of one VFAT long-name directory
 * entry (bytes 1-10, 14-25 and 28-31) from the slice of the name that belongs to
 * this fragment. Fragments are stored in reverse order, so fragment chunkIdx
 * holds the 13 characters starting at 13 * (totalChunks - chunkIdx - 1). The
 * terminating NUL is written and any remaining positions are padded with 0xffff.
 */
static void lfatfsFillLfnName(u8 *entry, int chunkIdx, int totalChunks, const char *name)
{
    static const int region[3][2] = { { 1, 5 }, { 14, 6 }, { 28, 2 } };
    int off = 13 * (totalChunks - chunkIdx - 1);
    int rem = (int)strlen(name) + 1 - off;
    const char *p = name + off;
    int r, i;

    for (r = 0; r < 3; r++) {
        u8 *dst = entry + region[r][0];

        for (i = 0; i < region[r][1]; i++) {
            u16 c;

            if (rem > 0) {
                c = (u16)(u8)*p++;
                rem--;
            } else {
                c = 0xffff;
            }
            dst[0] = (u8)c;
            dst[1] = (u8)(c >> 8);
            dst += 2;
        }
    }
}

/*
 * 0x75d0 : find a free run of directory slots and write a new entry into it. The
 * name is reduced to an 8.3 short name; a name that cannot be represented as a
 * bare 8.3 name additionally gets VFAT long-name fragments, and a short name that
 * would collide with an existing entry is disambiguated with a "~<n>" tail. The
 * scan grows the directory (never the root) when it runs out of slots. On return
 * the node is positioned just past the short entry that was written.
 */
static int lfatfsFindDirSlot(LfatfsNode *node, u32 parentCluster, u8 *entry,
                             const char *basename)
{
    u8   lbuf[32];
    int  ret, kind, run, chunks, need, i, cksum;

    kind = lfatfsMakeShortName(basename, entry, 0, 0);
    if (kind == 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    if (kind == 1) {
        /* a bare 8.3 name needs a single free slot */
        for (;;) {
            ret = lfatfsReadReal(node, lbuf, 32, 1);
            if (ret < 0)
                return ret;
            if (ret < 32) {
                if (parentCluster == 0)
                    return SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE;
                ret = lfatfsExtendChain(node, 1);
                if (ret < 0)
                    return ret;
                continue;
            }
            if (lbuf[0] != 0xe5 && lbuf[0] != 0)
                continue;
            break;
        }
        node->position -= 32;
        node->currentCluster = -1;
        ret = lfatfsChainWalk(node, 1);
        if (ret < 0)
            return ret;
        return lfatfsWriteData(node, entry, 32, 1);
    }

    if (kind == 3) {
        /* resolve a "~<n>" short name that does not collide with the directory */
        int tilde = 1;

        for (;;) {
            if (lfatfsMakeShortName(basename, entry, tilde, 0) == 0)
                return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
            for (;;) {
                ret = lfatfsReadReal(node, lbuf, 32, 1);
                if (ret < 0)
                    return ret;
                if (ret < 32 || lbuf[0] == 0)
                    goto unique;            /* reached the end: name is unique */
                if (lbuf[0] == 0xe5 || (lbuf[11] & 0x08))
                    continue;               /* deleted slot or volume label */
                if (lfatfsNameMatch(entry, lbuf))
                    break;                  /* collision: try the next number */
            }
            tilde++;
        }
    unique:
        ;
    }

    /* kind 2 (or a resolved kind 3): write long-name fragments + the short entry */
    node->currentCluster = (s32)node->startCluster;
    node->clusterOff = 0;
    node->position = 0;
    chunks = ((int)strlen(basename) + 12) / 13;
    need = chunks + 1;
    run = 0;
    for (;;) {
        ret = lfatfsReadReal(node, lbuf, 32, 1);
        if (ret < 0)
            return ret;
        if (ret < 32) {
            if (parentCluster == 0)
                return SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE;
            ret = lfatfsExtendChain(node, 1);
            if (ret < 0)
                return ret;
            continue;
        }
        if (lbuf[0] != 0xe5 && lbuf[0] != 0) {
            run = 0;
            continue;
        }
        if (++run >= need)
            break;
    }
    node->position -= (u32)need * 32;
    node->currentCluster = -1;

    bzero(lbuf, 32);
    lbuf[11] = 0x0f;                            /* long-name attribute */
    cksum = 0;
    for (i = 0; i < 11; i++)
        cksum = ((((cksum & 1) << 7) | (cksum >> 1)) + entry[i]) & 0xff;
    lbuf[13] = (u8)cksum;
    for (i = 0; i < chunks; i++) {
        int seq = chunks - i;

        lbuf[0] = (u8)((i == 0) ? (seq | 0x40) : seq);
        lfatfsFillLfnName(lbuf, i, chunks, basename);
        ret = lfatfsWriteData(node, lbuf, 32, 1);
        if (ret < 0)
            return ret;
    }
    ret = lfatfsChainWalk(node, 1);
    if (ret < 0)
        return ret;
    return lfatfsWriteData(node, entry, 32, 1);
}

/*
 * 0x6a74 : create a new directory entry for basename inside the directory whose
 * first cluster is parentCluster (0 = root), seeded from the 32-byte template in
 * entry. Opens a transient node on the parent directory, measures it (so the
 * slot scan knows where it ends), writes the entry through lfatfsFindDirSlot and
 * reports the on-disk location of the short entry that was written.
 */
static int lfatfsCreateDirEntry(LfatfsUnit *unit, u32 parentCluster, u8 *entry,
                                u32 *outCluster, u32 *outOffset, const char *basename)
{
    LfatfsNode *node;
    int ret;

    node = lfatfsAllocNode(unit, parentCluster);
    if (node == NULL)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;

    if (node->startCluster == 0) {
        node->fileSize = unit->rootEntCnt << 5;
    } else if ((s32)((u32)node->startCluster | ~unit->fatType) < -10) {
        int cl = (int)node->startCluster, clusters = 0;

        do {
            cl = lfatfsReadFatEntry(unit, cl);
            clusters++;
        } while ((s32)((u32)cl | ~unit->fatType) < -10);
        node->fileSize = (u32)clusters * unit->clusterBytes;
    } else {
        node->fileSize = 0;
    }

    ret = lfatfsFindDirSlot(node, parentCluster, entry, basename);
    if (ret >= 0) {
        /* back up onto the short entry just written and report its location */
        node->position -= 32;
        if (parentCluster != 0)
            node->clusterOff -= 32;
        if (outCluster != NULL)
            *outCluster = (parentCluster != 0) ? (u32)node->currentCluster : 0;
        if (outOffset != NULL)
            *outOffset = (parentCluster != 0) ? node->clusterOff : node->position;
    }
    lfatfsFreeNode(node);
    return ret;
}

/*
 * 0x6d90 : O_CREAT handler. Builds a fresh 32-byte directory entry (archive, and
 * read-only when mode requests it; creation / access / write stamps from the
 * clock), writes it into the parent directory through lfatfsCreateDirEntry, then
 * opens a node on the new (empty) file and hands it back via iob->i_private.
 */
static int lfatfsCreateFile(SceIoIob *iob, const char *path, SceMode mode,
                            LfatfsUnit *unit, u32 parentCluster)
{
    LfatfsNode *node;
    const char *slash;
    const char *base;
    u8   entry[32];
    u16  fatDate, fatTime;
    u32  entryCluster = 0, entryOffset = 0;
    int  ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;

    bzero(entry, 32);
    slash = strrchr((char *)path, '/');
    base = (slash != NULL) ? slash + 1 : path;
    /* ARCHIVE, plus READ-ONLY when the owner-write bit (0x80) is clear */
    entry[0x0b] = (u8)((mode & 0x80) ? 0x20 : 0x21);

    entry[0x0d] = (u8)lfatfsFatNow(&fatDate, &fatTime);   /* creation time, 10ms units */
    entry[0x0e] = (u8)fatTime; entry[0x0f] = (u8)(fatTime >> 8);   /* creation time */
    entry[0x10] = (u8)fatDate; entry[0x11] = (u8)(fatDate >> 8);   /* creation date */
    entry[0x12] = (u8)fatDate; entry[0x13] = (u8)(fatDate >> 8);   /* last-access date */
    entry[0x16] = (u8)fatTime; entry[0x17] = (u8)(fatTime >> 8);   /* write time */
    entry[0x18] = (u8)fatDate; entry[0x19] = (u8)(fatDate >> 8);   /* write date */

    ret = lfatfsCreateDirEntry(unit, parentCluster, entry,
                               &entryCluster, &entryOffset, base);
    if (ret < 0)
        return ret;

    node = lfatfsAllocNode(unit, 0);
    if (node == NULL)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;

    memcpy(node->dirEntry, entry, 32);
    node->entryCluster = entryCluster;
    node->entryOffset = entryOffset;
    node->fileSize = 0;
    iob->i_private = node;
    return 0;
}

/*
 * 0x30c0 : reposition an open file. The new absolute position is computed from
 * whence (SET/CUR/END) and must land inside [0, fileSize]. When the file holds
 * data (startCluster != 0) and the seek crosses out of the cluster the node is
 * currently positioned in - or lands exactly on a cluster boundary - the cached
 * (currentCluster, clusterOff) pair is invalidated so the next read re-walks the
 * chain from the start. Returns the new position, or a negative error.
 */
static int lfatfsRealLseek(SceIoIob *iob, int offset, int whence)
{
    LfatfsNode *node = (LfatfsNode *)iob->i_private;
    LfatfsUnit *unit = node->unit;
    u32 oldPos = node->position;
    int newPos;

    switch (whence) {
    case SCE_SEEK_SET: newPos = offset; break;
    case SCE_SEEK_CUR: newPos = (int)node->position + offset; break;
    case SCE_SEEK_END: newPos = (int)node->fileSize + offset; break;
    default:           return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    }
    if (newPos < 0 || newPos > (int)node->fileSize)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    node->position = (u32)newPos;
    if (node->startCluster != 0) {
        u32 mask = unit->clusterBytes - 1;
        u32 end = oldPos - (((oldPos & mask) == 0) ? 1u : 0u);

        if ((((end ^ (u32)newPos)) & ~mask) != 0) {
            node->currentCluster = -1;
        } else if (((u32)newPos & mask) == 0) {
            node->clusterOff = 0;
            node->currentCluster = -1;
        }
    }
    return (int)node->position;
}

/*
 * 0x1db4 : the lseek device op. The 64-bit offset must represent a value that
 * fits the signed 32-bit worker (a non-negative offset may not set bit 31), and
 * the power lock plus the driver mutex are held across the reposition. The
 * worker's 32-bit result is sign-extended back to the 64-bit SceOff.
 */
static SceOff lfatfsDrvLseek(SceIoIob *iob, SceOff offset, int whence)
{
    u32 lo = (u32)offset;
    s32 hi = (s32)((u64)offset >> 32);
    int ret;

    if (hi >= 0 && ((((u32)hi << 1) | (lo >> 31)) != 0))
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    ret = lfatfsRealLseek(iob, (int)lo, whence);
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return (SceOff)ret;
}/*
 * 0x6bd0 : mark a file's directory entry (and the long-name entries that
 * precede it) as deleted. The short entry's first byte is overwritten with
 * 0xe5, then the scan walks backwards deleting each 0x0f long-name entry whose
 * sequence number and checksum match, stopping after the final fragment.
 */
static int lfatfsDeleteDirEntry(LfatfsNode *node)
{
    LfatfsUnit *unit = node->unit;
    int cluster = (int)node->entryCluster;
    int offset  = (int)node->entryOffset;
    u8  buf[32];
    u8  marker = 0xe5;
    int cksum, seq, i, ret;

    ret = lfatfsReadData(unit, cluster, offset, buf, 32);
    if (ret < 0)
        return ret;
    cksum = 0;
    for (i = 0; i < 11; i++)
        cksum = ((((cksum & 1) << 7) | (cksum >> 1)) + buf[i]) & 0xff;
    ret = lfatfsWriteDataInner(unit, cluster, offset, &marker, 1);
    if (ret < 0)
        return ret;

    seq = 1;
    offset -= 32;
    for (;;) {
        if (offset < 0) {                           /* step back to the previous cluster */
            if (cluster == 0)
                return 0;
            if (cluster == (int)node->entryIndex)
                return SCE_ERROR_ERRNO_IO_ERROR;
            cluster = (int)node->entryIndex;
            offset = (int)unit->clusterBytes - 32;
        }
        if (cluster == 0 && offset < 64)
            return 0;
        ret = lfatfsReadData(unit, cluster, offset, buf, 32);
        if (ret < 0)
            return ret;
        if (buf[0x0b] != 0x0f)                      /* not a long-name entry */
            return 0;
        if ((buf[0] & 0x3f) != seq)                 /* wrong fragment sequence */
            return 0;
        seq++;
        if (buf[13] != cksum)                        /* checksum belongs to another name */
            return 0;
        ret = lfatfsWriteDataInner(unit, cluster, offset, &marker, 1);
        if (ret < 0)
            return ret;
        if (buf[0] & 0x40)                           /* final (first) fragment: done */
            return 0;
        offset -= 32;
    }
}

/* argument block for the Remove request run on the extended kernel stack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
} LfatfsRemoveArg;

/*
 * 0x45d8 : delete a file. The path must resolve to a file (a directory is
 * rejected); its entry is removed, its cluster chain freed, and the FAT is
 * flushed with any pending directory-entry write-back committed.
 */
static int lfatfsRealRemove(SceIoIob *iob, const char *path)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    int idx, ret;

    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, NULL);
    if (ret < 0)
        return ret;
    if (node->dirEntry[0x0b] & 0x10) {              /* a directory cannot be removed here */
        lfatfsFreeNode(node);
        return SCE_ERROR_ERRNO_IS_DIRECTORY;
    }

    ret = lfatfsDeleteDirEntry(node);
    if (ret < 0) {
        lfatfsFreeNode(node);
        return ret;
    }
    ret = lfatfsTruncate(unit, (int)node->startCluster);
    if (ret < 0) {
        lfatfsFreeNode(node);
        return ret;
    }
    ret = lfatfsFlushUnit(unit);
    if (ret < 0)
        return ret;                                 /* node intentionally not freed (matches retail) */
    if (unit->unk58 != 0) {
        u32 info[2];

        info[0] = (u32)unit->unk5c;
        info[1] = unit->unk60;
        lfatfsWriteRange(unit, (int)(unit->unk58 << unit->sectorShift) + 488, info, 8);
    }
    lfatfsFreeNode(node);
    return 0;
}

/* 0x340c : unpack the Remove request and run it on the extended kernel stack */
static s32 lfatfsRemoveWorker(void *argp)
{
    LfatfsRemoveArg *arg = (LfatfsRemoveArg *)argp;

    return lfatfsRealRemove(arg->iob, arg->path);
}

/*
 * 0x1f94 : the remove device op. Checks the caller's write permission, then
 * takes the power lock and driver mutex and deletes the file on an extended
 * kernel stack.
 */
static int lfatfsDrvRemove(SceIoIob *iob, char *path)
{
    LfatfsRemoveArg arg;
    int ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.path = path;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsRemoveWorker, &arg);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/* argument block for the Mkdir request run on the extended kernel stack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
    int         mode;       /* +0x08 */
} LfatfsMkdirArg;

/*
 * 0x471c : create a directory. The path must not already exist and its parent
 * must. A fresh cluster is allocated and zero-filled, seeded with "." and ".."
 * entries (the latter pointing at the parent, or at cluster 0 when the parent
 * is the root), and a directory entry for the new name is added to the parent.
 */
static int lfatfsRealMkdir(SceIoIob *iob, const char *path, int mode)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    u32  parentCluster = 0;
    u8   entry[64];                             /* "." at [0..31], ".." at [32..63] */
    u16  fatDate, fatTime;
    const char *slash, *base;
    int  idx, ret, fret, newCluster;

    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, &parentCluster);
    if (ret >= 0) {                             /* path already exists */
        lfatfsFreeNode(node);
        return SCE_ERROR_ERRNO_FILE_ALREADY_EXISTS;
    }
    if (ret != (int)SCE_ERROR_ERRNO_FILE_NOT_FOUND)
        return ret;
    if ((s32)parentCluster < 0)                 /* the parent directory is missing */
        return SCE_ERROR_ERRNO_FILE_NOT_FOUND;

    newCluster = lfatfsAllocCluster(unit);
    if (newCluster < 0) {
        ret = newCluster;
        goto cleanup;
    }
    ret = lfatfsWriteDataInner(unit, newCluster, 0, NULL, (int)unit->clusterBytes);
    if (ret < 0)
        goto cleanup;

    /* build the "." entry */
    bzero(entry, 32);
    memset(entry, ' ', 11);
    entry[0] = '.';
    /* DIRECTORY, plus READ-ONLY when the owner-write bit (0x80) is clear */
    entry[0x0b] = (u8)((mode & 0x80) ? 0x10 : 0x11);
    entry[0x0d] = (u8)lfatfsFatNow(&fatDate, &fatTime);   /* creation time, 10ms units */
    entry[0x0e] = (u8)fatTime; entry[0x0f] = (u8)(fatTime >> 8);   /* creation time */
    entry[0x10] = (u8)fatDate; entry[0x11] = (u8)(fatDate >> 8);   /* creation date */
    entry[0x12] = (u8)fatDate; entry[0x13] = (u8)(fatDate >> 8);   /* last-access date */
    entry[0x14] = (u8)((u32)newCluster >> 16); entry[0x15] = (u8)((u32)newCluster >> 24);
    entry[0x16] = (u8)fatTime; entry[0x17] = (u8)(fatTime >> 8);   /* write time */
    entry[0x18] = (u8)fatDate; entry[0x19] = (u8)(fatDate >> 8);   /* write date */
    entry[0x1a] = (u8)newCluster; entry[0x1b] = (u8)((u32)newCluster >> 8);

    /* ".." is a copy of "." with a second dot and the parent's first cluster */
    memcpy(entry + 32, entry, 32);
    entry[0x21] = '.';
    if (parentCluster == unit->rootCluster) {
        entry[32 + 0x14] = 0; entry[32 + 0x15] = 0;
        entry[32 + 0x1a] = 0; entry[32 + 0x1b] = 0;
    } else {
        entry[32 + 0x14] = (u8)(parentCluster >> 16); entry[32 + 0x15] = (u8)(parentCluster >> 24);
        entry[32 + 0x1a] = (u8)parentCluster;         entry[32 + 0x1b] = (u8)(parentCluster >> 8);
    }

    ret = lfatfsWriteDataInner(unit, newCluster, 0, entry, 64);
    if (ret < 0)
        goto cleanup;

    slash = strrchr((char *)path, '/');
    base = (slash != NULL) ? slash + 1 : path;
    ret = lfatfsCreateDirEntry(unit, parentCluster, entry, NULL, NULL, base);
    if (ret < 0)
        goto cleanup;
    newCluster = -1;                            /* committed: do not release the cluster */
    ret = 0;

cleanup:
    if (newCluster > 0)
        lfatfsFreeCluster(unit, newCluster);
    if (node != NULL)
        lfatfsFreeNode(node);
    fret = lfatfsFlushUnit(unit);
    if (fret < 0)
        return fret;
    if (unit->unk58 != 0) {
        u32 info[2];

        info[0] = (u32)unit->unk5c;
        info[1] = unit->unk60;
        lfatfsWriteRange(unit, (int)(unit->unk58 << unit->sectorShift) + 488, info, 8);
    }
    return ret;
}

/* 0x342c : unpack the Mkdir request and run it on the extended kernel stack */
static s32 lfatfsMkdirWorker(void *argp)
{
    LfatfsMkdirArg *arg = (LfatfsMkdirArg *)argp;

    return lfatfsRealMkdir(arg->iob, arg->path, arg->mode);
}

/*
 * 0x2064 : the mkdir device op. Checks write permission, then creates the
 * directory under the power lock and driver mutex on an extended kernel stack.
 */
static int lfatfsDrvMkdir(SceIoIob *iob, char *path, SceMode mode)
{
    LfatfsMkdirArg arg;
    int ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.path = path;
    arg.mode = mode;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsMkdirWorker, &arg);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/* argument block for the Rmdir request run on the extended kernel stack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
} LfatfsRmdirArg;

/*
 * 0x4b08 : remove a directory. The path must name a directory other than "."
 * or ".." and the directory must be empty (only "." / ".." / deleted slots and
 * volume labels tolerated). Its entry is removed and its cluster chain freed.
 */
static int lfatfsRealRmdir(SceIoIob *iob, const char *path)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    u8   entry[32];
    const char *sep, *base;
    int  idx, ret, fret, n;

    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, NULL);
    if (ret < 0)
        return ret;

    if (!(node->dirEntry[0x0b] & 0x10)) {           /* not a directory */
        ret = SCE_ERROR_ERRNO_NOT_A_DIRECTORY;
        goto finish;
    }

    /* the final path component ("." / ".." cannot be removed) */
    sep = strrchr((char *)path, '/');
    if (sep != NULL) {
        base = sep + 1;
    } else {
        sep = strrchr((char *)path, ':');
        base = (sep != NULL) ? sep + 1 : path;
    }
    if (strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        goto finish;
    }

    /* the directory must hold nothing but "." / ".." / deleted / label slots */
    for (;;) {
        n = lfatfsReadReal(node, entry, 32, 1);
        if (n < 0) {
            ret = n;
            goto finish;
        }
        if (n < 32)
            break;                                  /* reached the end */
        if (entry[0] == 0xe5)                       /* deleted slot */
            continue;
        if (entry[0] == 0)                          /* end-of-directory marker */
            break;
        if (entry[0x0b] & 0x08)                     /* volume label */
            continue;
        if (!(entry[0x0b] & 0x10)) {                /* a file: not empty */
            ret = SCE_ERROR_ERRNO_DIRECTORY_IS_NOT_EMPTY;
            goto finish;
        }
        if (memcmp(entry, ".          ", 11) == 0)
            continue;
        if (memcmp(entry, "..         ", 11) == 0)
            continue;
        ret = SCE_ERROR_ERRNO_DIRECTORY_IS_NOT_EMPTY;   /* a sub-directory */
        goto finish;
    }

    ret = lfatfsDeleteDirEntry(node);
    if (ret < 0)
        goto finish;
    ret = lfatfsTruncate(unit, (int)node->startCluster);
    if (ret < 0)
        goto finish;
    ret = 0;

finish:
    if (node != NULL)
        lfatfsFreeNode(node);
    fret = lfatfsFlushUnit(unit);
    if (fret < 0)
        return fret;
    if (unit->unk58 != 0) {
        u32 info[2];

        info[0] = (u32)unit->unk5c;
        info[1] = unit->unk60;
        lfatfsWriteRange(unit, (int)(unit->unk58 << unit->sectorShift) + 488, info, 8);
    }
    return ret;
}

/* 0x3454 : unpack the Rmdir request and run it on the extended kernel stack */
static s32 lfatfsRmdirWorker(void *argp)
{
    LfatfsRmdirArg *arg = (LfatfsRmdirArg *)argp;

    return lfatfsRealRmdir(arg->iob, arg->path);
}

/*
 * 0x2144 : the rmdir device op. Checks write permission, then removes the
 * directory under the power lock and driver mutex on an extended kernel stack.
 */
static int lfatfsDrvRmdir(SceIoIob *iob, char *path)
{
    LfatfsRmdirArg arg;
    int ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.path = path;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsRmdirWorker, &arg);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/* argument block for the Dopen request run on the extended kernel stack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
} LfatfsDopenArg;

/*
 * 0x4d6c : resolve a path on the unit named by iob->i_unit and attach the
 * resulting node to iob->i_private for directory iteration. The leaf must be a
 * directory; anything else is rejected and the node released.
 */
static int lfatfsRealDopen(SceIoIob *iob, const char *path)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    int idx, ret;

    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, NULL);
    if (ret < 0)
        return ret;
    if (!(node->dirEntry[0x0b] & 0x10)) {       /* not a directory */
        lfatfsFreeNode(node);
        return SCE_ERROR_ERRNO_NOT_A_DIRECTORY;
    }
    iob->i_private = node;
    return 0;
}

/* 0x3474 : unpack the Dopen request and run it on the extended kernel stack */
static s32 lfatfsDopenWorker(void *argp)
{
    LfatfsDopenArg *arg = (LfatfsDopenArg *)argp;

    return lfatfsRealDopen(arg->iob, arg->path);
}

/*
 * 0x2214 : open a directory for iteration. Takes the power lock and driver
 * mutex, flushes, then resolves and attaches the directory node on an extended
 * kernel stack.
 */
static int lfatfsDrvDopen(SceIoIob *iob, char *path)
{
    LfatfsDopenArg arg;
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob  = iob;
    arg.path = path;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsDopenWorker, &arg);
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}

/*
 * 0x22a0 : close a directory handle. A directory node is never dirty, so this
 * simply frees it under the power lock and driver mutex.
 */
static int lfatfsDrvDclose(SceIoIob *iob)
{
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    lfatfsFlush();
    lfatfsFreeNode((LfatfsNode *)iob->i_private);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return 0;
}
/*
 * 0x613c : render an 8.3 short name into a displayable "NAME.EXT" string.
 * Each stored byte runs through the display map (control bytes become '?',
 * everything else is kept); a leading 0x05 escapes a real 0xe5, each field
 * stops at its space padding, and the extension is only emitted when present.
 */
static void lfatfsFormatShortName(const u8 *name, u8 *out)
{
    int i;
    u32 c0 = name[0];

    if (c0 == 0 || c0 == 0xe5) {
        *out = 0;
        return;
    }
    c0 = (c0 == 0x05) ? 0xe5 : c0;
    *out++ = (c0 < 0x20) ? 0x3f : g_longNameMap[c0 - 0x20];
    for (i = 1; i < 8 && name[i] != ' '; i++)
        *out++ = (name[i] < 0x20) ? 0x3f : g_longNameMap[name[i] - 0x20];
    if (name[8] != ' ') {
        *out++ = '.';
        for (i = 8; i < 11 && name[i] != ' '; i++)
            *out++ = (name[i] < 0x20) ? 0x3f : g_longNameMap[name[i] - 0x20];
    }
    *out = 0;
}

/*
 * Unpack a FAT packed date (and optional time and creation tenths) into a
 * ScePspDateTime.  An all-zero date yields 1980-01-01 00:00:00; otherwise each
 * field is range-checked, with an out-of-range date part forced to 1 and an
 * out-of-range time part to 0 (matching retail 0x623c).
 */
static void lfatfsFatToDateTime(u32 date, u32 time, u32 tenths, ScePspDateTime *dt)
{
    int v;

    if (date == 0) {
        dt->year = 1980; dt->month = 1; dt->day = 1;
        dt->hour = 0; dt->minute = 0; dt->second = 0; dt->microsecond = 0;
        return;
    }
    dt->microsecond = tenths * 10000;
    v = (int)(date >> 9) + 1980;    dt->year   = (u16)(((u32)(v - 1980) < 128) ? v : 1);
    v = (int)((date >> 5) & 0xf);   dt->month  = (u16)(((u32)(v - 1) < 12) ? v : 1);
    v = (int)(date & 0x1f);         dt->day    = (u16)(((u32)(v - 1) < 31) ? v : 1);
    v = (int)(time >> 11);          dt->hour   = (u16)(((u32)v < 24) ? v : 0);
    v = (int)((time >> 5) & 0x3f);  dt->minute = (u16)(((u32)v < 60) ? v : 0);
    v = (int)((time & 0x1f) * 2);   dt->second = (u16)(((u32)v < 60) ? v : 0);
}

/*
 * 0x623c : fill a SceIoStat from a directory entry. Mode and attribute follow
 * the entry's FAT attribute byte (write bits cleared when read-only; only the
 * read-only/archive bits are exposed below user level 4/8). The size is the
 * cluster-chain length for a directory and the recorded byte count for a file.
 * The creation, access and write timestamps are unpacked from the entry.
 */
static void lfatfsFillStat(SceIoIob *iob, LfatfsUnit *unit, const u8 *entry, SceIoStat *stat)
{
    int attr = entry[0x0b];
    int level;
    u32 start, clusters;

    memset(stat, 0, sizeof(*stat));
    stat->st_mode = (attr & 0x10) ? 0x21b6 : 0x11ff;
    if (attr & 0x01)
        stat->st_mode &= ~0x92u;                /* read-only: drop the write bits */
    level = sceIoGetIobUserLevel(iob);
    stat->st_attr = (level == 4 || level == 8) ? (u32)attr : (u32)(attr & 0x21);

    if (attr & 0x10) {
        start = (((u32)entry[20] | ((u32)entry[21] << 8)) << 16)
              | ((u32)entry[26] | ((u32)entry[27] << 8));
        if (start == 0)
            start = unit->rootCluster;
        if (start == 0) {
            clusters = (unit->rootEntCnt << 5) / unit->clusterBytes;
        } else if ((s32)((u32)start | ~unit->fatType) >= -10) {
            clusters = 0;
        } else {
            int cl = (int)start;

            clusters = 0;
            for (;;) {
                int next = lfatfsReadFatEntry(unit, cl);

                clusters++;
                if ((s32)((u32)next | ~unit->fatType) >= -10)
                    break;
                cl = next;
            }
        }
        stat->st_size = (SceOff)(s32)(clusters * unit->clusterBytes);
    } else {
        stat->st_size = (SceOff)((u32)entry[28] | ((u32)entry[29] << 8)
                      | ((u32)entry[30] << 16) | ((u32)entry[31] << 24));
    }

    lfatfsFatToDateTime((u32)entry[16] | ((u32)entry[17] << 8),
                        (u32)entry[14] | ((u32)entry[15] << 8),
                        entry[13], &stat->st_ctime);
    lfatfsFatToDateTime((u32)entry[18] | ((u32)entry[19] << 8),
                        0, 0, &stat->st_atime);
    lfatfsFatToDateTime((u32)entry[24] | ((u32)entry[25] << 8),
                        (u32)entry[22] | ((u32)entry[23] << 8),
                        0, &stat->st_mtime);
}

/* argument block for the Dread request run on the extended kernel stack */
typedef struct {
    SceIoIob    *iob;       /* +0x00 */
    SceIoDirent *dir;       /* +0x04 */
} LfatfsDreadArg;

/*
 * 0x4e30 : read the next usable entry of the open directory into *dir. Deleted
 * and volume-label entries are skipped; long-name entries are reassembled and
 * adopted when their checksum matches the following short entry, otherwise the
 * 8.3 short name is used. Returns 352 for an entry, 0 at end of directory.
 */
static int lfatfsRealDread(SceIoIob *iob, SceIoDirent *dir)
{
    LfatfsNode *node = (LfatfsNode *)iob->i_private;
    LfatfsUnit *unit = node->unit;
    u8  entry[32];
    int cksum = -1;
    int n, i, cs;

    if (dir == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    memset(dir->d_name, 0, sizeof(dir->d_name));

    for (;;) {
        n = lfatfsReadReal(node, entry, 32, 1);
        if (n < 0)
            return n;
        if (n < 32 || entry[0] == 0)
            return 0;                           /* short read or 0x00: end of directory */
        if (entry[0] == 0xe5) {                 /* deleted slot */
            cksum = -1;
            continue;
        }
        if (unit->nameMode != 1 && entry[0x0b] == 0x0f) {
            cksum = lfatfsLfnReassemble(unit, (u8 *)dir->d_name, entry, cksum);
            continue;
        }
        if (entry[0x0b] & 0x08) {               /* volume label */
            cksum = -1;
            continue;
        }
        cs = 0;
        for (i = 0; i < 11; i++)
            cs = ((((cs & 1) << 7) | (cs >> 1)) + entry[i]) & 0xff;
        if (cksum == cs)
            lfatfsNameBuild(unit, (u8 *)dir->d_name);
        else
            lfatfsFormatShortName(entry, (u8 *)dir->d_name);
        lfatfsFillStat(iob, unit, entry, &dir->d_stat);
        return 352;
    }
}

/* 0x3494 : unpack the Dread request and run it on the extended kernel stack */
static s32 lfatfsDreadWorker(void *argp)
{
    LfatfsDreadArg *arg = (LfatfsDreadArg *)argp;

    return lfatfsRealDread(arg->iob, arg->dir);
}

/*
 * 0x2308 : read one directory entry. Takes the power lock and driver mutex,
 * flushes, then runs the directory read on an extended kernel stack.
 */
static int lfatfsDrvDread(SceIoIob *iob, SceIoDirent *dir)
{
    LfatfsDreadArg arg;
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.dir = dir;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsDreadWorker, &arg);
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/* argument block for the Getstat request run on the extended kernel stack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
    SceIoStat  *stat;       /* +0x08 */
} LfatfsGetstatArg;

/*
 * 0x4fbc : resolve a path on the unit named by iob->i_unit and fill *stat from
 * the resolved directory entry. The node is released once the stat is built.
 */
static int lfatfsRealGetstat(SceIoIob *iob, const char *path, SceIoStat *stat)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    int idx, ret;

    if (stat == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, NULL);
    if (ret < 0)
        return ret;
    lfatfsFillStat(iob, unit, node->dirEntry, stat);
    lfatfsFreeNode(node);
    return 0;
}

/* 0x34b4 : unpack the Getstat request and run it on the extended kernel stack */
static s32 lfatfsGetstatWorker(void *argp)
{
    LfatfsGetstatArg *arg = (LfatfsGetstatArg *)argp;

    return lfatfsRealGetstat(arg->iob, arg->path, arg->stat);
}

/*
 * 0x2390 : the getstat device op. Takes the power lock and driver mutex,
 * flushes, then builds the entry's stat on an extended kernel stack.
 */
static int lfatfsDrvGetstat(SceIoIob *iob, char *path, SceIoStat *stat)
{
    LfatfsGetstatArg arg;
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.path = path;
    arg.stat = stat;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsGetstatWorker, &arg);
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/*
 * Pack a ScePspDateTime into the FAT date (always) and, when timeOut is given,
 * the FAT time. Each field is range-checked first: an out-of-range day or month
 * becomes 1 and an out-of-range year becomes 1980, while an out-of-range time
 * part becomes 0. This is the inverse of lfatfsFatToDateTime.
 */
static void lfatfsDateTimeToFat(const ScePspDateTime *dt, u8 *dateOut, u8 *timeOut)
{
    u32 year  = ((u32)(dt->year - 1980) < 128) ? dt->year   : 1980;
    u32 month = ((u32)(dt->month - 1) < 12)    ? dt->month  : 1;
    u32 day   = ((u32)(dt->day - 1) < 31)      ? dt->day    : 1;
    u32 hour  = (dt->hour < 24)                ? dt->hour   : 0;
    u32 minute= (dt->minute < 60)              ? dt->minute : 0;
    u32 second= (dt->second < 60)              ? dt->second : 0;
    u32 date  = ((year - 1980) << 9) | ((month << 5) & 0x1e0) | (day & 0x1f);

    dateOut[0] = (u8)date;
    dateOut[1] = (u8)(date >> 8);
    if (timeOut != NULL) {
        u32 time = (hour << 11) | ((minute << 5) & 0x7f0) | ((second >> 1) & 0x1f);

        timeOut[0] = (u8)time;
        timeOut[1] = (u8)(time >> 8);
    }
}

/* argument block for the Chstat request run on the extended kernel stack */
typedef struct {
    SceIoIob   *iob;        /* +0x00 */
    const char *path;       /* +0x04 */
    SceIoStat  *stat;       /* +0x08 */
    u32         bits;       /* +0x0c */
} LfatfsChstatArg;

/*
 * 0x50a0 : apply the requested stat changes to the on-disk directory entry. The
 * selected members of *stat (bits: 1 mode, 2 attributes, 8 creation time,
 * 0x10 access date, 0x20 write time) are merged into the entry, which is read,
 * modified, and written back. A chstat on the volume root is a silent no-op.
 */
static int lfatfsRealChstat(SceIoIob *iob, const char *path, SceIoStat *stat, u32 bits)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    LfatfsNode *node = NULL;
    u8  entry[32];
    int idx, ret, level;

    if (stat == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    idx = iob->i_unit;
    if (idx < 0 || idx >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
    unit = &fs->units[idx];
    if (!(unit->flags & 1))
        return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;

    ret = lfatfsResolvePath(iob, &node, unit, path, NULL);
    if (ret < 0)
        return ret;

    /* a chstat on the volume root directory is accepted but changes nothing */
    if ((node->dirEntry[0x0b] & 0x10) && node->startCluster == 0) {
        lfatfsFreeNode(node);
        return 0;
    }

    ret = lfatfsReadData(unit, (int)node->entryCluster, (int)node->entryOffset, entry, 32);
    if (ret < 0) {
        lfatfsFreeNode(node);
        return ret;
    }

    if (bits & 1) {                                 /* mode -> read-only attribute bit */
        entry[0x0b] &= (u8)~1;
        if (!(stat->st_mode & 0x80))
            entry[0x0b] |= 1;
    }
    if (bits & 2) {                                 /* file attribute bits */
        if (entry[0x0b] & 0x6) {                    /* system/hidden entry: privileged only */
            level = sceIoGetIobUserLevel(iob);
            if (level != 4 && level != 8)
                return SCE_ERROR_ERRNO_NO_PERM;     /* node intentionally not freed (matches retail) */
        }
        entry[0x0b] = (u8)((entry[0x0b] & 0xd8) | ((u8)stat->st_attr & 0x27));
    }
    if (bits & 8) {                                 /* creation time */
        lfatfsDateTimeToFat(&stat->st_ctime, &entry[16], &entry[14]);
        entry[13] = (stat->st_ctime.microsecond <= 999999)
                  ? (u8)(stat->st_ctime.microsecond / 10000) : 0;
    }
    if (bits & 0x10)                                /* access date */
        lfatfsDateTimeToFat(&stat->st_atime, &entry[18], NULL);
    if (bits & 0x20)                                /* write date and time */
        lfatfsDateTimeToFat(&stat->st_mtime, &entry[24], &entry[22]);

    ret = lfatfsWriteDataInner(unit, (int)node->entryCluster, (int)node->entryOffset, entry, 32);
    if (ret < 0) {
        lfatfsFreeNode(node);
        return ret;
    }
    lfatfsFreeNode(node);
    return 0;
}

/* 0x34dc : unpack the Chstat request and run it on the extended kernel stack */
static s32 lfatfsChstatWorker(void *argp)
{
    LfatfsChstatArg *arg = (LfatfsChstatArg *)argp;

    return lfatfsRealChstat(arg->iob, arg->path, arg->stat, arg->bits);
}

/*
 * 0x2428 : the chstat device op. Checks the caller's write permission, then
 * takes the power lock and driver mutex and applies the change on an extended
 * kernel stack.
 */
static int lfatfsDrvChstat(SceIoIob *iob, char *path, SceIoStat *stat, u32 bits)
{
    LfatfsChstatArg arg;
    int ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob = iob;
    arg.path = path;
    arg.stat = stat;
    arg.bits = bits;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsChstatWorker, &arg);
    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/* 0x2518 : rename is not supported by the flashfat filesystem. */
static int lfatfsDrvRename(SceIoIob *iob, const char *oldName, const char *newName) { (void)iob; (void)oldName; (void)newName; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/* 0x2524 : chdir is not supported by the flashfat filesystem. */
static int lfatfsDrvChdir(SceIoIob *iob, char *path) { (void)iob; (void)path; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }
/*
 * 0x2530 : mount a flashfatN: filesystem backed by an lflash0:0,N block
 * device. The (blockDev, fs) pair is checked against the six fixed names, the
 * caller must be at VSH or kernel level, and the work runs on an extended
 * kernel stack under the global mutex and a power lock.
 */
static int lfatfsDrvMount(SceIoIob *iob, const char *blockDev, const char *fs, int mode, void *unk1, int unk2)
{
    /* blockDev is the "flashfatN:" name, fs the backing "lflash0:0,N" device */
    static const char *const fsNames[6] = {
        "flashfat0:", "flashfat1:", "flashfat2:",
        "flashfat3:", "flashfat4:", "flashfat5:"
    };
    static const char *const devNames[6] = {
        "lflash0:0,0", "lflash0:0,1", "lflash0:0,2",
        "lflash0:0,3", "lflash0:0,4", "lflash0:0,5"
    };
    LfatfsMountArg arg;
    int level, i, ret;

    for (i = 0; i < 6; i++) {
        if (strcmp(blockDev, fsNames[i]) == 0 && strcmp(fs, devNames[i]) == 0)
            break;
    }
    if (i == 6)
        return SCE_ERROR_ERRNO_NO_PERM;

    level = sceIoGetIobUserLevel(iob);
    if (level != SCE_USER_LEVEL_VSH && level != 8 /* kernel */)
        return SCE_ERROR_ERRNO_NO_PERM;

    sceKernelPowerLock(0);
    ret = sceKernelLockMutex(g_mutex, 1, 0);
    if (ret != 0) {
        sceKernelPowerUnlock(0);
        return ret;
    }

    arg.iob      = iob;
    arg.blockDev = blockDev;
    arg.fs       = fs;
    arg.mode     = mode;
    arg.unk1     = unk1;
    arg.unk2     = unk2;
    ret = sceKernelExtendKernelStack(0x1000, lfatfsMountWorker, &arg);

    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/* arguments handed to the umount worker through sceKernelExtendKernelStack */
typedef struct {
    SceIoIob   *iob;
    const char *blockDev;
} LfatfsUmountArg;

/*
 * Umount worker (retail trampoline 0x353c folds into the real worker 0x5b3c).
 * Flushes everything, then tears down the one unit named by the iob: refuses
 * if it is not mounted or still has open files, closes the backing device,
 * drops the unit's cached sectors and clears its in-use bit.
 */
static s32 lfatfsUmountWorker(void *argp)
{
    LfatfsUmountArg *arg = (LfatfsUmountArg *)argp;
    LfatfsFs *fs = &g_lfatfsFs;
    SceIoIob *iob = arg->iob;
    LfatfsUnit *unit;
    LfatfsBuf *b;
    int index;

    lfatfsCloseAll();

    index = iob->i_unit;
    if (index < 0 || index >= fs->unitCount)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;

    unit = &fs->unitScan[index];
    if (!(unit->flags & 1))
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    if (unit->openCount > 0)
        return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;

    sceIoClose(unit->fd);

    for (b = fs->bufList; b != NULL; b = b->next) {
        if (b->unit == unit)
            b->sector = -1;
    }

    unit->flags &= ~1u;
    return 0;
}

/*
 * 0x2774 : SceIoDrv umount entry. Permission-gates the caller, serialises on
 * the driver mutex and runs the teardown on an extended kernel stack.
 */
static int lfatfsDrvUmount(SceIoIob *iob, char *blockDev)
{
    LfatfsUmountArg arg;
    int level, ret;

    level = sceIoGetIobUserLevel(iob);
    if (level != SCE_USER_LEVEL_VSH && level != 8)
        return SCE_ERROR_ERRNO_NO_PERM;

    sceKernelPowerLock(0);
    if (sceKernelLockMutex(g_mutex, 1, 0) != 0) {
        sceKernelPowerUnlock(0);
        return SCE_ERROR_ERRNO_IO_ERROR;
    }

    arg.iob      = iob;
    arg.blockDev = blockDev;
    ret = sceKernelExtendKernelStack(0x1000, lfatfsUmountWorker, &arg);

    lfatfsFlush();
    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/*
 * 0x41f8 : number of free clusters. Mounted units keep a running count in
 * unk5c (-1 = unknown, e.g. right after mount); when it is stale the whole FAT
 * is scanned once and the result cached.
 */
static int lfatfsCountFreeClusters(LfatfsUnit *unit)
{
    int count;
    int cluster;

    if (unit->unk5c != -1)
        return unit->unk5c;

    if ((int)unit->maxCluster <= 2) {
        unit->unk5c = 0;
        return 0;
    }

    count = 0;
    for (cluster = 2; cluster < (int)unit->maxCluster; cluster++) {
        if (lfatfsReadFatEntry(unit, cluster) == 0)
            count++;
    }
    unit->unk5c = count;
    return count;
}

/*
 * 0x4288 : number of free (unused or deleted) entries in the fixed-size root
 * directory. The region is read one 32-byte entry at a time; an entry is free
 * when its first byte is 0x00 (never used) or 0xe5 (deleted).
 */
static int lfatfsCountFreeRootEntries(LfatfsUnit *unit)
{
    u8 entry[32];
    int base = (int)(unit->rootDirSector << unit->sectorShift);
    int count = 0;
    int i;

    for (i = 0; i < (int)unit->rootEntCnt; i++) {
        if (lfatfsReadRange(unit, base + i * 32, entry, 32) >= 0 &&
            (entry[0] == 0x00 || entry[0] == 0xe5))
            count++;
    }
    return count;
}

/*
 * Fill the five-word free-space report shared by devctl 0x3d814 and ioctl
 * 0x3d014 / 0x3d814: [0] bytes per cluster, [1] used clusters, [2] free
 * clusters, [3] used root-directory entries, [4] free root-directory entries.
 */
static void lfatfsFillFsInfo(LfatfsUnit *unit, u32 *out)
{
    int freeClusters = lfatfsCountFreeClusters(unit);
    int freeRoot;

    out[0] = unit->clusterBytes;
    out[2] = (u32)freeClusters;
    out[1] = unit->maxCluster - (u32)freeClusters - 2;
    freeRoot = lfatfsCountFreeRootEntries(unit);
    out[4] = (u32)freeRoot;
    out[3] = unit->rootEntCnt - (u32)freeRoot;
}

/*
 * 0x558 : flush the sector cache of every mounted unit, ignoring individual
 * errors.
 */
static int lfatfsFlushAllUnits(void)
{
    LfatfsFs *fs = &g_lfatfsFs;
    int i;

    for (i = 0; i < fs->unitCount; i++) {
        if (fs->unitScan[i].flags & 1)
            lfatfsFlushUnit(&fs->unitScan[i]);
    }
    lfatfsFlush();
    return 0;
}

/*
 * 0x8ecc : release the NAND lock and wake every thread blocked on the lflash
 * access semaphore. Used by the "cancel outstanding I/O" control command.
 */
static void lfatfsWakeNand(void)
{
    s32 waiters = 0;

    sceNandUnlock();
    sceKernelCancelSema(g_lflashDev.sema, 1, &waiters);
}

/*
 * 0x3178 : the flashfat devctl back-end, run under the driver mutex. Only a
 * small, fixed set of commands is recognised; anything else is rejected.
 */
static int lfatfsRealDevctl(SceIoIob *iob, const char *devname, int cmd,
                            void *argp, int arglen, void *bufp, int buflen)
{
    LfatfsFs *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    int idx;
    int ret;

    (void)devname;
    (void)argp;
    (void)arglen;

    switch (cmd) {
    case 0x100:         /* flush every mounted unit */
    case 0x5802:
        ret = lfatfsFlushAllUnits();
        if (ret < 0)
            return ret;
        lfatfsFlush();
        return 0;

    case 0xb803: {      /* wake anything blocked on the device and release it */
        s32 waiters = 0;
        lfatfsWakeNand();
        sceKernelCancelMutex(g_mutex, 1, &waiters);
        if (waiters > 0)
            sceKernelPowerUnlock(0);
        return 0;
    }

    case 0x3d814:       /* report free space / root-directory usage */
        if ((u32)buflen < 20)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        idx = iob->i_unit;
        if (idx < 0 || idx >= fs->unitCount)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        unit = &fs->unitScan[idx];
        if (!(unit->flags & 1))
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        if (bufp == NULL)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        lfatfsFillFsInfo(unit, (u32 *)bufp);
        return 0;

    case 0x208813:      /* only valid on the internal unit of a retail console */
        if (sceSysregGetTachyonVersion() > 0x004FFFFF && iob->i_unit == 3)
            return 0;
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    case 0x208820:      /* accepted, nothing to do */
        return 0;

    default:
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    }
}

/*
 * 0x286c : devctl driver entry. Unlike the mutating file operations it does not
 * check write permission; it only takes the power lock and driver mutex and
 * runs the back-end directly (no extra kernel stack).
 */
static int lfatfsDrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    int ret;

    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    lfatfsFlush();
    ret = lfatfsRealDevctl(iob, dev, cmd, indata, (int)inlen, outdata, (int)outlen);
    lfatfsFlush();

    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}
/*
 * 0x72f8 : permission gate for the privileged ioctl 0x208082. It is allowed on
 * unit 2 (the IPL/kernel partition), or on unit 3 of a retail console (one whose
 * Tachyon version is above the development-board range).
 */
static int lfatfsIoctlAuth(SceIoIob *iob)
{
    if (iob->i_unit == 2)
        return 0;
    if (sceSysregGetTachyonVersion() > 0x004FFFFF && iob->i_unit == 3)
        return 0;
    return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
}

/*
 * 0x70f8 : ioctl commands that act on the unit backing an open file - the
 * free-space query (0x3d014 / 0x3d814) and the filename-matching selectors
 * (0x55465400..0x55465403). argp is the caller's argument/output buffer.
 */
static int lfatfsIoctlQuery(SceIoIob *iob, int cmd, void *argp)
{
    LfatfsUnit *unit = ((LfatfsNode *)iob->i_private)->unit;

    switch (cmd) {
    case 0x3d014:               /* query free clusters / root entries */
    case 0x3d814:
        if (argp == NULL)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        lfatfsFillFsInfo(unit, (u32 *)argp);
        return 0;

    case 0x208003:              /* accepted no-ops */
    case 0x208006:
    case 0x208007:
    case 0x208008:
    case 0x208009:
    case 0x208020:
        return 0;

    case 0x208013:              /* privileged, retail unit 3 only */
    case 0x208082:
        if (sceSysregGetTachyonVersion() > 0x004FFFFF && iob->i_unit == 3)
            return 0;
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    case 0x55465400:            /* match 8.3 short names only */
        unit->nameMode = 1;
        unit->charConv = NULL;
        unit->reserved270 = 0;
        return 0;

    case 0x55465401:            /* match using the single-byte charset */
        unit->nameMode = 2;
        unit->charConv = NULL;
        unit->reserved270 = 0;
        return 0;

    case 0x55465402:            /* match wide names through a caller-supplied converter */
        if (argp == NULL)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        unit->nameMode  = 3;
        unit->charConv  = (s32 (*)(u16))argp;
        return 0;

    case 0x55465403:
        if (argp == NULL)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        unit->nameMode = 3;
        return 0;

    default:
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    }
}

/*
 * 0x432c : the ioctl back-end, run under the driver mutex. Besides the per-file
 * queries forwarded to lfatfsIoctlQuery it exposes device-wide controls: flush a
 * unit (0x5001), wake and release blocked callers (0xb803), and explicitly take
 * (0xb804) or drop (0xb805) the driver lock. Only the command and the output
 * buffer (bufp/buflen) are used; the input argument pair is ignored.
 */
static int lfatfsRealIoctl(SceIoIob *iob, int cmd, void *argp, int arglen,
                           void *bufp, int buflen)
{
    LfatfsFs   *fs = &g_lfatfsFs;
    LfatfsUnit *unit;
    int idx;
    int ret;

    (void)argp;
    (void)arglen;

    switch (cmd) {
    case 0x3d014:               /* free-space query; output buffer must hold 20 bytes */
        if ((u32)buflen < 20)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        return lfatfsIoctlQuery(iob, cmd, bufp);

    case 0x3d814:
    case 0x55465400:
    case 0x55465401:
    case 0x55465402:
    case 0x55465403:
        return lfatfsIoctlQuery(iob, cmd, bufp);

    case 0x208082:
        return lfatfsIoctlAuth(iob);

    case 0x208003:              /* accepted no-ops */
    case 0x208006:
    case 0x208007:
    case 0x208008:
    case 0x208009:
    case 0x208020:
        return 0;

    case 0x208013:              /* privileged, retail unit 3 only */
        if (sceSysregGetTachyonVersion() > 0x004FFFFF && iob->i_unit == 3)
            return 0;
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    case 0x5001:                /* flush the unit named by iob->i_unit */
        idx = iob->i_unit;
        if (idx < 0 || idx >= fs->unitCount)
            return SCE_ERROR_ERRNO_TOO_MANY_OPEN_SYSTEM_FILES;
        unit = &fs->unitScan[idx];
        if (!(unit->flags & 1))
            return SCE_ERROR_KERNEL_NO_SUCH_DEVICE;
        ret = lfatfsFlushUnit(unit);
        if (ret < 0)
            return ret;
        lfatfsFlush();
        return 0;

    case 0xb803: {              /* wake the NAND and release anything blocked on the lock */
        s32 waiters = 0;
        lfatfsWakeNand();
        sceKernelCancelMutex(g_mutex, 1, &waiters);
        if (waiters > 0)
            sceKernelPowerUnlock(0);
        return 0;
    }

    case 0xb804:                /* take the driver lock */
        sceKernelPowerLock(0);
        if (sceKernelLockMutex(g_mutex, 1, NULL) != 0)
            sceKernelPowerUnlock(0);
        return 0;

    case 0xb805:                /* drop the driver lock */
        sceKernelUnlockMutex(g_mutex, 1);
        sceKernelPowerUnlock(0);
        return 0;

    default:
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    }
}

typedef struct {
    SceIoIob *iob;              /* +0x00 */
    int       cmd;              /* +0x04 */
    void     *argp;             /* +0x08 */
    int       arglen;           /* +0x0c */
    void     *bufp;             /* +0x10 */
    int       buflen;           /* +0x14 */
} LfatfsIoctlArg;

/* 0x33d8 : trampoline run on the extended kernel stack. */
static s32 lfatfsIoctlWorker(void *argp)
{
    LfatfsIoctlArg *a = (LfatfsIoctlArg *)argp;
    return lfatfsRealIoctl(a->iob, a->cmd, a->argp, a->arglen, a->bufp, a->buflen);
}

/*
 * 0x1e84 : ioctl entry. Checks write permission, takes the power lock and driver
 * mutex, flushes, then runs the back-end on an extended kernel stack.
 */
static int lfatfsDrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    LfatfsIoctlArg arg;
    int ret;

    ret = lfatfsCheckWritePerm(iob);
    if (ret != 0)
        return ret;
    if (lfatfsLockPower() != 0)
        return SCE_ERROR_ERRNO_IO_ERROR;

    arg.iob    = iob;
    arg.cmd    = cmd;
    arg.argp   = indata;
    arg.arglen = (int)inlen;
    arg.bufp   = outdata;
    arg.buflen = (int)outlen;
    lfatfsFlush();
    ret = sceKernelExtendKernelStack(0x1000, lfatfsIoctlWorker, &arg);
    lfatfsFlush();

    sceKernelUnlockMutex(g_mutex, 1);
    sceKernelPowerUnlock(0);
    return ret;
}

/* 0x293c : cancel is not supported by the flashfat filesystem. */
static int lfatfsDrvCancel(SceIoIob *iob) { (void)iob; return SCE_ERROR_ERRNO_NOT_SUPPORTED; }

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
    dev->mountCount = 0;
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
/*
 * 0x853c : open a partition on the lflash block device. Allocates a scratch
 * buffer for the partition-table scan, runs the mount/bind worker under the
 * device semaphore and frees the scratch buffer. The worker's result is
 * intentionally discarded by retail, so a successful semaphore cycle always
 * reports success; the scratch buffer is leaked only if the semaphore itself
 * fails (matching retail's early returns).
 */
static int lflashDrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode)
{
    LflashDev *dev = &g_lflashDev;
    void *buf;
    int ret;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    buf = lflashFplAlloc("SceLflashArea", dev, &dev->tempPool, 4096);
    if (buf == NULL)
        return SCE_ERROR_ERRNO_NO_MEMORY;

    ret = sceKernelWaitSema(dev->sema, 1, NULL);
    if (ret < 0)
        return ret;

    /* Retail clamps the worker's result against the (zero) permission code and
       then discards it: the open outcome is decided by the handle bind inside. */
    (void)lflashOpenWorker(iob, path, flags, mode, buf);

    ret = sceKernelSignalSema(dev->sema, 1);
    if (ret < 0)
        return ret;

    lflashFreeTempPool(dev);
    return 0;
}
/*
 * 0x9dfc : flush the write-back cache and drop one reference on the pending-sync
 * count. The flush result is intentionally discarded, so the call always
 * succeeds.
 */
static int lflashSync(LflashDev *dev)
{
    lflashFlush(dev);
    if (dev->mountCount != 0)
        dev->mountCount--;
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
    if (dev->mountCount != 0)
        dev->mountCount--;
    ret = lflashFlush(dev);
    return (ret < 0) ? ret : 0;
}

/*
 * ---------------------------------------------------------------------------
 * lflash mount / open closure
 *
 * Opening a partition mounts the device (building the per-zone translation
 * tables either from an on-media LPT summary or by scanning the NAND), then
 * binds a per-open handle onto the requested MBR/EBR partition. Everything
 * here is reachable only from lflashDrvOpen.
 * ---------------------------------------------------------------------------
 */

/* Rotate a 32-bit value right by n (matching the MIPS rorv semantics). */
static u32 lflashRor32(u32 x, u32 n)
{
    n &= 31;
    return n ? ((x >> n) | (x << (32 - n))) : x;
}

/* Little-endian halfword / word loads from an unaligned byte pointer. */
static u32 lflashReadLE16(const u8 *p)
{
    return (u32)(p[0] | (p[1] << 8));
}

static u32 lflashReadLE32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* Compare an 8-byte FAT FsType label, treating NUL bytes as spaces. */
static int lflashFsTypeEquals(const char *want, const u8 *src)
{
    char tmp[8];
    int i;

    for (i = 0; i < 8; i++)
        tmp[i] = (src[i] == 0) ? ' ' : (char)src[i];
    return memcmp(want, tmp, 8) == 0;
}

/*
 * 0x9244 : allocate a single aligned block from a freshly created fixed pool.
 * The pool UID is stored through outUID only once the pool exists; a NULL
 * return means either the pool or the block could not be allocated. The dev
 * argument is accepted for call-site symmetry but ignored (retail reuses the
 * register for the pool's partition id).
 */
static void *lflashFplAlloc(const char *name, LflashDev *dev, SceUID *outUID, u32 size)
{
    LflashFplOptParam opt;
    SceUID uid;
    void *block = NULL;

    (void)dev;
    opt.size = 8;
    opt.align = 0x40;
    uid = sceKernelCreateFpl(name, 1, 0, size, 1, (SceKernelFplOptParam *)&opt);
    if (uid < 0)
        return NULL;
    *outUID = uid;
    if (sceKernelTryAllocateFpl(uid, &block) < 0)
        return NULL;
    return block;
}

/* 0x92b4 : release the zone-descriptor pool, clearing the UID on success. */
static void lflashFreeZonePool(LflashDev *dev)
{
    if (dev->zonePool != 0) {
        if (sceKernelDeleteFpl(dev->zonePool) >= 0)
            dev->zonePool = 0;
    }
}

/* 0x92f8 : release the open scratch-buffer pool, clearing the UID on success. */
static void lflashFreeTempPool(LflashDev *dev)
{
    if (dev->tempPool != 0) {
        if (sceKernelDeleteFpl(dev->tempPool) >= 0)
            dev->tempPool = 0;
    }
}

/*
 * 0x8e20 : derive the two NAND scramble keys for a partition handle from the
 * fuse id. Scrambling is enabled per partition index by a bit in g_bootArg
 * (only the low eight indices can be enabled). The keys mix the fuse halves
 * with index-dependent rotations and fall back to fixed constants when the
 * mix degenerates to zero.
 */
static void lflashDeriveScramble(LflashHandle *h, u32 fuseLow, u32 fuseHigh, int index)
{
    u32 enabled = (u32)(g_bootArg & (1 << index)) & 0xff;
    u32 k0, k1, v;

    if (enabled == 0)
        k0 = 0;
    else {
        v = fuseLow ^ lflashRor32(fuseHigh, (u32)(0 - index * 2));
        k0 = (v != 0) ? v : lflashRor32(0xc4536de6u, (u32)(0 - index));
    }
    h->scramble0 = k0;

    if (enabled == 0)
        k1 = 0;
    else if (index == 3)
        k1 = 0x3c22812au;
    else {
        v = (fuseLow ^ lflashRor32(fuseHigh, (u32)(index * 3))) ^ 0x556d81feu;
        k1 = (v != 0) ? v : lflashRor32(0x556d81feu, (u32)index);
    }
    h->scramble1 = k1;
    if (k1 == 0)
        h->scramble0 = 0;
}

/*
 * 0x9e98 : additive checksum over the LPT summary header. The first 56 bytes
 * are summed as words; the two trailing counts each add a single halfword
 * (sampled once) repeated count/2 times.
 */
static int lflashSummaryChecksum(const u8 *hdr)
{
    u32 sum = 0;
    u32 count;
    u32 i;
    u16 v;

    for (i = 0; i < 56; i += 4)
        sum += *(const u32 *)(hdr + i);

    count = *(const u32 *)(hdr + 0x08);
    if (count != 0) {
        v = **(const u16 *const *)(hdr + 0x38);
        for (i = 0; i < count; i += 2)
            sum += v;
    }

    count = *(const u32 *)(hdr + 0x0c);
    if (count != 0) {
        v = *(const u16 *)(hdr + 0x40);
        for (i = 0; i < count; i += 2)
            sum += v;
    }
    return (int)sum;
}

/*
 * 0x9878 : initialize one zone descriptor from the geometry, allocating its
 * Logical Page Table from the device LPT pool if it does not have one yet and
 * marking every logical slot empty (0xffff). The free list starts empty.
 */
static int lflashZoneInit(LflashDev *dev, LflashZone *zone, u32 zoneIndex)
{
    const u32 *geomRow = dev->geomRow;
    void *lpt = NULL;
    u32 i;

    zone->unk00 = zoneIndex;
    zone->endLogical = (u16)(geomRow[4] * (zoneIndex + 1));
    zone->physBlockEnd = (u16)(geomRow[3] * (zoneIndex + 1));
    zone->baseLogical = (u16)(geomRow[4] * zoneIndex);
    zone->physBlockStart = (u16)(geomRow[3] * zoneIndex);

    if (zone->lpt == NULL) {
        if (sceKernelTryAllocateFpl(dev->lptPool, &lpt) < 0)
            lpt = NULL;
        zone->lpt = (u16 *)lpt;
        if (lpt == NULL)
            return (int)0x80270001;
    }

    for (i = 0; i < geomRow[4]; i++)
        zone->lpt[i] = 0xffff;

    zone->freeTail = NULL;
    zone->freeCount = 0;
    zone->freeHead = NULL;
    return 0;
}

/*
 * 0xa394 : read one block's spare area straight from the NAND (bypassing the
 * LPT). The first four bytes of the raw spare are the ECC/management header;
 * the twelve bytes that follow are copied to the caller. Correctable and
 * uncorrectable ECC statuses are reported verbatim.
 */
static int lflashReadSpare(LflashDev *dev, u32 pageBase, u8 *spareDst, u32 scramble)
{
    u8 localSpare[16];
    int ret;

    if (sceNandLock(0) >= 0)
        sceNandSetScramble(scramble);
    ret = sceNandReadExtraOnly(pageBase + (dev->pagesPerBlock << 6), localSpare, 1);
    sceNandUnlock();
    memcpy(spareDst, localSpare + 4, 12);

    if (ret >= 0)
        return 0;
    if (ret == (int)0x80230003)
        return (int)0x80230003;
    if (ret == (int)0x80230009)
        return (int)0x80230009;
    return ret;
}

/*
 * 0x9958 : scan the physical blocks of one zone and rebuild its LPT from the
 * spare areas. Blocks are accepted when their spare marks them valid, used and
 * owning an in-range logical block. A block that fails ECC, is out of range or
 * is a stale duplicate is erased (recycled to the free list); when two blocks
 * claim the same logical block the newer generation wins. Returns 0 -- but see
 * the Sony bug in the body: a failed LPT allocation is not propagated.
 */
static int lflashZoneScan(LflashDev *dev, u32 zoneIndex, LflashZone *zone)
{
    u8 spare[12];
    u8 spare2[12];
    u32 ppb = dev->pagesPerBlock;
    u32 phys;

    /* Sony bug: retail (0x9958) ignores lflashZoneInit's return, so a failed LPT
       allocation (0x80270001, which leaves zone->lpt NULL) is not caught and the
       loop below dereferences zone->lpt. Reproduced byte-faithfully. */
    lflashZoneInit(dev, zone, zoneIndex);

    for (phys = zone->physBlockStart; phys < zone->physBlockEnd; phys++) {
        u32 logical;
        u16 existing;
        int thisFlag, existFlag, eraseThis;
        int bad;

        sceNandLock(0);
        sceNandSetScramble(0);
        bad = sceNandIsBadBlock(phys * ppb + (ppb << 6));
        sceNandUnlock();
        if (bad != 0)
            continue;

        if (lflashReadSpare(dev, phys * ppb, spare, 0) == (int)0x80230003) {
            lflashEraseBlock(dev, zone, phys);
            continue;
        }
        if (!(spare[10] & 0x80))
            continue;
        if ((spare[10] & 0x60) != 0x60)
            continue;

        logical = lflashGetBE16(spare);
        if (logical == 0xffff || logical < zone->baseLogical || logical >= zone->endLogical) {
            lflashEraseBlock(dev, zone, phys);
            continue;
        }

        existing = zone->lpt[logical - zone->baseLogical];
        if (existing == 0xffff) {
            lflashLptStore(zone, logical, (u16)phys);
            continue;
        }

        lflashReadSpare(dev, existing * ppb, spare2, 0);
        thisFlag = spare[10] & 0x10;
        existFlag = spare2[10] & 0x10;
        if (thisFlag != existFlag)
            eraseThis = ((u16)phys < existing);
        else
            eraseThis = (thisFlag != 0);

        if (eraseThis)
            lflashEraseBlock(dev, zone, phys);
        else {
            lflashEraseBlock(dev, zone, existing);
            lflashLptStore(zone, logical, (u16)phys);
        }
    }
    return 0;
}

/*
 * 0x9b40 : fill any holes left in a zone's LPT after the scan. Each unmapped
 * logical block is backed by a fresh block popped from the free list, erased
 * and written out. Runs out of free blocks -> no-free-space error.
 */
static int lflashZoneFinalize(LflashDev *dev, LflashZone *zone)
{
    u32 ppb;
    u32 logical;
    int freeBlock;
    int ret;

    if (zone->freeCount == 0)
        return SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE;
    if (zone->baseLogical >= zone->endLogical)
        return 0;

    for (logical = zone->baseLogical; logical < zone->endLogical; logical++) {
        if (zone->lpt[logical - zone->baseLogical] != 0xffff)
            continue;

        freeBlock = lflashFreeListPop(dev, zone);
        /* lflashFreeListPop returns 1 (not 0xffff) when empty, so this guard is
           dead in practice; kept to mirror retail's 0x9b40. */
        if (freeBlock == 0xffff)
            return SCE_ERROR_ERRNO_DEVICE_NO_FREE_SPACE;

        lflashCacheFill(dev, (u32)freeBlock, 0);
        ppb = dev->pagesPerBlock;
        sceNandLock(1);
        sceNandEraseBlock((u32)freeBlock * ppb + (ppb << 6));
        sceNandUnlock();

        ret = lflashWriteBlock(dev, (u32)freeBlock, logical);
        if (ret != 0)
            return ret;
        lflashLptStore(zone, logical, (u16)freeBlock);
        if (zone->freeCount == 0)
            return (int)0x80270001;
    }
    return 0;
}

/*
 * 0x80d0 : fast-mount path. If the kernel handed us a valid on-media LPT
 * summary (two magic words plus a matching checksum), load each zone's LPT and
 * free list straight from it instead of scanning the NAND. Returns 0 on a
 * successful fast mount, or a non-zero 0x8027011x code when the summary is
 * absent or corrupt (so the caller falls back to a full scan).
 */
static int lflashParseSummary(LflashDev *dev, const u8 *hdr)
{
    const u32 *geomRow = dev->geomRow;
    SceUID uid;
    const u16 *summaryLpt;
    const u16 *fl;
    LflashZone *zone;
    u32 zi, i, count;

    if (hdr == NULL)
        return (int)0x80270110;
    if (*(const u32 *)(hdr + 0x00) != 0x5c2f430b)
        return (int)0x80270110;
    if (*(const u32 *)(hdr + 0x34) != 0x78a4db53)
        return (int)0x80270110;
    if (*(const u32 *)(hdr + 0x3c) != (u32)lflashSummaryChecksum(hdr))
        return (int)0x80270111;

    uid = sceKernelCreateFpl("SceLflashLPTFree", 1, 0, sizeof(LflashFreeNode),
                             (geomRow[3] - geomRow[4]) * geomRow[2], NULL);
    if (uid >= 0)
        dev->nodePool = uid;

    summaryLpt = *(const u16 *const *)(hdr + 0x38);
    fl = (const u16 *)(hdr + 64);
    zone = dev->zones;

    for (zi = 0; zi < geomRow[2]; zi++) {
        const u16 *src;

        lflashZoneInit(dev, zone, zi);
        src = summaryLpt + geomRow[4] * zi;
        for (i = 0; i < geomRow[4]; i++)
            zone->lpt[i] = src[i];

        count = fl[1];
        fl += 2;
        for (i = 0; i < count; i++)
            lflashFreeListPush(dev, zone, *fl++);

        zone++;
    }
    return 0;
}

/*
 * 0x7f9c : allocate the per-device mount buffers. Creates the LPT fixed pool,
 * the zone-descriptor array (if not already present) and the combined block /
 * spare / page scratch buffer, carving the latter into its 64-byte-aligned
 * regions. Always succeeds (allocation failures are tolerated here and caught
 * later when the buffers are used).
 */
static int lflashZoneDescAlloc(LflashDev *dev)
{
    const u32 *geomRow = dev->geomRow;
    LflashFplOptParam opt;
    SceUID uid;
    u32 alignBlock, alignSpare, alignPage;
    u8 *buf;

    dev->cachePhysical = 0xffff;
    dev->cacheLogical = 0xffff;

    opt.size = 8;
    opt.align = 0x40;
    uid = sceKernelCreateFpl("SceLflashLPT", 1, 0, geomRow[4] * 2, geomRow[2],
                             (SceKernelFplOptParam *)&opt);
    if (uid >= 0)
        dev->lptPool = uid;

    if (dev->zones == NULL)
        dev->zones = lflashFplAlloc("SceLflashSegment", dev, &dev->zonePool,
                                    geomRow[2] * sizeof(LflashZone));

    alignBlock = (dev->blockSize + 63) & ~63u;
    alignSpare = (dev->pagesPerBlock * 12 + 63) & ~63u;   /* 12 spare bytes / page */
    alignPage = (dev->pageSize + 63) & ~63u;
    dev->unk08 = alignBlock + alignSpare + alignPage + 64;

    buf = lflashFplAlloc("SceLflashBuffer", dev, &dev->descPool, dev->unk08);
    dev->dataBuf = buf;
    dev->spareBuf = buf + alignBlock;
    dev->unk14 = (u32)(buf + alignBlock + alignSpare);
    dev->unk18 = (u32)(buf + alignBlock + alignSpare + alignPage);
    return 0;
}

/*
 * 0x7d6c : build the per-zone translation tables. Allocates and clears the
 * zone array, then tries the fast-mount summary; failing that, scans every
 * zone from the NAND. A scan failure unwinds the LPTs and the zone array.
 */
static int lflashBuildZones(LflashDev *dev)
{
    const u8 *hdr;
    u32 z, i;

    if (dev->zones == NULL) {
        dev->zones = lflashFplAlloc("SceLflashSegment", dev, &dev->zonePool,
                                    dev->geomRow[2] * sizeof(LflashZone));
        if (dev->zones == NULL)
            return (int)0x80270001;
    }

    memset(dev->zones, 0, dev->geomRow[2] * sizeof(LflashZone));

    hdr = (const u8 *)sceKernelInitLptSummary();
    if (lflashParseSummary(dev, hdr) == 0)
        return 0;       /* a valid on-media summary skips the NAND scan */

    for (z = 0; z < dev->geomRow[2]; z++) {
        /* lflashZoneScan always returns 0; the cleanup below is kept for
           structural fidelity with retail's 0x7e70 tail. */
        if (lflashZoneScan(dev, z, &dev->zones[z]) != 0) {
            for (i = 0; i < dev->geomRow[2]; i++) {
                if (dev->zones[i].lpt != NULL) {
                    sceKernelFreeFpl(dev->lptPool, dev->zones[i].lpt);
                    dev->zones[i].lpt = NULL;
                }
            }
            if (dev->zones != NULL) {
                lflashFreeZonePool(dev);
                dev->zones = NULL;
            }
            return (int)0x80270001;
        }
    }
    return 0;
}

/* 0x7ee4 : finalize every zone's LPT after the build. */
static int lflashZoneFinalizeAll(LflashDev *dev)
{
    u32 z;
    int ret;

    for (z = 0; z < dev->geomRow[2]; z++) {
        ret = lflashZoneFinalize(dev, &dev->zones[z]);
        if (ret < 0)
            return ret;
    }
    return 0;
}

/*
 * 0xa62c : mount the device. Nested mounts just bump the reference count; the
 * first mount allocates the buffers, the free-node pool, disables write
 * protection and builds then finalizes the zone tables.
 */
static int lflashMount(LflashDev *dev)
{
    SceUID uid;
    int ret;

    if (dev->mountCount != 0) {
        dev->mountCount++;
        return 0;
    }

    ret = lflashZoneDescAlloc(dev);
    if (ret < 0)
        return ret;

    uid = sceKernelCreateFpl("SceLflashLPTFree", 1, 0, sizeof(LflashFreeNode),
                             (dev->geomRow[3] - dev->geomRow[4]) * dev->geomRow[2], NULL);
    if (uid >= 0)
        dev->nodePool = uid;

    lflashDisableWriteProtect();

    ret = lflashBuildZones(dev);
    if (ret != 0)
        return ret;

    ret = lflashZoneFinalizeAll(dev);
    if (ret != 0)
        return ret;

    dev->mountCount++;
    return 0;
}

/*
 * 0xa758 : bind per-open handles onto the partitions of the device. When flag
 * is set, or the first sector is not an MBR, or it is a bare FAT boot sector,
 * the whole device becomes a single handle. Otherwise the MBR primary entries
 * are bound, extended partitions are walked through their EBR chain, and each
 * handle gets its scramble keys derived from the fuse id. Falls back to the
 * whole-device handle when no partition is bound.
 */
static int lflashBindHandles(LflashDev *dev, u8 *buf, int flag)
{
    u64 fuse = sceSysregGetFuseId();
    u32 fuseLow = (u32)fuse;
    u32 fuseHigh = (u32)(fuse >> 32);
    LflashHandle *h = &dev->handles[0];
    LflashHandle *h0;
    int count = 0;
    u8 ptable[64];
    int e;

    if (flag != 0)
        goto wholeDevice;

    if (lflashReadPages(dev, 0, buf) < 0)
        goto wholeDevice;
    if (lflashReadLE16(buf + 0x1fe) != 0xaa55)
        goto wholeDevice;

    if (buf[0x26] == 0x29) {
        if (lflashFsTypeEquals("FAT12   ", buf + 0x36) ||
            lflashFsTypeEquals("FAT16   ", buf + 0x36))
            goto wholeDevice;
    } else if (buf[0x42] == 0x29) {
        if (lflashFsTypeEquals("FAT32   ", buf + 0x52))
            goto wholeDevice;
    }

    memcpy(ptable, buf + 446, 64);

    for (e = 0; e < 4 && count < 16; e++) {
        const u8 *entry = ptable + e * 16;
        u8 type = entry[4];

        if (type == 0)
            continue;

        if (type == 5 || type == 0x0f) {
            u32 extBase = lflashReadLE32(entry + 8);
            u32 ebrBase = extBase;

            if (lflashReadPages(dev, extBase, buf) < 0)
                continue;

            while (lflashReadLE16(buf + 0x1fe) == 0xaa55) {
                u8 entryType = buf[450];
                u8 linkType;

                if (entryType == 0 || entryType == 5 || entryType == 0x0f)
                    break;

                h->unk00 = (u32)dev;
                count++;
                h->unk04 = buf[450];
                h->baseSector = ebrBase + lflashReadLE32(buf + 454);
                h->sectorCount = lflashReadLE32(buf + 458);
                lflashDeriveScramble(h, fuseLow, fuseHigh, count - 1);
                h++;
                if (count >= 16)
                    goto done;

                linkType = buf[466];
                if (linkType != 5 && linkType != 0x0f)
                    break;
                ebrBase = extBase + lflashReadLE32(buf + 470);
                if (lflashReadPages(dev, ebrBase, buf) < 0)
                    break;
            }
            continue;
        }

        /* primary partition entry */
        h->unk04 = type;
        h->sectorCount = lflashReadLE32(entry + 12);
        h->baseSector = lflashReadLE32(entry + 8);
        h->unk00 = (u32)dev;
        lflashDeriveScramble(h, fuseLow, fuseHigh, count);
        count++;
        h++;
    }

done:
    if (count > 0)
        return 0;

wholeDevice:
    h0 = &dev->handles[0];
    h0->unk04 = 0;
    h0->baseSector = 0;
    h0->unk00 = (u32)dev;
    /* retail-exact: this whole-device fallback stores unk30 - 1, whereas
       lflashOpenWorker (0xa038) stores unk30 (see the Sony bug note there). */
    h0->sectorCount = dev->unk30 - 1;
    h0->scramble0 = 0;
    h0->scramble1 = 0;
    return 0;
}

/*
 * 0xabc8 : minimal strtol used by the lflash path parser. Consumes an optional
 * run of sign characters (each '-' toggling the sign), an optional "0x"/"0"
 * base prefix, then base-16/8/10 digits (lowercase hex only). The parsed value
 * is written through out and the pointer past the last digit is returned.
 */
static const char *lflashStrtol(const char *str, int *out)
{
    const char *p = str;
    int neg = 0;
    int base = 10;
    int c;
    u32 acc;

    *out = 0;

    c = (signed char)*p;
    if (c == '+' || c == '-') {
        for (;;) {
            if (c == '-')
                neg ^= 1;
            c = (signed char)p[1];
            if (c != '+' && c != '-')
                break;
            p++;
        }
        p++;
        c = (signed char)*p;
    }

    if (c == '0') {
        if ((signed char)p[1] == 'x') {
            base = 16;
            p += 2;
        } else {
            base = 8;
            p++;
        }
        c = (signed char)*p;
    }

    acc = 0;
    while (c != 0) {
        int digit;

        if ((u8)(c - '0') < 10)
            digit = c - '0';
        else if ((u8)(c - 'a') < 6)
            digit = c - 'a' + 10;
        else
            break;
        if (digit >= base)
            break;
        acc = acc * (u32)base + (u32)digit;
        p++;
        c = (signed char)*p;
    }

    *out = neg ? -(int)acc : (int)acc;
    return p;
}

/*
 * 0xaa9c : parse an "lflash" open path of the form "<unit>[,<partition>]" or
 * "<unit>,single". The first number is the device unit, the optional second
 * the partition index; the literal "single" selects whole-device mode. Returns
 * 0 on a well-formed path, -1 otherwise.
 */
static int lflashParsePath(const char *path, int *partNum, int *partIdx, int *single)
{
    const char *p;

    *single = 0;
    *partIdx = 0;
    *partNum = 0;

    p = lflashStrtol(path, partNum);
    if (*p == 0)
        return 0;
    if (*p != ',')
        return -1;

    if (strcmp("single", p + 1) == 0) {
        *single = 1;
        return 0;
    }

    p = lflashStrtol(p + 1, partIdx);
    if (*p != 0)
        return -1;
    return 0;
}

/*
 * 0xa038 : the open worker. Mounts the device, parses the path and binds (or
 * selects) the requested partition handle, storing it in SceIoIob::i_private
 * and bumping the open count. On an already-initialized device it selects an
 * existing handle; otherwise it initializes the whole-device handle or binds
 * the partition table. A partition index of -1 means the whole device.
 */
static int lflashOpenWorker(SceIoIob *iob, const char *path, int flags, SceMode mode, void *buf)
{
    LflashDev *dev = &g_lflashDev;
    LflashHandle *h;
    int partNum, partIdx, single;
    int ret;
    u32 f;

    (void)mode;

    if (lflashIobPermCheck(iob) != 0)
        return SCE_ERROR_ERRNO_NO_PERM;

    ret = lflashMount(dev);
    if (ret < 0)
        return ret;

    if (path == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (lflashParsePath(path, &partNum, &partIdx, &single) < 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (!(partIdx < 16))
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    f = dev->unk00;
    if (f & 1) {
        /* device already initialized: select an existing partition handle */
        if (flags & 0x800)
            return SCE_ERROR_ERRNO_DEVICE_BUSY;
        if (f & 0x10)
            return SCE_ERROR_ERRNO_DEVICE_BUSY;
        if (partIdx < 0) {
            if (!(f & 8))
                return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
            partIdx = 0;
        } else {
            if (f & 8)
                return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        }
        h = &dev->handles[partIdx];
        if (h->unk00 == 0)
            return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
        iob->i_private = h;
        dev->openCount++;
        return 0;
    }

    /* device not initialized yet: build the partition handles */
    if (partIdx < 0) {
        h = &dev->handles[0];
        h->unk04 = 0;
        h->baseSector = 0;
        dev->unk00 = f | 8;
        h->unk00 = (u32)dev;
        /* Sony bug: retail's two whole-device paths disagree -- this one
           (openWorker @0xa038) stores unk30, while lflashBindHandles (0xa758)
           stores unk30 - 1. Both reproduced byte-faithfully. */
        h->sectorCount = dev->unk30;
        h->scramble1 = 0;
        h->scramble0 = 0;
        partIdx = 0;
    } else {
        lflashBindHandles(dev, (u8 *)buf, single);
    }

    h = &dev->handles[partIdx];
    if (h->unk00 == 0)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    f = dev->unk00;
    dev->unk00 = (flags & 0x800) ? (f | 0x11) : (f | 1);
    iob->i_private = h;
    dev->openCount++;
    return 0;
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
        /* Sony bug: lflashFreeListPop returns 1 (not 0xffff) on an empty free
           list, so this guard is dead in retail (0x9554) too and an exhausted
           zone is mishandled as in retail. Reproduced byte-faithfully. */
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
 * The range test (ceil(end/512) >= sectorCount) is retail-exact: it rejects an
 * access ending on the final sector, exactly as retail -- not an off-by-one to
 * "fix" here. The same test guards the write and lseek paths below.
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
 * count; the number of whole pages written is returned. The range test is
 * retail-exact (see lflashDrvRead @0x8778).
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
 * (rounded up to whole 512-byte sectors). The position lives in the IOB. The
 * range test is retail-exact (see lflashDrvRead @0x8778).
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
