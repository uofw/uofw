/* Copyright (C) 2011 - 2024 The uOFW team
   See the file COPYING for copying permission.
*/

/**
 * umd9660.c - UMD ISO9660 filesystem driver (sceUmd9660_driver).
 *
 * Registers the "umd" device with IoFileMgr, parses the ISO9660 Primary
 * Volume Descriptor of a UMD disc and serves raw file open/read/ioctl/devctl
 * requests. Disc sectors are read through sceUmdMan_driver and cached through
 * sceUmdCache_driver. Dual-layer UMD discs (USER_L0.IMG / USER_L1.IMG /
 * CONT_L0.IMG container images) and UMD_AUTH.DAT authentication are handled
 * here as well.
 *
 * Reverse engineered from the retail 6.60 module. Field offsets and call order
 * are kept byte-accurate against the 6.60 layout.
 */

#include <common_imp.h>
#include <interruptman.h>
#include <iofilemgr_kernel.h>
#include <mediaman_kernel.h>
#include <modulemgr_init.h>
#include <modulemgr_kernel.h>
#include <sysmem_kdebug.h>
#include <sysmem_kernel.h>
#include <sysmem_sysclib.h>
#include <sysmem_utils_kernel.h>
#include <threadman_kernel.h>
#include <umd_error.h>
#include <umdman.h>

SCE_MODULE_INFO("sceUmd9660_driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP |
                SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 6);
SCE_MODULE_BOOTSTART("umd9660Init");
SCE_MODULE_REBOOT_BEFORE("umd9660RebootBefore");
SCE_SDK_VERSION(SDK_VERSION);

/* ISO9660 Standard Identifier ("CD001"). */
#define ISO9660_STANDARD_ID "CD001"

/* Maximum file-unit number accepted by the "umd" device (iob->i_unit < 8). */
#define UMD9660_MAX_FILES 8

/* Value of Umd9660File.state for an open file handle. */
#define UMD9660_FILE_OPEN 128

/* Sentinel written to Umd9660Mgr.discChangeFlag by the eject/insert callback. */
#define UMD9660_DISC_CHANGED 0x5678

/*
 * Load-time value of Umd9660Mgr.discChangeFlag: the UMD-cache-driver state word
 * starts "not yet probed". sceUmd9660_driver_44FD6377 resolves it on its first
 * call (searching for "sceUmdCache_driver") and latches it to UMD9660_DISC_CHANGED
 * (present) or 0 (absent). Retail carries this in the module's .data image; a
 * zero start would make the first probe report "absent" and never latch.
 */
#define UMD9660_CACHE_UNPROBED 15

/*
 * sceUmdMan_driver entry points imported by this module but not declared in
 * umdman.h; declared here with their observed ABI. The stub import library
 * exports them under exactly these sceUmdMan_driver_<NID> symbol names.
 */
extern s32 sceUmdMan_driver_4FB913A3(void);     /* sceUmdManGetIntrStateFlag */
extern s32 sceUmdMan_driver_8FF7C13A(void);     /* sceUmdManGetProcessingTaskId */
extern void *sceUmdMan_driver_B0A43DA7(void);   /* sceUmdManSignalSema (returns the drive context) */
extern s32 sceUmdMan_driver_0DC8D26D(void);     /* sceUmdManWaitSema */

/*
 * sceUmdMan_driver read-engine and error-recovery entry points. Raw NIDs match
 * the stub import library symbols; the names given in comments are the ones the
 * umdman module (issue #35) assigns. sceUmdExecRead10Cmd uses the PSP extended
 * register-argument convention (arguments 5..7 passed in t0/t1/t2); declared
 * here with the plain o32 prototype, which is self-consistent across uOFW.
 */
extern s32 sceUmdMan_driver_E3716915(void *drive, const void *scsiCmd, void *workBuf,
                                     u32 byteOffset, void *outBuf, void *altBuf, s32 mode); /* sceUmdExecRead10Cmd */
extern s32 sceUmdMan_driver_2CBE959B(void *drive, void *senseBuf, s32 len); /* sceUmdExecReqSenseCmd */
extern s32 sceUmdMan_driver_9F106F73(void);                 /* sceUmdManPollSema */
extern SceUID sceUmdMan_driver_6519F8D1(SceUInt usec);      /* sceUmdManSetAlarm */
extern s32 sceUmdMan_driver_709E7035(SceUID alarm);         /* sceUmdManCancelAlarm */
extern s32 sceUmdMan_driver_1F9AFFF4(s32 arg);              /* sceUmdManMediaPresent */
extern void *sceUmdMan_driver_47E2B6D8(s32 arg);            /* return a drive context to attach to a pool entry */
extern s32 sceUmdMan_driver_1FE34641(void);                 /* sceUmdManSoftReset */
extern s32 sceUmdMan_driver_2CE918B1(void);                 /* sceUmdManGetCommandTimerFlag */
extern s32 sceUmdMan_driver_17F40D76(void);                 /* raw */
extern s32 sceUmdMan_driver_C8D137FA(const void *senseBuf); /* map SCSI sense data to an error code */
extern s32 sceUmdMan_driver_77E81350(void *drive, const void *scsiCmd); /* execute a short SCSI command */
extern u32 sceUmdMan_driver_F31D8208(void);                 /* base LBA offset for the current medium */
extern void *sceUmdMan_driver_D1478023(void);               /* return the current drive context */
extern s32 sceUmdMan_driver_3A05AC3C(void);                 /* a cached disc-info snapshot is available */
extern s32 sceUmdMan_driver_78287331(SceUmdDiscInfo *info); /* fill a UMD disc-info buffer from the drive */
extern s32 sceUmdMan_driver_3A6DE7D6(void *cb, void *ctx);  /* register the DVD-cache mount callback */
extern s32 sceUmdMan_driver_57FDAC38(void);                 /* unregister the DVD-cache mount callback */
extern s32 sceUmdMan_driver_B01F65CE(void *drive, u32 lba, s32 flags); /* position + read the medium at an LBA */

/*
 * sceUmdMan_driver management / drive-control entry points reached by the
 * devctl cluster (df_devctl). Raw NIDs match the stub import library symbols.
 */
extern s32 sceUmdMan_driver_CB794884(s32 kind);             /* probe medium presence before a mount */
extern s32 sceUmdMan_driver_BE985DA1(void *drive, s32 a0, s32 a1, s32 a2,
                                     s32 a3, s32 a4);       /* 5-word drive command */
extern s32 sceUmdMan_driver_EEBF3121(void *drive, s32 op); /* issue a drive command */
extern s32 sceUmdMan_driver_C615D6C9(void *drive, const void *cmd); /* issue a 12-byte command block */
extern s32 sceUmdMan_driver_F62A8245(void *drive, s32 a, s32 b, s32 c); /* 3-word drive command */
extern s32 sceUmdMan_driver_43894A44(void *drive);         /* drive command */
extern s32 sceUmdMan_driver_CADCF4E0(void *drive);         /* drive command */
extern s32 sceUmdMan_driver_88162E10(void *drive);         /* drive command */
extern s32 sceUmdMan_driver_1EC3FD42(void *drive);         /* drive command */
extern s32 sceUmdMan_driver_32FB5BB9(void *drive, void *arg); /* drive command with a caller buffer */
extern s32 sceUmdMan_driver_806CE160(s32 mode);            /* select a drive mode index (0..2) */
extern s32 sceUmdMan_driver_0F648A61(void);                /* read a drive status word */
extern s32 sceUmdMan_driver_7BD87F0C(s32 type);            /* drive command keyed on the medium type byte */
extern s32 sceUmdMan_driver_A684063D(void *drive, s32 arg); /* drive command */
extern s32 sceUmdMan_driver_E779ECEF(void *drive, SceSize outlen, void *outdata); /* fill an output buffer */
extern s32 sceUmdMan_driver_B8DC7B48(void *out);           /* copy the cached disc-info snapshot out */
extern s32 sceUmdMan_driver_D372D6F3(void *drive);         /* kick a status poll */
extern s32 sceUmdMan_driver_EB0841CE(void *drive, const void *cmd, void *resp); /* read a disc structure */
extern s32 sceUmdMan_driver_BEEE1B85(void *drive, s32 op, const void *cmd, s32 len,
                                     s32 a4, s32 a5);       /* media descriptor command */

/*
 * sceUmdCache_driver entry points used by the read path (no public header). The
 * stub import library exports them under these sceUmdCache_driver_<NID> names.
 */
extern s32 sceUmdCache_driver_BBB3F604(void);   /* flush the UMD cache on a disc change */
extern s32 sceUmdCache_driver_CF91F80F(void);   /* refresh the UMD cache after a read */
extern s32 sceUmdCache_driver_BAF33C55(u32 lbn, s32 sectors, s32 bytes, void *buf,
                                       s32 offset, s32 mode);          /* serve a read from cache */
extern void *sceUmdCache_driver_3AD8E403(u32 lbn, s32 sectors, u32 *outFound,
                                         s32 *outBase, s32 *outRet);   /* reserve a cache slot */
extern s32 sceUmdCache_driver_867AD031(s32 bytes, s32 offset, s32 bytesDup, void *buf0,
                                       void *buf, void *buf1, void *slot, s32 mode); /* store into cache */
extern s32 sceUmdCache_driver_95E528B6(s32 cacheBase);  /* commit a stored cache slot */
extern s32 sceUmdCache_driver_FD44548C(u32 lbnLo, u32 lbnHi);  /* is the LBA already cached? */
extern s32 sceUmdCache_driver_1FF73218(void);           /* block until the next read-ahead request */
extern s32 sceUmdCache_driver_4C649052(void *req);      /* dequeue a read-ahead request descriptor */
extern s32 sceUmdCache_driver_0EB8FFF4(u32 lbn, s32 sectors, void *slot); /* release a reserved slot */
extern s32 sceUmdCache_driver_40632C0B(s32 handle, s32 arg);  /* tear down a cache context */
extern s32 sceUmdCache_driver_0E629562(s32 handle);     /* free a cache context */
extern s32 sceUmdCache_driver_2A200660(s32 lba);        /* prime the cache for a start sector */
extern s32 sceUmdCache_driver_0A9E1368(void);           /* kick the cache after a disc change */
extern s32 sceUmdCache_driver_46871FE5(void *volume);   /* register the mounted volume descriptor */
extern s32 sceUmdCache_driver_C024773B(u32 lba, s32 arg2, s32 arg3, s32 mode); /* cache read-structure op */
extern s32 sceUmdCache_driver_755CD150(s32 val, s32 *out); /* query a cache value */
extern s32 sceUmdCache_driver_D53A5C0D(s32 handle);     /* cache op by handle */
extern s32 sceUmdCache_driver_79D5BE47(s32 handle);     /* cache op by handle */

/**
 * Per-open-file descriptor (manager.files[]), pointed to by iob->i_private.
 *
 * 0x68 bytes (stride confirmed from the module_reboot_before array walk).
 * Only the fields used so far are named; see NOTES-umd9660.md.
 */
typedef struct {
    SceOff pos;             /* 0x00: current sector position (LBA), 64-bit */
    char name[0x20];        /* 0x08: device-qualified name, e.g. "umd0:" (snprintf/memcpy) */
    char name2[0x20];       /* 0x28: second copy of the name */
    SceUID sema;            /* 0x48: access semaphore, deleted in module_reboot_before */
    s32 state;              /* 0x4c: UMD9660_FILE_OPEN when the handle is in use (1 = free) */
    s32 unk50;              /* 0x50: (open flags >> 16) & 0xf */
    u32 maxLba;             /* 0x54: last valid sector, used to clamp the read length */
    s32 unk58;              /* 0x58: byte size (sector count << 11), set when flags & 0x4000 */
    void *iob;              /* 0x5c: owning SceIoIob (NULL when the handle is free) */
    void *unit;             /* 0x60: owning drive-pool entry */
    u32 flags;              /* 0x64: read flags (bits 4..7 forwarded to the read dispatch) */
} Umd9660File;              /* 0x68 */

/** Element of the secondary 2-entry pool at manager+0x1c40 (0x68 each). */
typedef struct {
    u8   unk00[0x04];       /* 0x00 */
    char name[0x20];        /* 0x04: device name, "umd%01x:" (snprintf in init) */
    s32  unk24;             /* 0x24: init = -1 */
    s32  unk28;             /* 0x28: init = 1 */
    s32  unk2c;             /* 0x2c: init = 0 */
    s32  unk30;             /* 0x30: init = 0 */
    s32  unk34;             /* 0x34: init = 0 */
    s32  unk38;             /* 0x38: init = 0 */
    u8 unk3c;               /* 0x3c: disc field (manager 0x1418, or drive-ctx+100 when no disc) */
    u8 unk3d;               /* 0x3d: disc field (manager 0x1419, or drive-ctx+101) */
    u8 unk3e;               /* 0x3e: disc field (manager 0x141a, or drive-ctx+102) */
    u8 unk3f;               /* 0x3f: disc field (manager 0x141b, or drive-ctx+103) */
    u8 unk40[0x44 - 0x40];  /* 0x40 */
    s32 unk44;              /* 0x44: disc field (manager 0x1420, or drive-ctx+108) */
    s32 unk48;              /* 0x48: disc field (manager 0x1428, or drive-ctx+116) */
    u8 unk4c[0x58 - 0x4c];  /* 0x4c */
    s32 unk58;              /* 0x58: disc field (manager 0x1424, or drive-ctx+112) */
    s32 unk5c;              /* 0x5c */
    s32 unk60;              /* 0x60: sector count of the mounted volume (read by open) */
    void *drive;            /* 0x64: UMD drive context pointer (NULL when no disc is mounted);
                                     the SCSI request-sense buffer lives at drive+0x28 */
} Umd9660Pool;              /* 0x68 */

/**
 * Sector-read command block, built on the caller stack by umd9660ReadFile and
 * consumed by the read dispatcher. Offsets match the retail stack layout.
 */
typedef struct {
    s32 unk00;              /* 0x00 */
    u32 flags;              /* 0x04: handle flags & 0xf0 */
    u32 lbn;                /* 0x08: start sector */
    s32 sectors;            /* 0x0c: sector count */
    s32 bytes;              /* 0x10: sectors << 11 */
    s32 bytesDup;           /* 0x14: sectors << 11 */
    s32 unk18;              /* 0x18 */
    s32 unk1c;              /* 0x1c */
    s32 unk20;              /* 0x20 */
} Umd9660ReadCmd;

/**
 * SCSI READ(10)-style command descriptor built on the stack by the read engine
 * and handed to sceUmdExecRead10Cmd. 12 bytes.
 */
typedef struct {
    u32 lbnLo;              /* 0x00: start LBA, low 32 bits */
    u32 lbnHi;              /* 0x04: start LBA, high 32 bits */
    u16 sectors;            /* 0x08: sector count */
    u8 flags;               /* 0x0a: (cmd->unk00 & 0xff) << 3 */
    u8 modeByte;            /* 0x0b: transfer mode selector (0 / 32 / 64 / 96) */
    u8 unk0c;               /* 0x0c: trailing byte, zeroed only by the cache worker thread */
} Umd9660ScsiCmd;

/**
 * Error-recovery command block built on the stack and passed to the recovery
 * worker (sub_3cac). Only the fields the read engine writes are named.
 */
typedef struct {
    u8 unk00[0x0c];         /* 0x00 */
    s32 op;                 /* 0x0c: recovery opcode (1 / 2) */
    s32 unk10;              /* 0x10 */
    s32 unk14;              /* 0x14 */
} Umd9660RecoverCmd;        /* 0x18 */

/**
 * Read-ahead request descriptor the cache worker thread keeps on its stack and
 * fills via sceUmdCache_driver_4C649052. Only the fields the thread reads are
 * named; the leading 0x0c bytes are opaque to this module.
 */
typedef struct {
    u8  unk00[0x0c];        /* 0x00 */
    s32 handle;             /* 0x0c: context handle (torn down on a flush request) */
    s32 pace;               /* 0x10: pacing interval base (us, x5 then clamped to 25000) */
    s32 baseLba;            /* 0x14: read-ahead window base LBA */
    s32 span;               /* 0x18: window span (shifted left by 6 to get sectors) */
    s32 mult;               /* 0x1c: window multiplier */
    u16 flush;              /* 0x20: non-zero => flush / disc-change request */
    u16 unk22;              /* 0x22 */
    s32 unk24;              /* 0x24 */
} Umd9660CacheReq;          /* 0x28 */

/**
 * Read descriptor passed to umd9660ReadStackHandler through
 * sceKernelExtendKernelStack, so the transfer runs on a fresh kernel stack.
 */
typedef struct {
    SceIoIob *iob;          /* 0x00 */
    s32 unk04;              /* 0x04 */
    s32 constant36;         /* 0x08: always 36 */
    s32 bytes;              /* 0x0c: sectors << 11 */
    s32 unk10;              /* 0x10 */
    Umd9660ReadCmd *cmd;    /* 0x14 */
    void *buf;              /* 0x18: output buffer */
} Umd9660ReadReq;

/** Sub-context returned by the +0x28 accessor (field +0x10 initialised to 8). */
typedef struct {
    u8 unk00[0x08];
    s32 discType;           /* +0x08: medium-type flag, set at mount (0 when sub_3f04 returns 16) */
    s32 unk0c;              /* +0x0c */
    s32 unk10;              /* +0x10 (manager +0x38): open-handle count, set to 8 in module_start */
    SceUID heapId;          /* +0x14 (manager +0x3c): "SceUmd9660Heap" file heap */
} Umd9660Ctx;               /* 0x18 */

/**
 * One slot of the read-ahead cache directory: a 16-aligned block address plus
 * a valid flag. The driver keeps two of these rings (see Umd9660Mgr).
 */
typedef struct {
    u8  valid;              /* 0x00: 1 when the slot holds a cached block address */
    u8  pad[3];             /* 0x01 */
    u32 addr;               /* 0x04: 16-aligned block address */
} Umd9660CacheBlock;        /* 0x08 */

/**
 * Module-wide manager state (single global instance).
 *
 * The data segment is one dominant global (seg1 memsz 0x1d14). Because the
 * module is built with -G0, every access is lui/%lo with the base supplied by
 * relocation, so the instruction displacements are the field offsets below.
 * Unknown ranges are kept as explicitly-sized gaps so the known offsets stay
 * byte-accurate against the 6.60 retail layout.
 */
typedef struct {
    s32 discChangeFlag;                     /* 0x0000: UMD9660_DISC_CHANGED while a disc swap is pending */
    s32 unk0004;                            /* 0x0004 */
    s32 timeCoeffA;                         /* 0x0008: read-timing fixed-latency coefficient (scratch) */
    s32 timeCoeffB;                         /* 0x000c: read-timing per-op coefficient (scratch) */
    SceSysmemPartitionInfo partInfo;        /* 0x0010: user-memory bounds (queried in start) */
    u8 unk0020[0x08];                       /* 0x0020 */
    Umd9660Ctx ctx;                         /* 0x0028 */
    Umd9660File files[UMD9660_MAX_FILES];   /* 0x0040 .. 0x0380 */
    /* Two 2048-byte sector work buffers used by the read engine. sectorBuf0 ends
       exactly at sectorBuf1, which ends at the cache-state block below. */
    u8 sectorBuf0[0x800];                   /* 0x0380 .. 0x0b80 */
    u8 sectorBuf1[0x800];                   /* 0x0b80 .. 0x1380 */
    /* Read-ahead cache extent descriptor, maintained by the read engine. */
    s32 cachedEndLba;                       /* 0x1380: last LBA covered by the cached extent */
    s32 cachedBaseLba;                      /* 0x1384: first LBA of the cached extent */
    s32 unk1388;                            /* 0x1388 */
    s32 cacheState;                         /* 0x138c: extent reuse state (0 / 2 / 5) */
    s32 engineState;                        /* 0x1390: 32 = idle, 16 = transfer in progress */
    s32 cacheSig;                           /* 0x1394: == 0x1234 enables the integrity watchdog */
    s32 unk1398;                            /* 0x1398 */
    s32 unk139C;                            /* 0x139c: non-zero suppresses the watchdog */
    s32 unk13A0;                            /* 0x13a0 */
    s32 cacheEnabled;                       /* 0x13a4: non-zero when the UMD cache is active */
    u8 unk13a8[0x13b0 - 0x13a8];            /* 0x13a8 */
    SceUID dvdHeap;                         /* 0x13b0: "SceUmd9660Dvd" heap for the DVD-cache mount buffers */
    s32 unk13B4;                            /* 0x13b4 */
    void *dvdBufA;                          /* 0x13b8: CONT_L0.IMG container read buffer (sub_5228) */
    void *dvdBufB;                          /* 0x13bc: UMD_AUTH.DAT read buffer (sub_5adc) */
    u8 unk13C0[0x1418 - 0x13c0];            /* 0x13c0 */
    u8 unk1418;                             /* 0x1418 (getter sub_61c4) */
    u8 unk1419;                             /* 0x1419 (getter sub_61dc) */
    u8 unk141A;                             /* 0x141a (getter sub_61d0) */
    u8 unk141B;                             /* 0x141b (getter sub_61e8) */
    u8 unk141C[0x1420 - 0x141c];            /* 0x141c */
    s32 unk1420;                            /* 0x1420 (getter sub_61ac) */
    /* Disc-layout fields, populated while mounting the UMD (dual-layer aware). */
    s32 unk1424;                            /* 0x1424 (export 7EB57F56): layer-0 sector count */
    s32 unk1428;                            /* 0x1428 (export 40FF9B68) */
    u8 unk142C[0x1434 - 0x142C];            /* 0x142C */
    s32 unk1434;                            /* 0x1434 (export 887C3193): layer-0 base LBA */
    s32 unk1438;                            /* 0x1438 (export C0933C16): layer-1 base LBA */
    s32 unk143C;                            /* 0x143C (export 56D806DD) */
    s32 unk1440;                            /* 0x1440 */
    void *dvdBuf1;                          /* 0x1444: DVD-cache descriptor buffer 1 (2048 bytes) */
    void *dvdBuf2;                          /* 0x1448: DVD-cache descriptor buffer 2 (2048 bytes) */
    u8 unk144c[0x146c - 0x144c];            /* 0x144c */
    u8 dvdCbCtx[0x1470 - 0x146c];           /* 0x146c: context handed to the DVD-cache mount callback */
    s32 unk1470;                            /* 0x1470: read-timing scratch (sector count) */
    s32 unk1474;                            /* 0x1474: read-timing drive state (0 / 2) */
    s32 unk1478;                            /* 0x1478: read-timing flag */
    s32 unk147C;                            /* 0x147c: previous read-end LBA (seek model) */
    s32 lastReadTimeLo;                     /* 0x1480: sceKernelGetSystemTimeWide low word */
    s32 lastReadTimeHi;                     /* 0x1484: sceKernelGetSystemTimeWide high word */
    s32 unk1488;                            /* 0x1488 */
    s32 unk148C;                            /* 0x148c */
    s32 unk1490;                            /* 0x1490 */
    s32 unk1494;                            /* 0x1494 */
    /* Read-ahead cache directory: two block-address rings and their indices. */
    s32 blockCountA;                        /* 0x1498: ring index into blocksA[] */
    s32 blockCountB;                        /* 0x149c: ring index into blocksB[] */
    s32 prefetchBase;                       /* 0x14a0: base address for the prefetch sizer */
    s32 prefetchCount;                      /* 0x14a4: block-list length for the prefetch sizer */
    u8 unk14A8[0x14c0 - 0x14a8];            /* 0x14a8 */
    Umd9660CacheBlock blocksA[232];         /* 0x14c0 .. 0x1c00 */
    Umd9660CacheBlock blocksB[8];           /* 0x1c00 .. 0x1c40 */
    Umd9660Pool pool[2];                    /* 0x1c40 .. 0x1d10 */
    s32 unk1D10;                            /* 0x1d10: prefetch sizer scratch */
} Umd9660Mgr;

/* The .data image initialises the cache-driver state word; the read-timing
   coefficients at 0x8/0xc are scratch (written per read-size class before use). */
static Umd9660Mgr g_umd9660 = { .discChangeFlag = UMD9660_CACHE_UNPROBED };

/* ========================================================================= */
/* Forward declarations                                                      */
/* ========================================================================= */

/* IoFileMgr device-driver callbacks (filled into g_umd9660DrvFuncs). */
static int umd9660DrvInit(SceIoDeviceEntry *entry);
static int umd9660DrvExit(SceIoDeviceEntry *entry);
static int umd9660DrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode);
static int umd9660DrvClose(SceIoIob *iob);
static SceSSize umd9660DrvRead(SceIoIob *iob, void *outdata, SceSize size);
static int umd9660DrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);
static int umd9660DrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);

/* Internal helpers (named by retail address until behaviour is finalised). */
static Umd9660Ctx *umd9660GetCtx(void);               /* sub_1c50 */
static Umd9660Pool *umd9660GetPool(s32 index);        /* sub_1c5c */
static s32 umd9660_sub_61ac(void) __attribute__((noinline)); /* getter: manager field 0x1420 (retail keeps it a standalone fn @0x61ac) */
static u8  umd9660_sub_61c4(void);                    /* getter: manager field 0x1418 */
static u8  umd9660_sub_61d0(void);                    /* getter: manager field 0x141a */
static u8  umd9660_sub_61dc(void);                    /* getter: manager field 0x1419 */
static u8  umd9660_sub_61e8(void);                    /* getter: manager field 0x141b */
static s32 umd9660InsertEjectCb(s32 event, Umd9660Pool *pool, s32 arg2); /* retail callback @0x14c8 */
static s32 umd9660_sub_4b38(s32 handle);              /* sub_4b38: free a cache ctx when the cache driver is present */
static s32 umd9660GetUmdInfoCb(SceUmdDiscInfo *info);  /* GetUMDInfo callback @0x3e04 */

/* Fully-reversed leaves used by the driver callbacks. */
static s32 umd9660CheckOpenFlags(s32 flags);          /* sub_0d58 */
static s32 umd9660CheckUserPtr(const void *ptr);      /* sub_0d74 */
static s32 umd9660IsCacheReady(void);                 /* sub_4a98 */
static s32 umd9660CloseFile(SceIoIob *iob);           /* sub_4470 */

/*
 * Workers reached from the lifecycle and driver-callback paths but belonging
 * to the ISO9660-mount / sector-IO paths. Forward-declared here; defined below.
 */
static void umd9660_sub_4204(void);
static s32 umd9660_sub_4750(void);
static s32 umd9660_sub_4778(void);
static s32 umd9660_sub_4bb0(void);
static s32 umd9660_sub_4c10(SceIoIob *iob);
static s32 umd9660_sub_4d98(void);
static s32 umd9660_sub_6250(s32 *arg);                              /* DVD-cache mount callback @0x6250 */
static s32 umd9660_sub_4e7c(const char *dev, Umd9660ReadCmd *cmd, s32 useDevctl);       /* @0x4e7c */
static s32 umd9660_sub_5028(const char *dev, Umd9660ReadCmd *cmd, s32 useDevctl, s32 *arg); /* @0x5028: dual-layer mount worker */
static s32 umd9660_sub_5690(void);                                  /* @0x5690: locate USER_L0.IMG; set layer-0 LBA/size */
static s32 umd9660_sub_57e4(void);                                  /* @0x57e4: locate USER_L1.IMG; set layer-1 LBA */
static s32 umd9660_sub_5228(const char *dev, s32 useDevctl, s32 *out); /* @0x5228: parse the CONT_L0.IMG container */
static s32 umd9660_sub_5adc(const char *dev, s32 useDevctl);        /* @0x5adc: apply the UMD_AUTH.DAT layer offsets */
static void umd9660_sub_5d40(s32 value);                            /* @0x5d40: set manager field 0x143c */
static s32 umd9660_sub_59ec(void);
static void umd9660_sub_6c2c(void);
/* Read-ahead cache-directory and read-timing model (callees of sub_5d4c). */
static s32 umd9660_sub_70b0(u32 start, u32 len, u32 *alignedStart, u32 *alignedEnd);
static s32 umd9660_sub_70e8(u32 blockEnd, s32 ring);
static int umd9660OpenFile(SceIoIob *iob, char *path, int flags, Umd9660Pool *unit);
static SceSSize umd9660ReadFile(SceIoIob *iob, Umd9660File *handle, void *buf, SceSize size);
static s32 umd9660ReadStackHandler(void *args);                 /* @0x147c */
static s32 umd9660ReadSectors(Umd9660Pool *unit, void *buf, s32 bytes, Umd9660ReadCmd *cmd);    /* sub_1e34 */
static s32 umd9660ReadSectorsInner(Umd9660Pool *unit, void *buf, s32 bytes,
                                   Umd9660ReadCmd *cmd, s32 mode);                               /* sub_1ea0 */
static s32 umd9660ReadWithCache(Umd9660Pool *unit, void *buf, s32 bytes, Umd9660ReadCmd *cmd);   /* sub_1f4c */
static s32 umd9660ReadExec(Umd9660Pool *unit, Umd9660ReadCmd *cmd, void *buf, s32 mode, s32 variant); /* sub_2124 */
static s32 umd9660_sub_2184(Umd9660Pool *unit, Umd9660ReadCmd *cmd, void *buf, s32 mode);        /* ISO read engine (@0x2184) */
static s32 umd9660_sub_2c4c(void *buf, Umd9660ReadCmd *cmd, s32 result);   /* sub_2c4c: read-reassembly dispatcher */
static s32 umd9660CacheIoThread(SceSize args, void *argp);                 /* sub_2fcc: SceUmd9660CacheIO worker */
static s32 umd9660_sub_39b8(void);                                         /* sub_39b8: sample the read-head LBA */
static u32 umd9660DualLayerRemap(u32 lba);                                 /* sub_5a74: dual-layer sector remap */
static s32 umd9660_sub_4178(void);                                         /* sub_4178: interrupt-busy probe */
s32 sceUmd9660_driver_40FF9B68(void);                                      /* export @0x61b8 (used by sub_39b8) */
s32 sceUmd9660_driver_7EB57F56(void);                                      /* export @0x61f4 (used by 7C89B826) */
s32 sceUmd9660SetPFI(void);                                      /* export @0x19a0 (used by df_open) */
static s32 umd9660_sub_2cfc(Umd9660ReadCmd *cmd, void *buf, s32 sel);      /* sub_2cfc: 8-case buffer slicer */
static s32 umd9660_sub_2e88(Umd9660ReadCmd *cmd, void *buf, s32 sel);      /* sub_2e88: mode 3/7 buffer slicer */
static int umd9660IoctlInternal(SceIoIob *iob, int cmd, void *indata, SceSize inlen,
                                void *outdata, SceSize outlen);
static int umd9660DevctlInternal(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen,
                                 void *outdata, SceSize outlen);

/* df_devctl helper graph (sub_0f10 secondary dispatch and its callees). */
static s32 umd9660_sub_0f10(SceIoIob *iob, char *dev, s32 cmd, void *indata,
                            SceSize inlen, void *outdata, SceSize outlen);   /* @0x0f10 */
static s32 umd9660_sub_4360(const s32 *indata, s32 mode, s32 *outbuf);       /* @0x4360 */
static s32 umd9660_sub_4430(s32 val, s32 *out);                              /* @0x4430 */
static s32 umd9660_sub_4afc(s32 handle);                                     /* @0x4afc */
static s32 umd9660_sub_4b74(s32 handle);                                     /* @0x4b74 */
static s32 umd9660_sub_4808(Umd9660Pool *pool);                              /* @0x4808 */
static s32 umd9660_sub_485c(Umd9660Pool *pool);                              /* @0x485c */
static s32 umd9660_sub_48b0(Umd9660Pool *pool);                              /* @0x48b0 */
static s32 umd9660_sub_4904(Umd9660Pool *pool);                              /* @0x4904 */
static s32 umd9660_sub_4958(Umd9660Pool *pool, void *arg);                   /* @0x4958 */
static s32 umd9660_sub_368c(Umd9660Pool *pool, const s32 *indata, SceSize inlen); /* @0x368c */
static s32 umd9660_sub_4608(Umd9660Pool *pool, const s32 *indata, SceSize inlen); /* @0x4608 */
static s32 umd9660_sub_467c(Umd9660Pool *pool, SceSize outlen, void *outdata); /* @0x467c */
static s32 umd9660_sub_4794(Umd9660Pool *pool, s32 a, s32 b, s32 c);         /* @0x4794 */
static s32 umd9660_sub_457c(Umd9660Pool *pool, s32 *outdata, SceSize outlen); /* @0x457c */
static s32 umd9660_sub_46ec(Umd9660Pool *pool, s32 *outdata);                /* @0x46ec */
static s32 umd9660_sub_4744(Umd9660Pool *pool, void *indata, void *outdata); /* @0x4744 */
static s32 umd9660_sub_49bc(Umd9660Pool *pool, s32 arg);                     /* @0x49bc */
static s32 umd9660_sub_4a30(s32 mode);                                       /* @0x4a30 */
static s32 umd9660_sub_4a5c(s32 *out);                                       /* @0x4a5c */
static s32 umd9660_sub_3a08(Umd9660Pool *pool, s32 op);                      /* @0x3a08 */
static s32 umd9660_sub_37c4(Umd9660Pool *pool, const s32 *indata);           /* @0x37c4 */
static s32 umd9660_sub_3e78(s32 *out);                                       /* @0x3e78 */
static s32 umd9660_sub_35a4(const char *str);                               /* @0x35a4 */
static s32 umd9660_sub_1a94(void *indata, SceSize inlen, int *unitPtr, s32 mode); /* @0x1a94 */
static s32 umd9660_sub_3f04(Umd9660Pool *pool);                              /* @0x3f04 */
static s32 umd9660_sub_3f88(Umd9660Pool *pool, s32 *out);                    /* @0x3f88 */
static s32 umd9660_sub_4ca0(void *drive);                                    /* @0x4ca0 */
static s32 umd9660_sub_58f0(void *drive, u8 *respBuf, u8 *cmdBuf);           /* @0x58f0 */

/* Exported API used by the lifecycle (defined further below). */
s32 sceUmd9660ReadPvd(Umd9660Pool *unit, void *buf, Umd9660ReadCmd *cmd); /* export @0x44f4 */
s32 sceUmd9660ReadPathTable(Umd9660Pool *unit, void *buf, s32 bytes, Umd9660ReadCmd *cmd); /* export @0x4538 */
s32 sceUmd9660_driver_44FD6377(const char *dev);
s32 sceUmd9660Init(SceIoDeviceEntry *entry);
s32 sceUmd9660Term(void);

SceIoDeviceFunction g_umd9660DrvFuncs = {
    umd9660DrvInit,     /* df_init */
    umd9660DrvExit,     /* df_exit */
    umd9660DrvOpen,     /* df_open */
    umd9660DrvClose,    /* df_close */
    umd9660DrvRead,     /* df_read */
    NULL,               /* df_write */
    NULL,               /* df_lseek */
    umd9660DrvIoctl,    /* df_ioctl */
    NULL,               /* df_remove */
    NULL,               /* df_mkdir */
    NULL,               /* df_rmdir */
    NULL,               /* df_dopen */
    NULL,               /* df_dclose */
    NULL,               /* df_dread */
    NULL,               /* df_getstat */
    NULL,               /* df_chstat */
    NULL,               /* df_rename */
    NULL,               /* df_chdir */
    NULL,               /* df_mount */
    NULL,               /* df_umount */
    umd9660DrvDevctl,   /* df_devctl */
    NULL                /* df_cancel */
};

SceIoDeviceTable g_umd9660Drv = {"umd", 0x4, 0x800, "UMD9660", &g_umd9660DrvFuncs};

/* ========================================================================= */
/* Internal helpers                                                          */
/* ========================================================================= */

/* sub_1c50: accessor for the manager sub-context at +0x28. */
static Umd9660Ctx *umd9660GetCtx(void)
{
    return &g_umd9660.ctx;
}

/* sub_1c5c: accessor for one of the two secondary pool entries at +0x1c40. */
static Umd9660Pool *umd9660GetPool(s32 index)
{
    if ((u32)index < 2)
        return &g_umd9660.pool[index];
    return NULL;
}

/* sub_0d58: reject open flags that request writing (0xF02 mask). */
static s32 umd9660CheckOpenFlags(s32 flags)
{
    return (flags & 0xF02) ? SCE_ERROR_ERRNO_INVALID_FLAG : 0;
}

/* sub_4a98: whether the UMD cache path is active for the current media. */
static s32 umd9660IsCacheReady(void)
{
    if (sceUmdMan_driver_4FB913A3() & 4)
        return 1;
    return (sceUmdMan_driver_8FF7C13A() == 4) ? 1 : 0;
}

/*
 * sub_0d74: returns non-zero when a user-mode caller passes a buffer inside
 * the user memory partition while the cache path is active (such reads are
 * rejected with SCE_UMD_ERROR_NOT_DEVICE_READY by df_read).
 */
static s32 umd9660CheckUserPtr(const void *ptr)
{
    u32 addr;

    if (!umd9660IsCacheReady())
        return 0;
    if (!sceKernelIsUserModeThread())
        return 0;
    addr = ((u32)ptr) & ~(7u << 29);
    if (sceKernelGetCompiledSdkVersion() <= 0x03000000)
        return 0;
    return (addr - g_umd9660.partInfo.startAddr) < g_umd9660.partInfo.memSize;
}

/* sub_4470: run the handle-close worker with interrupts disabled. */
static s32 umd9660CloseFile(SceIoIob *iob)
{
    s32 intr;
    s32 ret;

    intr = sceKernelCpuSuspendIntr();
    ret = umd9660_sub_4c10(iob);
    sceKernelCpuResumeIntr(intr);
    return ret;
}

/* ------------------------------------------------------------------------- */
/* ISO9660 mount / sector-IO workers, insert-eject callback and cache plumbing.*/
/* ------------------------------------------------------------------------- */
/*
 * sub_4b38: when the UMD cache driver is present (discChangeFlag latched to the
 * sentinel) free the cache context for the given handle, otherwise do nothing.
 * The handle argument is forwarded straight to the cache driver.
 */
static s32 umd9660_sub_4b38(s32 handle)
{
    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED)
        return sceUmdCache_driver_0E629562(handle);
    return 0;
}

/*
 * Insert/eject UMD callback (@0x14c8), registered with event id 16 through
 * sceUmdManRegisterInsertEjectUMDCallBack. On a disc-insert event it reads the
 * ISO9660 primary volume descriptor (LBN 16, one sector) into the drive context
 * at +0x44, validates the "CD001" standard identifier at +0x45, and primes the
 * UMD cache for the (dual-layer-remapped on a DVD) read-head sector. The read is
 * retried on transient medium errors; fatal and no-medium codes are reported.
 * When a cached disc-info snapshot is already available and no destination is
 * supplied (arg2 == 0) a lighter path only refreshes the cache.
 */
static s32 umd9660InsertEjectCb(s32 event, Umd9660Pool *pool, s32 arg2)
{
    Umd9660ReadCmd cmd;
    u8 *drive;
    s32 ret;
    s32 lba;

    if (event != 16)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    if (sceUmdMan_driver_3A05AC3C() != 0 && arg2 == 0) {
        if (sceUmd9660_driver_44FD6377("umd") != 0) {
            sceUmdCache_driver_0A9E1368();
            umd9660_sub_4b38(0);
        }
        return 0;
    }

    drive = (u8 *)pool->drive;

    cmd.unk00 = 0;
    cmd.flags = 243;
    cmd.lbn = 16;
    cmd.sectors = 1;
    cmd.bytes = 2048;
    cmd.bytesDup = 2048;
    cmd.unk18 = 0;
    cmd.unk1c = 0;

    for (;;) {
        ret = sceUmd9660ReadPvd(pool, drive + 68, &cmd);
        if (ret == 0)
            break;
        if ((u32)(ret - SCE_UMD_ERROR_NOT_DEVICE_READY) < 3 || ret == (s32)0xC0210004)
            return ret;
        if (ret == (s32)SCE_ERROR_ERRNO_INVALID_ARGUMENT)
            return ret;
        if ((u32)(ret - (s32)0x802110A0) < 2)
            return SCE_UMD_ERROR_NO_MEDIUM;
        /* transient error: retry the descriptor read */
    }

    if (memcmp(drive + 69, "CD001", 5) != 0) {
        Kprintf("%sERROR: %s: Invalid Standard Identifier %c%c%c%c%c",
                "umd9660: ", "umd9660_insert_eject",
                drive[69], drive[70], drive[71], drive[72], drive[73]);
        return (s32)0xC0210004;
    }

    if (sceUmd9660_driver_44FD6377("umd") == 0)
        return 0;

    lba = umd9660_sub_39b8();
    if (sceUmdMan_driver_65E2B3E0() != 0)
        lba = (s32)umd9660DualLayerRemap((u32)lba);

    sceUmdCache_driver_2A200660(lba);
    sceUmdCache_driver_0A9E1368();
    umd9660_sub_4b38(0);
    sceUmdCache_driver_46871FE5(drive + 951);
    return 0;
}
/*
 * sub_4204: configure the read-cache integrity watchdog from the hardware
 * DIP switches. Switch 19 arms the signature (0x1234), switch 18 enables the
 * watchdog gate; the suppress flag is set only when both the gate is on and the
 * signature is armed.
 */
static void umd9660_sub_4204(void)
{
    s32 gate;

    g_umd9660.cacheSig = (sceKernelDipsw(19) != 0) ? 0x1234 : 0;
    gate = (sceKernelDipsw(18) != 0);
    g_umd9660.unk1398 = gate;
    g_umd9660.unk139C = (gate && g_umd9660.cacheSig != 0) ? 1 : 0;
}
/*
 * sub_3e04: GetUMDInfo callback registered with sceUmd. Runs under the umdman
 * lock. When a cached disc-info snapshot is available it is copied into the
 * caller's buffer by umdman; otherwise, for a DVD drive, the media type is
 * filled from the manager's own disc-layout field. Returns 0 on success and
 * -1 when no information can be supplied.
 */
static s32 umd9660GetUmdInfoCb(SceUmdDiscInfo *info)
{
    s32 ret;

    sceUmdMan_driver_0DC8D26D();
    if (sceUmdMan_driver_3A05AC3C() != 0) {
        ret = sceUmdMan_driver_78287331(info);
    } else {
        /*
         * present is forced to 0/1 so ret = present - 1 yields 0 (DVD media
         * present) or -1 (no information). Written as arithmetic rather than
         * two constant stores: at -O1 the compiler otherwise keeps the drive
         * handle in the return register across the present branch.
         */
        s32 present = (sceUmdMan_driver_65E2B3E0() != 0);
        if (present != 0)
            info->uiMediaType = (u32)umd9660_sub_61ac();
        ret = present - 1;
    }
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

/*
 * sub_4750: register the GetUMDInfo callback, pointing it at the manager's own
 * 8-byte disc-info buffer (manager+0x20).
 */
static s32 umd9660_sub_4750(void)
{
    return (s32)sceUmdRegisterGetUMDInfoCallBack(umd9660GetUmdInfoCb,
                                                 (SceUmdDiscInfo *)&g_umd9660.unk0020);
}

/* sub_4778: unregister the GetUMDInfo callback. */
static s32 umd9660_sub_4778(void)
{
    return (s32)sceUmdUnRegisterGetUMDInfoCallBack();
}
/*
 * sub_4c10: the body of umd9660CloseFile, run with interrupts disabled. Find
 * the open handle that belongs to this iob and release it back to the free
 * pool, clearing its owner, geometry and flags. Returns 0 on success (or when
 * the table is empty), SCE_ERROR_ERRNO_FILE_NOT_FOUND when no open handle owns
 * the iob, and SCE_ERROR_ERRNO_INVALID_ARGUMENT for a NULL iob.
 */
static s32 umd9660_sub_4c10(SceIoIob *iob)
{
    s32 count;
    s32 i;
    Umd9660File *file;

    if (iob == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    count = g_umd9660.ctx.unk10;
    if (count <= 0)
        return 0;

    file = &g_umd9660.files[0];
    for (i = 0; i < count; i++) {
        if ((SceIoIob *)file->iob == iob && file->state == UMD9660_FILE_OPEN) {
            file->state = 1;
            file->flags = 0;
            file->unk58 = 0;
            file->iob = NULL;
            file->unit = NULL;
            file->maxLba = 0;
            return 0;
        }
        file++;
    }

    return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
}
/*
 * sub_4d98: bring up the DVD-cache mount context. Creates the "SceUmd9660Dvd"
 * heap (8 KiB) and two 2048-byte descriptor buffers, then registers the mount
 * callback (sub_6250) with umdman. Any allocation failure unwinds what was set
 * up and returns the error. The retail code stores the heap id before testing
 * the first allocation, so dvdHeap holds the id even on the early failure paths.
 */
static s32 umd9660_sub_4d98(void)
{
    SceUID heap;
    void *buf1, *buf2;

    heap = sceKernelCreateHeap(1, 8192, 1, "SceUmd9660Dvd");
    if (heap < 0)
        return heap;
    g_umd9660.dvdHeap = heap;

    buf1 = sceKernelAllocHeapMemory(heap, 2048);
    g_umd9660.dvdBuf1 = buf1;
    if (buf1 == NULL) {
        sceKernelDeleteHeap(g_umd9660.dvdHeap);
        g_umd9660.dvdHeap = -1;
        return SCE_ERROR_ERRNO_NO_MEMORY;
    }

    buf2 = sceKernelAllocHeapMemory(g_umd9660.dvdHeap, 2048);
    g_umd9660.dvdBuf2 = buf2;
    if (buf2 == NULL) {
        sceKernelFreeHeapMemory(g_umd9660.dvdHeap, g_umd9660.dvdBuf1);
        sceKernelDeleteHeap(g_umd9660.dvdHeap);
        g_umd9660.dvdHeap = -1;
        g_umd9660.dvdBuf1 = NULL;
        return SCE_ERROR_ERRNO_NO_MEMORY;
    }

    sceUmdMan_driver_3A6DE7D6((void *)umd9660_sub_6250, &g_umd9660.dvdCbCtx);
    return 0;
}

/*
 * sub_6250: DVD-cache mount callback registered by sub_4d98. Mounts "umd0:" by
 * reading the ISO9660 primary volume descriptor (sub_4e7c), then, if that
 * succeeded, builds the dual-layer layout from the root directory descriptor
 * (sub_5028). The caller-supplied argument is forwarded to sub_5028.
 */
static s32 umd9660_sub_6250(s32 *arg)
{
    Umd9660ReadCmd cmd;
    s32 ret;

    ret = umd9660_sub_4e7c("umd0:", &cmd, 0);
    if (ret >= 0)
        ret = umd9660_sub_5028("umd0:", &cmd, 0, arg);
    return ret;
}

/*
 * sub_4e7c: read the ISO9660 primary volume descriptor for the DVD-cache mount
 * path into the shared descriptor buffer (dvdBuf1) and check its "CD001"
 * standard identifier. The descriptor is sought first at LBN 16, then at LBN
 * 256. When useDevctl is non-zero the sector is fetched with sceIoDevctl(dev,
 * 0x1E380C0, cmd, 36, buf, 2048); otherwise it is read through the primary pool.
 * Returns 0 once a sector has been read (the second read's identifier check is,
 * as in retail, computed but discarded), the read error, or
 * SCE_ERROR_ERRNO_INVALID_ARGUMENT for a NULL device or command.
 */
static s32 umd9660_sub_4e7c(const char *dev, Umd9660ReadCmd *cmd, s32 useDevctl) __attribute__((noinline));
static s32 umd9660_sub_4e7c(const char *dev, Umd9660ReadCmd *cmd, s32 useDevctl)
{
    s32 ret;

    if (dev == NULL || cmd == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    cmd->unk00 = 0;
    cmd->flags = 240;
    cmd->lbn = 16;
    cmd->sectors = 1;
    cmd->bytes = 2048;
    cmd->bytesDup = 2048;
    cmd->unk18 = 0;
    cmd->unk1c = 0;
    if (useDevctl != 0)
        ret = sceIoDevctl(dev, 0x1E380C0, cmd, 36, g_umd9660.dvdBuf1, 2048);
    else
        ret = umd9660ReadSectors(umd9660GetPool(0), g_umd9660.dvdBuf1, 2048, cmd);
    if (ret < 0)
        return ret;
    if (strncmp((char *)g_umd9660.dvdBuf1 + 1, "CD001", 5) == 0)
        return 0;

    cmd->unk00 = 0;
    cmd->flags = 240;
    cmd->lbn = 256;
    cmd->sectors = 1;
    cmd->bytes = 2048;
    cmd->bytesDup = 2048;
    cmd->unk18 = 0;
    cmd->unk1c = 0;
    if (useDevctl != 0)
        ret = sceIoDevctl(dev, 0x1E380C0, cmd, 36, g_umd9660.dvdBuf1, 2048);
    else
        ret = umd9660ReadSectors(umd9660GetPool(0), g_umd9660.dvdBuf1, 2048, cmd);
    if (ret < 0)
        return ret;
    (void)strncmp((char *)g_umd9660.dvdBuf1 + 1, "CD001", 5);
    return 0;
}

/*
 * sub_5d40: store the UMD_AUTH.DAT layer-0 byte offset (manager field 0x143c),
 * so the dual-layer sector remap can bias against it. Reset to 0 when no valid
 * authentication offset applies. Kept non-inline to match the retail callers.
 */
static void umd9660_sub_5d40(s32 value) __attribute__((noinline));
static void umd9660_sub_5d40(s32 value)
{
    g_umd9660.unk143C = value;
}

/*
 * sub_5690: walk the mounted root directory (read into dvdBuf2) for the
 * "USER_L0.IMG" dual-layer container. When found, latch its extent LBA as the
 * layer-0 base (0x1434) and its length rounded up to whole sectors as the
 * layer-0 sector count (0x1440). Returns 0 on success, SCE_ERROR_ERRNO_FILE_
 * NOT_FOUND when the directory ends or holds an over-long name first.
 */
static s32 umd9660_sub_5690(void) __attribute__((noinline));
static s32 umd9660_sub_5690(void)
{
    char name[32];
    s32 off = 0;

    for (;;) {
        u8 *rec = (u8 *)g_umd9660.dvdBuf2 + off;

        if (rec[0] == 0)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        if (rec[32] >= 32)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        memcpy(name, rec + 33, rec[32]);
        name[rec[32]] = '\0';
        if (strncmp(name, "USER_L0.IMG;1", rec[32]) == 0 ||
            strncmp(name, "USER_L0.IMG", rec[32]) == 0) {
            u32 len = rec[10] | (rec[11] << 8) | (rec[12] << 16) | (rec[13] << 24);
            s32 sectors = (s32)(len >> 11);

            g_umd9660.unk1434 = (s32)(rec[2] | (rec[3] << 8) | (rec[4] << 16) | (rec[5] << 24));
            if ((len & 0x7ff) != 0)
                sectors++;
            g_umd9660.unk1440 = sectors;
            return 0;
        }
        off += rec[0];
    }
}

/*
 * sub_57e4: the layer-1 counterpart of sub_5690. Locates "USER_L1.IMG" in the
 * root directory and latches its extent LBA as the layer-1 base (0x1438).
 * Returns 0 on success, SCE_ERROR_ERRNO_FILE_NOT_FOUND otherwise.
 */
static s32 umd9660_sub_57e4(void) __attribute__((noinline));
static s32 umd9660_sub_57e4(void)
{
    char name[32];
    s32 off = 0;

    for (;;) {
        u8 *rec = (u8 *)g_umd9660.dvdBuf2 + off;

        if (rec[0] == 0)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        if (rec[32] >= 32)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        memcpy(name, rec + 33, rec[32]);
        name[rec[32]] = '\0';
        if (strncmp(name, "USER_L1.IMG;1", rec[32]) == 0 ||
            strncmp(name, "USER_L1.IMG", rec[32]) == 0) {
            g_umd9660.unk1438 = (s32)(rec[2] | (rec[3] << 8) | (rec[4] << 16) | (rec[5] << 24));
            return 0;
        }
        off += rec[0];
    }
}

/*
 * sub_5adc: locate "UMD_AUTH.DAT" in the root directory, read its first 128
 * bytes and, when the record is tagged (byte 5 == 'Y'), subtract the stored
 * 24-bit authentication offset from the layer-0 sector count (0x1424, clamped to
 * -1) and the running end (0x1428), and record the offset via sub_5d40. An
 * untagged record resets that offset to 0. Returns 0 (or the read/devctl error,
 * or SCE_ERROR_ERRNO_FILE_NOT_FOUND when the file is absent).
 */
static s32 umd9660_sub_5adc(const char *dev, s32 useDevctl) __attribute__((noinline));
static s32 umd9660_sub_5adc(const char *dev, s32 useDevctl)
{
    char name[32];
    Umd9660ReadCmd cmd;
    s32 off = 0;
    s32 ret;
    u8 *buf;
    u8 *rec;

    for (;;) {
        rec = (u8 *)g_umd9660.dvdBuf2 + off;
        if (rec[0] == 0)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        if (rec[32] >= 32)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        memcpy(name, rec + 33, rec[32]);
        name[rec[32]] = '\0';
        if (strncmp(name, "UMD_AUTH.DAT;1", rec[32]) == 0 ||
            strncmp(name, "UMD_AUTH.DAT", rec[32]) == 0)
            break;
        off += rec[0];
    }

    cmd.unk00 = 0;
    cmd.flags = 240;
    cmd.lbn = rec[2] | (rec[3] << 8) | (rec[4] << 16) | (rec[5] << 24);
    cmd.sectors = 1;
    cmd.bytes = 128;
    cmd.bytesDup = 0;
    cmd.unk18 = 0;
    cmd.unk1c = 128;

    buf = sceKernelAllocHeapMemory(g_umd9660.dvdHeap, 2048);
    g_umd9660.dvdBufB = buf;
    if (buf == NULL)
        return SCE_ERROR_ERRNO_NO_MEMORY;

    if (useDevctl != 0) {
        ret = sceIoDevctl(dev, 0x1E380C0, &cmd, 36, buf, 128);
        if (ret != 0) {
            sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
            g_umd9660.dvdBufB = NULL;
            return ret;
        }
    } else {
        ret = umd9660ReadSectors(umd9660GetPool(0), buf, 128, &cmd);
        if (ret < 0) {
            sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
            g_umd9660.dvdBufB = NULL;
            return ret;
        }
    }

    if (buf[5] == 89) {
        u32 authVal = buf[80] | (buf[81] << 8) | (buf[82] << 16);

        g_umd9660.unk1428 -= (s32)authVal;
        if ((u32)g_umd9660.unk1424 < authVal)
            g_umd9660.unk1424 = -1;
        else
            g_umd9660.unk1424 -= (s32)authVal;
        umd9660_sub_5d40((s32)authVal);
    } else {
        umd9660_sub_5d40(0);
    }
    sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
    return 0;
}

/*
 * sub_5228: locate and parse the "CONT_L0.IMG" container. Reads its first three
 * sectors, decodes the container header flag nibbles (0x1418..0x1420) and the
 * layer bounds (0x1424/0x1428) from the two 24-bit big-endian size fields, then
 * compares the 32-byte container signature at sector 3 against the cached one
 * (0x144c): a mismatch (or a boot-time application type, or a first-entry
 * container) refreshes the cache and reports *out = 1; otherwise *out = 0.
 * Returns 0 on success, the read/devctl error, SCE_ERROR_ERRNO_NO_MEMORY,
 * SCE_ERROR_ERRNO_FILE_NOT_FOUND, or SCE_ERROR_ERRNO_INVALID_ARGUMENT.
 */
static s32 umd9660_sub_5228(const char *dev, s32 useDevctl, s32 *out) __attribute__((noinline));
static s32 umd9660_sub_5228(const char *dev, s32 useDevctl, s32 *out)
{
    char name[32];
    Umd9660ReadCmd cmd;
    s32 off = 0;
    s32 ret;
    u8 *buf;
    u8 *rec;
    u32 flags16;
    s32 flagBit0;
    u32 val2;

    if (dev == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    for (;;) {
        rec = (u8 *)g_umd9660.dvdBuf2 + off;
        if (rec[0] == 0)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        if (rec[32] >= 32)
            return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
        memcpy(name, rec + 33, rec[32]);
        name[rec[32]] = '\0';
        if (strncmp(name, "CONT_L0.IMG;1", rec[32]) == 0 ||
            strncmp(name, "CONT_L0.IMG", rec[32]) == 0)
            break;
        off += rec[0];
    }

    cmd.unk00 = 0;
    cmd.flags = 240;
    cmd.lbn = rec[2] | (rec[3] << 8) | (rec[4] << 16) | (rec[5] << 24);
    cmd.sectors = 3;
    cmd.bytes = 5120;
    cmd.bytesDup = 4096;
    cmd.unk18 = 0;
    cmd.unk1c = 1024;

    buf = sceKernelAllocHeapMemory(g_umd9660.dvdHeap, 6144);
    g_umd9660.dvdBufA = buf;
    if (buf == NULL)
        return SCE_ERROR_ERRNO_NO_MEMORY;

    if (useDevctl != 0) {
        ret = sceIoDevctl(dev, 0x1E380C0, &cmd, 36, buf, 5120);
        if (ret != 0) {
            sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
            g_umd9660.dvdBufA = NULL;
            return ret;
        }
    } else {
        ret = umd9660ReadSectors(umd9660GetPool(0), buf, 5120, &cmd);
        if (ret < 0) {
            sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
            g_umd9660.dvdBufA = NULL;
            return ret;
        }
    }

    g_umd9660.unk1418 = buf[0] & 0xf;
    g_umd9660.unk1419 = buf[0] >> 4;
    g_umd9660.unk141A = (buf[2] >> 4) & 1;
    g_umd9660.unk141C[0] = (buf[2] >> 5) & 3;
    g_umd9660.unk141B = buf[3];

    flags16 = buf[17] | (buf[18] << 8);
    flagBit0 = (s32)(flags16 & 1);
    g_umd9660.unk1420 = 0;
    if (flags16 & 1)
        g_umd9660.unk1420 = 4112;
    if (flags16 & 2)
        g_umd9660.unk1420 |= 0x4020;
    if (flags16 & 4)
        g_umd9660.unk1420 |= 0x2040;
    if (flags16 & 0x100)
        g_umd9660.unk1420 |= 0x80;

    val2 = (buf[9] << 16) | (buf[10] << 8) | buf[11];
    if (g_umd9660.unk141C[0] == 0) {
        u32 v = val2 + 0xfffd0000u;

        g_umd9660.unk1424 = (s32)v;
        g_umd9660.unk1428 = (s32)v;
    } else if (g_umd9660.unk141A == 0) {
        u32 v = val2 + 0xfffd0000u;

        g_umd9660.unk1424 = (s32)v;
        g_umd9660.unk1428 = (s32)(v - ((~val2) & 0x00ffffffu) + 1);
    } else {
        u32 val1 = (buf[13] << 16) | (buf[14] << 8) | buf[15];
        u32 v = val1 + 0xfffd0000u;

        g_umd9660.unk1424 = (s32)v;
        g_umd9660.unk1428 = (s32)(v + (val2 - ((~val1) & 0x00ffffffu)) + 1);
    }

    if (memcmp(g_umd9660.unk144c, buf + 4096, 32) != 0) {
        memcpy(g_umd9660.unk144c, buf + 4096, 32);
        *out = 1;
        sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
        return 0;
    }
    *out = 0;
    if (sceKernelApplicationType() != 256 && flagBit0 != 0) {
        sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
        return 0;
    }
    memcpy(g_umd9660.unk144c, buf + 4096, 32);
    *out = 1;
    sceKernelFreeHeapMemory(g_umd9660.dvdHeap, buf);
    return 0;
}

/*
 * sub_5028: dual-layer mount worker for the DVD-cache path (reached only through
 * sub_6250). Reads the mounted volume's root-directory extent (its LBA taken
 * from the PVD root record at dvdBuf1+158) into dvdBuf2, then resolves the
 * USER_L0 / USER_L1 / CONT_L0 / UMD_AUTH layer layout. A USER_L1.IMG whose base
 * does not follow layer 0 contiguously is reported through KDebug but not
 * rejected. Kept non-inline so the callback's call structure matches retail.
 */
static s32 umd9660_sub_5028(const char *dev, Umd9660ReadCmd *cmd, s32 useDevctl, s32 *arg) __attribute__((noinline));
static s32 umd9660_sub_5028(const char *dev, Umd9660ReadCmd *cmd, s32 useDevctl, s32 *arg)
{
    u8 *pvd;
    s32 ret;

    if (dev == NULL || cmd == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    pvd = (u8 *)g_umd9660.dvdBuf1;
    cmd->unk00 = 0;
    cmd->flags = 240;
    cmd->lbn = pvd[158] | (pvd[159] << 8) | (pvd[160] << 16) | (pvd[161] << 24);
    cmd->sectors = 1;
    cmd->bytes = 2048;
    cmd->bytesDup = 2048;
    cmd->unk18 = 0;
    cmd->unk1c = 0;
    if (useDevctl != 0)
        ret = sceIoDevctl(dev, 0x1E380C0, cmd, 36, g_umd9660.dvdBuf2, 2048);
    else
        ret = umd9660ReadSectors(umd9660GetPool(0), g_umd9660.dvdBuf2, 2048, cmd);
    if (ret < 0)
        return ret;

    ret = umd9660_sub_5690();
    if (ret != 0)
        return ret;

    if (umd9660_sub_57e4() == 0 &&
        g_umd9660.unk1434 + g_umd9660.unk1440 != g_umd9660.unk1438) {
        Kprintf("====================================================\n");
        Kprintf("========= USER_L1.IMG layout is wrong !! ===========\n");
        Kprintf("========= LBA L0=[0x%x], LBA L1=[0x%x] ===========\n",
                g_umd9660.unk1434, g_umd9660.unk1438);
        Kprintf("====================================================\n");
    }

    g_umd9660.unk1424 = g_umd9660.unk1434 + g_umd9660.unk1440 - 1;
    ret = umd9660_sub_5228(dev, useDevctl, arg);
    if (ret != 0)
        return ret;

    ret = umd9660_sub_5adc(dev, useDevctl);
    if (ret == (s32)SCE_ERROR_ERRNO_FILE_NOT_FOUND) {
        umd9660_sub_5d40(0);
        return 0;
    }
    return ret;
}

/*
 * sub_59ec: tear down the DVD-cache mount context set up by sub_4d98. Drops the
 * mount callback, frees the two descriptor buffers (returning early if freeing
 * the second one fails) and deletes the heap, reporting the delete result. The
 * first buffer's free result is intentionally discarded, matching retail.
 */
static s32 umd9660_sub_59ec(void)
{
    s32 ret;

    sceUmdMan_driver_57FDAC38();

    if (g_umd9660.dvdBuf1 != NULL) {
        sceKernelFreeHeapMemory(g_umd9660.dvdHeap, g_umd9660.dvdBuf1);
        g_umd9660.dvdBuf1 = NULL;
    }
    if (g_umd9660.dvdBuf2 != NULL) {
        ret = sceKernelFreeHeapMemory(g_umd9660.dvdHeap, g_umd9660.dvdBuf2);
        if (ret < 0)
            return ret;
        g_umd9660.dvdBuf2 = NULL;
    }
    return sceKernelDeleteHeap(g_umd9660.dvdHeap);
}
/*
 * sub_6c2c: clear the read-ahead cache directory - both block-address rings
 * (232 + 8 entries) and their ring indices.
 */
static void umd9660_sub_6c2c(void)
{
    s32 i;

    for (i = 0; i < 232; i++) {
        g_umd9660.blocksA[i].addr = 0;
        g_umd9660.blocksA[i].valid = 0;
    }
    for (i = 0; i < 8; i++) {
        g_umd9660.blocksB[i].addr = 0;
        g_umd9660.blocksB[i].valid = 0;
    }
    g_umd9660.blockCountA = 0;
    g_umd9660.blockCountB = 0;
}

/* sub_0d6c: extract the handle sub-mode from the open flags (bits 16..19). */
static s32 umd9660OpenFlagsField(s32 flags)
{
    return (flags >> 16) & 0xf;
}

/* sub_44b8: reject a NULL name, or one whose length reaches 32 characters. */
static s32 umd9660CheckName(const char *name)
{
    if (name == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (strlen(name) < 32)
        return 0;
    return SCE_ERROR_ERRNO_NAME_TOO_LONG;
}

/*
 * sub_1da0: claim a free open-file handle for an iob. Runs with interrupts
 * disabled; scans the live handle table for a slot with no owner (iob == NULL)
 * that is marked free (state == 1), marks it busy (state = 128) and returns it,
 * or NULL when none is available.
 */
static Umd9660File *umd9660AllocHandle(SceIoIob *iob)
{
    s32 intr;
    s32 count;
    s32 i;
    Umd9660File *file;

    if (iob == NULL)
        return NULL;

    intr = sceKernelCpuSuspendIntr();
    count = g_umd9660.ctx.unk10;
    if (count <= 0) {
        sceKernelCpuResumeIntr(intr);
        return NULL;
    }

    file = &g_umd9660.files[0];
    for (i = 0; i < count; i++) {
        if (file->iob == NULL && file->state == 1) {
            file->state = UMD9660_FILE_OPEN;
            sceKernelCpuResumeIntr(intr);
            return file;
        }
        file++;
    }

    sceKernelCpuResumeIntr(intr);
    return NULL;
}

/*
 * open-main @0x4a0: the tail of df_open. Build the "umdN:" name, validate it,
 * refuse the open while a user thread sees the cache path still coming up on a
 * modern-SDK title, then claim a handle, lock it, snapshot the mounted volume's
 * geometry into it and hand it to the iob.
 */
static int umd9660OpenFile(SceIoIob *iob, char *path, int flags, Umd9660Pool *unit)
{
    char name[32];
    s32 len;
    s32 ret;
    s32 waitRet;
    u32 maxLba;
    Umd9660File *handle;

    (void)path;

    len = snprintf(name, 32, "umd%01d:", iob->i_unit);
    if (len >= 32)
        return SCE_ERROR_ERRNO_NAME_TOO_LONG;

    ret = umd9660CheckName(name);
    if (ret != 0)
        return ret;

    if (umd9660IsCacheReady() && sceKernelIsUserModeThread()) {
        if (sceKernelGetCompiledSdkVersion() > 0x03000000) {
            sceKernelDelayThread(1000);
            return SCE_UMD_ERROR_NOT_DEVICE_READY;
        }
    }

    handle = umd9660AllocHandle(iob);
    if (handle == NULL)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    waitRet = sceKernelWaitSema(handle->sema, 1, NULL);
    if (waitRet < 0)
        return waitRet;

    sceUmd9660SetPFI();

    handle->flags = 0;
    handle->pos = 0;
    maxLba = (u32)unit->unk60;
    handle->maxLba = maxLba;
    handle->unk50 = umd9660OpenFlagsField(flags);
    handle->unit = unit;
    handle->iob = iob;
    handle->unk58 = (s32)(maxLba << 11);
    if (flags & 0x4000)
        handle->flags |= 0xf0;

    memcpy(handle->name, name, len);
    memcpy(handle->name2, name, len);
    handle->name[len] = 0;
    handle->name2[len] = 0;

    iob->i_fpos = 0;
    iob->i_private = handle;
    sceKernelSignalSema(handle->sema, 1);

    return waitRet;
}

/* sub_5a74: translate a logical sector for a dual-layer UMD (layer-1 offset). */
static u32 umd9660DualLayerRemap(u32 lba)
{
    if (sceUmdMan_driver_4FB913A3() & 0x40)
        return lba;
    if ((u32)g_umd9660.unk1424 < lba)
        return (u32)g_umd9660.unk1438 + (lba - (u32)g_umd9660.unk1424 - 1);
    return (u32)g_umd9660.unk1434 + lba;
}

/* sub_6224: record the wide system time of the most recent read. */
static void umd9660StampReadTime(void)
{
    s64 t = sceKernelGetSystemTimeWide();
    g_umd9660.lastReadTimeLo = (s32)(u32)t;
    g_umd9660.lastReadTimeHi = (s32)(u32)((u64)t >> 32);
}

/*
 * sub_428c: cache-integrity watchdog. When the signature word is armed it mixes
 * the current thread id and system time into a value and, in a narrow range,
 * stalls the caller — a timing-based anti-tamper measure. The rotate is written
 * with a runtime shift count so the compiler emits the hardware variable shift
 * (shift-by-32 masks to 0), matching the retail rorv/sllv/srlv idiom.
 */
static void umd9660CacheSigWatchdog(s32 a, s32 b)
{
    u32 rot, r, low, t;
    s32 tid;
    u32 hash = 0;

    if (g_umd9660.unk139C != 0)
        return;
    if (g_umd9660.cacheSig != 0x1234)
        return;
    rot = (u32)(a + b) & 0x1f;
    tid = sceKernelGetThreadId();
    t = sceKernelGetSystemTimeLow();
    r = (t >> rot) | (t << (32 - rot));
    low = (r << (32 - rot)) >> (32 - rot);
    if ((t & 0x3f) == 0)
        hash = ((u32)tid ^ r) & low;
    if (a >= 33 && hash >= 101 && hash <= 0x7a11ff)
        sceKernelDelayThread(hash);
}

/*
 * sub_4cf0: flush a data-cache range [addr, addr+len) before/after a DMA.
 *
 * Both ends 64-byte aligned  -> a plain invalidate of the whole range.
 * Short unaligned range (<64) -> one hit-writeback-invalidate on addr's line.
 * Otherwise                   -> writeback-invalidate the unaligned head and
 *                                tail (which may share a line with untouched
 *                                data) and plain-invalidate the aligned middle.
 */
static void umd9660InvalidateCache(void *addr, s32 len)
{
    u8 *start = (u8 *)addr;
    u8 *end;
    u8 *alignedStart;
    u8 *alignedEnd;

    if ((((u32)start | (u32)len) & 0x3f) == 0) {
        sceKernelDcacheInvalidateRange(start, (u32)len);
        return;
    }

    end = start + len;
    if ((u32)len < 64) {
        __asm__ volatile ("cache 0x1b, 0(%0)" : : "r" (start) : "memory");
        return;
    }

    alignedStart = (u8 *)((((u32)start - 1) | 0x3f) + 1);
    alignedEnd = (u8 *)((u32)end & ~0x3fu);
    if (start != alignedStart)
        sceKernelDcacheWritebackInvalidateRange(start, (u32)(alignedStart - start));
    sceKernelDcacheInvalidateRange(alignedStart, (u32)(alignedEnd - alignedStart));
    if (end != alignedEnd)
        sceKernelDcacheWritebackInvalidateRange(alignedEnd, (u32)(end - alignedEnd));
}

/*
 * sub_3cac: run one short recovery SCSI command (rc->op selects it) under a
 * 10-second watchdog, retrying while the drive reports a transient sense.
 *
 * The three payload bytes are packed into an 8-byte command block on the
 * stack (two halfwords and the low two bits of the opcode byte), then handed
 * to sceUmdMan_driver_77E81350. On failure the SCSI sense is fetched into the
 * drive's sense buffer (drive+0x28) and mapped to an error; sense 0x802110b1
 * is terminal, anything else loops until it clears or the timer fires.
 */
static s32 umd9660_sub_3cac(Umd9660Pool *unit, Umd9660RecoverCmd *rc)
{
    struct {
        u16 w0;
        u16 w2;
        u8 b4;
        u8 b5;
        u8 b6;
        u8 b7;
    } scsiCmd;
    u8 *sense;
    SceUID alarm;
    s32 result = (s32)0x80010074;

    if (unit == NULL || rc == NULL)
        return (s32)0x80010016;
    if (sceUmdMan_driver_65E2B3E0() != 0)   /* medium is not a UMD */
        return (s32)0x80010016;
    if ((u32)rc->op >= 4)
        return 0;

    scsiCmd.w0 = (u16)rc->unk10;
    scsiCmd.w2 = (u16)rc->unk14;
    scsiCmd.b6 = (u8)(rc->op & 3);

    sense = (u8 *)unit->drive + 0x28;
    sceUmdMan_driver_0DC8D26D();                       /* take the drive sema */
    alarm = sceUmdMan_driver_6519F8D1(10000000);       /* 10 s watchdog */

    for (;;) {
        if (sceUmdMan_driver_2CE918B1() == 1) {        /* timer already fired */
            result = (s32)0x80010074;
            break;
        }
        result = sceUmdMan_driver_77E81350(unit->drive, &scsiCmd);
        if (result == 0)
            break;
        if (result == (s32)0x80211020) {
            result = (s32)0x80210001;
            break;
        }
        sceUmdMan_driver_2CBE959B(unit->drive, sense, 18);
        result = sceUmdMan_driver_C8D137FA(sense);
        if (result == (s32)0x802110b1) {               /* terminal sense */
            sceUmdMan_driver_17F40D76();
            break;
        }
    }

    sceUmdMan_driver_709E7035(alarm);
    sceUmdMan_driver_B0A43DA7();                        /* release the sema */
    return result;
}

/*
 * sub_6dbc: hand the prefetch sizer the elapsed time (lo/hi words) since the
 * previous read, so the read-ahead window can be scaled by how long the drive
 * sat idle (consumed by sub_70e8 / sub_7118).
 */
static void umd9660_sub_6dbc(s32 gapLo, s32 gapHi)
{
    g_umd9660.prefetchBase = gapLo;         /* 0x14a0 */
    g_umd9660.prefetchCount = gapHi;        /* 0x14a4 */
}

/*
 * sub_6b38: classify the seek from the previous read-end LBA (unk147C) to the
 * requested range and return the seek distance in sectors; *zone receives a
 * head-zone/direction code (0..3) that selects the per-zone timing coefficients.
 * 0x6c0bf is the last LBA of layer 0 on a dual-layer disc, so a seek that spans
 * it is measured as the sum of the two single-layer legs.
 */
static s32 umd9660_sub_6b38(u32 lbn, u32 prevEnd, s32 *zone)
{
    u32 cur = lbn;
    u32 last = (u32)g_umd9660.unk147C;
    u32 pos = (u32)g_umd9660.unk1388;
    u32 a, b;

    *zone = 0;
    if (last < cur) {
        if (0x6c0bfu < cur) {
            if (0x6c0beu < prevEnd) {
                *zone = 2;
                return (s32)(cur - prevEnd);
            }
            *zone = (0x6c0bfu < pos) ? 2 : 3;
            a = 0x6c0bfu - last;
            b = cur - 0x6c0bfu;
            return (s32)(a < b ? b - a : a - b);
        }
        return (s32)(cur - prevEnd);
    }
    if (!(0x6c0bfu < prevEnd)) {
        *zone = 2;
        return (s32)(prevEnd - cur);
    }
    if (0x6c0beu < cur) {
        *zone = 2;
        return (s32)(prevEnd - cur);
    }
    *zone = (0x6c0bfu < pos) ? 1 : 0;
    a = 0x6c0bfu - cur;
    b = prevEnd - 0x6c0bfu;
    return (s32)(a < b ? b - a : a - b);
}

/*
 * Scan one cache-directory ring (from its current index, wrapping) for the run
 * of `count` 16-sector blocks starting at `base`. Returns non-zero when every
 * block of the run is present; outNext/outRemain report the next block address
 * still needed and how many blocks of the run remain. Retail inlines this scan
 * once per ring; it is factored here into one helper.
 */
static s32 umd9660FindCachedRun(const Umd9660CacheBlock *blocks, s32 cap, s32 counter,
                                u32 base, s32 count, s32 *outNext, s32 *outRemain)
{
    s32 idx = counter;
    s32 iter;
    s32 matches = 0;

    for (iter = 0; iter < 9; iter++) {
        if (idx >= cap)
            idx = 0;
        if (blocks[idx].valid == 1) {
            if (blocks[idx].addr == base) {
                matches++;
                if (count == matches)
                    return 1;
            } else if (matches != 0) {
                matches = 0;
            }
            *outNext = (s32)(base + (u32)(matches * 16));
            *outRemain = count - matches;
        }
        idx++;
    }
    return (count == matches) ? 1 : 0;
}

/*
 * sub_6dd0: look the requested block run up in one of the two cache rings.
 * A non-zero `ring` selects the small ring (blocksB[8]); zero selects the large
 * ring (blocksA[232]).
 */
static s32 umd9660_sub_6dd0(u32 base, s32 count, s32 ring, s32 *outNext, s32 *outRemain)
{
    if (ring != 0)
        return umd9660FindCachedRun(g_umd9660.blocksB, 8, g_umd9660.blockCountB,
                                    base, count, outNext, outRemain);
    return umd9660FindCachedRun(g_umd9660.blocksA, 232, g_umd9660.blockCountA,
                                base, count, outNext, outRemain);
}

/*
 * sub_62b8: cycle-accurate read-timing model for a seek + read. Measures the
 * time elapsed since the previous read stamp, estimates how long the physical
 * seek + transfer should have taken (from the sector count, the seek distance,
 * the drive zone and the dual-layer boundary), and spins on sceKernelDelayThread
 * until at least that long has passed. Transcribed instruction-faithfully from
 * the 6.60 retail driver; the address labels mirror the retail basic blocks.
 *
 * This is a register-level transcription of a hardware-timing polynomial (the
 * locals are the retail CPU registers, reused across the computation) and is
 * deliberately left in that form: a structured rewrite cannot preserve the
 * exact evaluation order the timing depends on without reproducing the same
 * register aliasing, so it would carry risk without becoming more readable.
 */
static s32 umd9660_sub_62b8(u32 lbn, s32 sectors, s32 seekDist, s32 variant, s32 zone, s32 flag)
{
    u32 v0, v1, a0, a1, a2, a3;
    u32 t0, t1, t2, t3, t4, t5, t6, t7, t8, t9;
    u32 s0, s1, s2, s3, s4, s5, s6, s7, s8;
    u32 sp0, sp4;

    t4 = (u32)g_umd9660.unk148C;            /* 62c0 */
    t3 = (u32)g_umd9660.lastReadTimeHi;     /* 62c4 */
    s2 = lbn;                               /* 62d0 */
    a0 = (t3 < t4);                         /* 62d4 */
    s7 = (u32)zone;                         /* 62e0 */
    s6 = (u32)seekDist;                     /* 62ec */
    s1 = (u32)sectors;                      /* 62f4 */
    sp0 = (u32)variant;                     /* 6310 */
    sp4 = (u32)flag;                        /* 6318 */
    if (a0)                                 /* 6314 */
        goto L_6760;
    if (t4 == t3) {                         /* 631c beql */
        a2 = (u32)g_umd9660.unk1488;        /* 6320 (delay, taken) */
        goto L_6750;
    }
    /* 6324 lui s5 (base, elided) -> fall to L_6328 */
    goto L_6328;

L_6328:
    a2 = (u32)g_umd9660.lastReadTimeLo;     /* 6328 */
    a3 = (u32)g_umd9660.lastReadTimeHi;     /* 6334 */
    s4 = (u32)g_umd9660.unk148C;            /* 6338 */
    t8 = (u32)g_umd9660.lastReadTimeLo;     /* 6340 */
    s3 = 0;                                 /* 6344 */
    t7 = a2;                                /* 6348 sll t7,a2,0 */
    s0 = 0;                                 /* 634c */
    t6 = (s3 < s4);                         /* 6350 */
    t5 = t7 - s0;                           /* 6354 */
    t3 = ~t8;                               /* 6358 nor */
    t4 = s3 - s4;                           /* 635c */
    t1 = t5 - t6;                           /* 6360 */
    t0 = 0;                                 /* 6364 */
    s4 = t4 | t3;                           /* 6368 */
    s5 = t1 | t0;                           /* 636c */

L_6370:
    v1 = s1 - 129;                          /* 6370 */
    s8 = (v1 < 128);                        /* 6374 */
    a1 = s1 - 65;                           /* 637c (delay) */
    if (s8 == 0)                            /* 6378 */
        goto L_671c;
    t2 = 1878;                              /* 6384 */
    v1 = 504;                               /* 638c */
    g_umd9660.timeCoeffA = (s32)t2;         /* 6390 */
L_6394:
    g_umd9660.timeCoeffB = (s32)v1;         /* 6394 */
    t1 = (u32)g_umd9660.unk1434;            /* 63a0 */
    t3 = (u32)g_umd9660.timeCoeffB;         /* 63a4 */
    a3 = sceKernelGetSystemTimeLow();       /* 63a8 */
    s0 = t3 + t1;                           /* 63ac (delay) */
    a0 = 0x6c0bf;                           /* 63b4 */
    t0 = (a0 < s2);                         /* 63bc */
    if (t0) {                               /* 63c0 bnezl */
        a0 = s2 - a0;                       /* 63c4 (delay, taken) */
        goto L_66dc;
    }
    t5 = (s2 < s0);                         /* 63c8 */
    s0 = (u32)g_umd9660.timeCoeffB;         /* 63d0 (delay) */
    if (t5 == 0)                            /* 63cc */
        goto L_66b0;
    a2 = (u32)g_umd9660.timeCoeffA;         /* 63d4 */
L_63d8:
    a0 = (s1 < 2048);                       /* 63d8 */
L_63dc:
    t3 = (s1 < 1024);                       /* 63e0 (delay) */
    if (a0)                                 /* 63dc */
        goto L_6634;
    t1 = s1 << 2;                           /* 63e4 */
    t0 = t1 + s1;                           /* 63e8 */
    a3 = (t0 >> 10) & 0x1FFFFF;             /* 63ec ext */
    a0 = a3 + 1000;                         /* 63f0 */
L_63f4:
    t1 = (a0 != 0);                         /* 63f4 */
    v0 = (s1 != 0);                         /* 63f8 */
    t0 = t1 | v0;                           /* 63fc */
    a1 = 0;                                 /* 6404 (delay) */
    if (t0 == 0)                            /* 6400 */
        goto L_642c;
    t4 = (u32)((s32)a0 * (s32)s1);          /* 6408 mult/mflo */
    t3 = 0x10624dd3;                        /* 640c */
    a0 = (u32)(((u64)t4 * (u64)t3) >> 32);  /* 6418 multu/mfhi */
    v1 = a0 >> 6;                           /* 6420 */
    a1 = (u32)((s32)v1 * (s32)a2);          /* 6424 mult/mflo */
L_642c:
    s2 = sp0;                               /* 642c variant */
    a2 = 1;                                 /* 6430 */
    t6 = (s1 < 128);                        /* 6438 (delay) */
    if (s2 == a2)                           /* 6434 */
        goto L_6620;
    s1 = 0x20000;                           /* 643c (clobbers sectors) */
    v0 = 0x20000 | 0x49f0;                  /* 6444 (delay) */
    if (t6 == 0)                            /* 6440 bnez t6 -> 6450 (else-body when t6==0) */
        v0 = 0x30000 | 0xbd08;              /* 6448 */
    /* 6450 */
    a1 = a1 + v0;                           /* 6454 */
    v0 = (u32)g_umd9660.unk1478;            /* 6458 */
    s0 = v0 & 1;                            /* 645c */
    t1 = s6 << 2;                           /* 6464 (delay) */
    if (s0 == 0)                            /* 6460 */
        goto L_6484;
    a3 = sp4;                               /* 6468 flag */
    v0 = v0 & 0xF0000000;                   /* 646c ins */
    s8 = (v0 != 0);                         /* 6470 */
    t2 = (a3 < 1);                          /* 6474 */
    t9 = s8 & t2;                           /* 6478 */
    s3 = a1 + 20480;                        /* 647c */
    if (t9) a1 = s3;                        /* 6480 movn */
L_6484:
    t0 = s7 & 1;                            /* 6484 */
    a0 = t1 + s6;                           /* 648c (delay) */
    if (t0 == 0)                            /* 6488 */
        goto L_6498;
    a0 = a0 + 0xc350;                       /* 6494 (+50000) */
L_6498:
    t3 = (u32)g_umd9660.unk1474;            /* 649c */
    s0 = s7 & 2;                            /* 64a4 (delay) */
    if (t3)                                 /* 64a0 */
        goto L_6570;
    t6 = (u32)g_umd9660.unk1474;            /* 64ac (delay) */
    if (s0 == 0)                            /* 64a8 */
        goto L_6574;
    v0 = s6 - 10753;                        /* 64b0 */
    t4 = 0xd5fe;                            /* 64b4 */
    s7 = (t4 < v0);                         /* 64b8 */
    v0 = 0x60000;                           /* 64c0 (delay) */
    if (s7 == 0)                            /* 64bc */
        goto L_64dc;
    a2 = 0x10000;                           /* 64c4 */
    t5 = (a2 < s6);                         /* 64c8 */
    s6 = 0x20000;                           /* 64cc (clobbers seekDist) */
    v0 = 0x20000 | 0x8000;                  /* 64d4 (delay) */
    if (t5 == 0)                            /* 64d0 */
        goto L_64dc;
    v0 = 0xa0000;                           /* 64d8 */
L_64dc:
    a0 = a0 + v0;                           /* 64dc */
    s3 = 0x280000;                          /* 64e0 */
L_64e4:
    t7 = s3 | 0x847a;                       /* 64e4 */
    t8 = (t7 < a0);                         /* 64e8 */
    if (t8) a0 = t7;                        /* 64ec movn (clamp) */
    t6 = a1 + a0;                           /* 64f0 */
    a2 = t6;                                /* 64f4 */
    a3 = 0;                                 /* 64f8 */
L_64fc:
    a1 = (s5 < a3);                         /* 64fc */
    a0 = a2 - s4;                           /* 6504 (delay) */
    if (a1)                                 /* 6500 */
        goto L_6558;
    a1 = (a3 == s5);                        /* 6508 (compare before 650c clobbers s5) */
    s5 = (s4 < a2);                         /* 650c (delay) */
    if (a1)                                 /* 6508 beq */
        goto L_6550;
L_6510:
    if (s0 == 0) {                          /* 6510 beqzl */
        g_umd9660.unk1474 = 0;              /* 6514 (delay, taken) */
        goto L_6520;
    }
    s4 = 2;                                 /* 6518 */
    g_umd9660.unk1474 = (s32)s4;            /* 651c */
L_6520:
    return 0;                               /* 6520 epilogue */
L_6550:
    a0 = a2 - s4;                           /* 6554 (delay) */
    if (s5 == 0)                            /* 6550 */
        goto L_6510;
L_6558:
    if (a0 == 0)                            /* 6558 */
        goto L_6510;
    sceKernelDelayThread(a0);               /* 6560 */
    goto L_64fc;                            /* 6568 */

L_6570:
    t6 = (u32)g_umd9660.unk1474;            /* 6570 */
L_6574:
    s2 = t6 & 2;                            /* 6574 */
    v1 = (s6 < 65);                         /* 657c (delay) */
    if (s2 == 0)                            /* 6578 */
        goto L_65d4;
    t7 = (s6 < 12289);                      /* 6584 (delay) */
    if (s0)                                 /* 6580 */
        goto L_65d4;
    v0 = 0x30000;                           /* 658c (delay) */
    if (t7)                                 /* 6588 */
        goto L_64dc;
    v1 = 0xffff;                            /* 6590 */
    t8 = (0xffff < s6);                     /* 6594 */
    v0 = 0x80000;                           /* 659c (delay) */
    if (t8 == 0)                            /* 6598 */
        goto L_64dc;
    s8 = 0xfffeffff;                        /* 65a0 */
    t9 = s6 + s8;                           /* 65a8 */
    s3 = (0xffff < t9);                     /* 65ac */
    v0 = 0x50000;                           /* 65b4 (delay) */
    if (s3 == 0)                            /* 65b0 */
        goto L_64dc;
    t0 = 0x20000 | 0xffff;                  /* 65b8 */
    a3 = (t0 < s6);                         /* 65c0 */
    s3 = 0x280000;                          /* 65c8 (delay) */
    if (a3)                                 /* 65c4 */
        goto L_64e4;
    v0 = 0xa0000;                           /* 65d0 (delay) */
    goto L_64dc;                            /* 65cc */
L_65d4:
    s3 = 0x280000;                          /* 65d8 (delay) */
    if (v1)                                 /* 65d4 */
        goto L_64e4;
    s7 = s6 - 513;                          /* 65dc */
    t3 = (s7 < 496);                        /* 65e4 */
    v0 = 0x10000 | 0x5000;                  /* 65ec (delay) */
    if (t3)                                 /* 65e8 */
        goto L_64dc;
    a2 = s6 - 1009;                         /* 65f0 */
    t5 = (a2 < 3088);                       /* 65f4 */
    if (t5 == 0) {                          /* 65f8 beqzl */
        v0 = s6 - 4097;                     /* 65fc (delay, taken) */
        goto L_6608;
    }
    a0 = a0 + 20480;                        /* 6604 (delay) */
    goto L_64e4;                            /* 6600 */
L_6608:
    s2 = 0xefff;                            /* 6608 */
    s6 = (0xefff < v0);                     /* 660c */
    s3 = 0x280000;                          /* 6614 (delay) */
    if (s6)                                 /* 6610 */
        goto L_64e4;
    v0 = 0x90000;                           /* 661c (delay) */
    goto L_64dc;                            /* 6618 */

L_6620:
    s0 = s7 & 2;                            /* 6620 */
    a2 = a1;                                /* 6624 */
    a3 = 0;                                 /* 6628 */
    goto L_64fc;                            /* 662c */

L_6634:
    t6 = (s1 < 512);                        /* 6638 (delay) */
    if (t3)                                 /* 6634 bnez t3 (s1<1024) */
        goto L_6650;
    s2 = s1 << 2;                           /* 663c (clobbers lbn) */
    t5 = s2 + s1;                           /* 6640 */
    t4 = (t5 >> 9) & 0x3FFFFF;              /* 6644 ext */
    a0 = t4 + 950;                          /* 664c (delay) */
    goto L_63f4;                            /* 6648 */
L_6650:
    v1 = a3 & 0x1f;                         /* 6654 (delay) */
    if (t6)                                 /* 6650 bnez t6 (s1<512) */
        goto L_666c;
    t8 = s1 << 2;                           /* 6658 */
    s0 = t8 + s1;                           /* 665c */
    t7 = (s0 >> 8) & 0x7FFFFF;              /* 6660 ext */
    a0 = t7 + 900;                          /* 6668 (delay) */
    goto L_63f4;                            /* 6664 */
L_666c:
    s3 = (s1 < 256);                        /* 666c */
    a0 = v1 + 860;                          /* 6674 (delay) */
    if (s3 == 0)                            /* 6670 */
        goto L_63f4;
    t9 = (s1 < 128);                        /* 6678 */
    a0 = v1 + 840;                          /* 6680 (delay) */
    if (t9 == 0)                            /* 667c */
        goto L_63f4;
    s8 = (s1 < 64);                         /* 6684 */
    a0 = v1 + 820;                          /* 668c (delay) */
    if (s8 == 0)                            /* 6688 */
        goto L_63f4;
    t2 = (s1 < 32);                         /* 6690 */
    a0 = v1 + 800;                          /* 6698 (delay) */
    if (t2 == 0)                            /* 6694 */
        goto L_63f4;
    a1 = (s1 < 8);                          /* 669c */
    a0 = v1 + 780;                          /* 66a4 (delay) */
    if (a1 == 0)                            /* 66a0 */
        goto L_63f4;
    a0 = v1 + 750;                          /* 66ac (delay) */
    goto L_63f4;                            /* 66a8 */

L_66b0:
    t6 = s2 / s0;                           /* 66b0 divu (+zero guard) / 66c0 mflo */
    t7 = (u32)g_umd9660.timeCoeffA;         /* 66bc */
    a2 = t7 - t6;                           /* 66c4 */
    s2 = (a2 < 1000);                       /* 66c8 */
    if (s2) {                               /* 66cc bnezl */
        a2 = 1000;                          /* 66d0 (delay, taken) */
        goto L_63d8;
    }
    a0 = (s1 < 2048);                       /* 66d8 (delay) */
    goto L_63dc;                            /* 66d4 */
L_66dc:
    t8 = (a0 < s0);                         /* 66dc */
    a2 = 1000;                              /* 66e4 (delay) */
    if (t8)                                 /* 66e0 */
        goto L_63d8;
    a1 = (u32)g_umd9660.timeCoeffB;         /* 66e8 */
    t2 = a0 / a1;                           /* 66ec divu (+zero guard) / 6700 mflo */
    s3 = (u32)g_umd9660.timeCoeffA;         /* 66f8 */
    a2 = t2 + 1000;                         /* 6704 */
    v1 = (a2 < 1000);                       /* 6708 */
    t9 = (s3 < a2);                         /* 670c */
    if (v1) a2 = 1000;                      /* 6710 movn */
    if (t9) a2 = s3;                        /* 6718 movn (delay) */
    goto L_63d8;                            /* 6714 */

L_671c:
    a0 = (a1 < 64);                         /* 671c (a1 = s1-65) */
    if (a0 == 0)                            /* 6720 */
        goto L_673c;
    a2 = 2232;                              /* 6728 */
    v1 = 359;                               /* 6730 */
    g_umd9660.timeCoeffA = (s32)a2;         /* 6738 (delay) */
    goto L_6394;                            /* 6734 */
L_673c:
    a3 = 1773;                              /* 673c */
    g_umd9660.timeCoeffA = (s32)a3;         /* 6740 */
    v1 = 772;                               /* 674c (delay) */
    goto L_6394;                            /* 6748 */

L_6750:
    a1 = (u32)g_umd9660.lastReadTimeLo;     /* 6750 */
    a0 = (a1 < a2);                         /* 6754 (a2 = unk1488) */
    if (a0 == 0)                            /* 6758 beqzl */
        goto L_6328;                        /* 675c (delay, taken) */
    /* fall to L_6760 */
L_6760:
    v0 = (u32)g_umd9660.unk1488;            /* 6764 */
    v1 = (u32)g_umd9660.unk148C;            /* 676c */
    a0 = (u32)g_umd9660.lastReadTimeLo;     /* 6774 */
    a1 = (u32)g_umd9660.lastReadTimeHi;     /* 677c */
    a3 = (v0 < a0);                         /* 6780 borrow */
    s4 = v0 - a0;                           /* 6784 */
    v0 = v1 - a1;                           /* 6788 */
    s5 = v0 - a3;                           /* 6790 (delay) */
    goto L_6370;                            /* 678c */
}

/*
 * sub_6794: cycle-accurate read-timing model for a sequential read-ahead. Like
 * sub_62b8 but single-shot (it issues at most one sceKernelDelayThread rather
 * than spinning), with its own coefficient table. Transcribed instruction-
 * faithfully from the 6.60 retail driver; the labels mirror the retail blocks.
 * Like sub_62b8 this is a register-level transcription of a hardware-timing
 * polynomial and is deliberately left in that form (see sub_62b8).
 */
static s32 umd9660_sub_6794(u32 lbn, s32 sectors, s32 seekDist, s32 variant, s32 zone)
{
    u32 v0, v1, a0, a1, a2, a3;
    u32 t0, t1, t2, t3, t4, t5, t6, t7, t8, t9;
    u32 s0, s1, s2, s3, s4, s5, s6, s7, s8;

    t2 = (u32)g_umd9660.unk1488;            /* 67e0 */
    t3 = (u32)g_umd9660.unk148C;            /* 67e8 */
    s8 = (u32)seekDist;                     /* 67a0 */
    s6 = (u32)zone;                         /* 67ac */
    s3 = (u32)variant;                      /* 67bc */
    s1 = lbn;                               /* 67cc */
    s0 = (u32)sectors;                      /* 67d4 */
    t5 = (u32)g_umd9660.unk1434;            /* 67ec */
    v0 = (u32)g_umd9660.lastReadTimeLo;     /* 67f4 */
    v1 = (u32)g_umd9660.lastReadTimeHi;     /* 67fc */
    t4 = (u32)g_umd9660.timeCoeffB;         /* 6800 */
    t1 = (t2 < v0);                         /* 6804 borrow */
    s4 = t2 - v0;                           /* 6808 elapsed lo */
    v0 = t3 - v1;                           /* 680c */
    s5 = v0 - t1;                           /* 6810 elapsed hi */
    t0 = sceKernelGetSystemTimeLow();       /* 6814/6824 */
    s7 = t4 + t5;                           /* 6818 (delay) coeffB + unk1434 */
    a0 = s0 - 129;                          /* 681c */
    v1 = (a0 < 128);                        /* 6820 */
    a3 = 0;                                 /* 682c (delay) */
    if (v1 == 0)                            /* 6828 */
        goto L_6aec;
    a2 = 1832;                              /* 6830 */
    a0 = 531;                               /* 6838 */
    g_umd9660.timeCoeffA = (s32)a2;         /* 683c */
L_6840:
    g_umd9660.timeCoeffB = (s32)a0;         /* 6840 */
L_6844:
    a0 = 0x6c0bf;                           /* 6848 */
    t1 = (a0 < s1);                         /* 684c */
    if (t1) {                               /* 6850 bnezl */
        a0 = s1 - a0;                       /* 6854 (delay, taken) */
        goto L_6aa8;
    }
    v1 = (s1 < s7);                         /* 6858 */
    a2 = (u32)g_umd9660.timeCoeffB;         /* 6860 (delay) */
    if (v1 == 0)                            /* 685c */
        goto L_6a70;
    a2 = (u32)g_umd9660.timeCoeffA;         /* 6868 (s1 -> &g; a2 = coeffA) */
L_686c:
    v1 = (s0 < 2048);                       /* 686c */
    if (v1)                                 /* 6870 */
        goto L_69ac;
    s2 = (s0 < 1024);                       /* 6874 (delay) */
    a3 = s0 << 2;                           /* 6878 */
    s1 = a3 + s0;                           /* 687c sectors*5 */
    a3 = (s1 >> 10) & 0x1FFFFF;             /* 6880 ext */
    a0 = a3 + 980;                          /* 6884 */
L_6888:
    s1 = (u32)((s32)a0 * (s32)s0);          /* 6888 mult/mflo */
    t1 = 0x10624dd3;                        /* 6890 */
    t4 = 2;                                 /* 6894 */
    a0 = (u32)(((u64)s1 * (u64)t1) >> 32);  /* 689c multu/mfhi */
    v0 = a0 >> 6;                           /* 68a4 */
    a2 = (u32)((s32)v0 * (s32)a2);          /* 68a8 mult/mflo */
    v1 = a2 << 3;                           /* 68b4 (delay) */
    if (s3 == t4)                           /* 68b0 variant==2 */
        goto L_6998;
L_68b8:
    t2 = (u32)g_umd9660.unk1474;            /* 68b8 */
    t3 = t0 & 0x4fff;                       /* 68c4 (delay) */
    if (t2 != s6) {                         /* 68c0 beq t2,s6 -> 68d0 */
        t0 = t3 + 4096;                     /* 68c8 */
        a2 = a2 + t0;                       /* 68cc */
    }
    t6 = (s0 < 17);                         /* 68d0 */
    a3 = a2 + 5000;                         /* 68d4 */
    if (t6) a2 = a3;                        /* 68d8 movn */
    s0 = 1;                                 /* 68dc */
    t0 = a2;                                /* 68e4 (delay) */
    if (s3 == s0)                           /* 68e0 variant==1 */
        goto L_6918;
    t9 = s8 << 2;                           /* 68e8 */
    a1 = t9 + s8;                           /* 68f0 seekDist*5 */
    s8 = 0x28847a;                          /* 68f4 (clobbers seekDist) */
    t7 = (s8 < a1);                         /* 68f8 */
    s3 = s6 & 1;                            /* 68fc (zone&1) */
    a1 = t7 ? s8 : a1;                      /* 6904 movn (delay) clamp */
    if (s3 == 0)                            /* 6900 */
        goto L_6910;
    a1 = a1 + 0xc350;                       /* 690c +50000 */
L_6910:
    t4 = a2 + a1;                           /* 6910 */
    t0 = t4;                                /* 6914 */
L_6918:
    t1 = 0;                                 /* 6918 */
    a2 = (s5 < t1);                         /* 691c */
    a0 = t0 - s4;                           /* 6924 (delay) */
    if (a2)                                 /* 6920 */
        goto L_6980;
    a2 = (t1 == s5);                        /* 6928 (compare before 692c) */
    s5 = (s4 < t0);                         /* 692c (delay) */
    if (a2)                                 /* 6928 beq */
        goto L_6974;
    s4 = s6 & 2;                            /* 6930 */
L_6934:
    if (s4 == 0) {                          /* 6934 beqzl */
        g_umd9660.unk1474 = 0;              /* 6938 (delay, taken) */
        goto L_6944;
    }
    s6 = 2;                                 /* 693c */
    g_umd9660.unk1474 = (s32)s6;            /* 6940 */
L_6944:
    return 0;                               /* 6944 epilogue */
L_6974:
    if (s5 == 0) {                          /* 6974 beqzl */
        s4 = s6 & 2;                        /* 6978 (delay, taken) */
        goto L_6934;
    }
    a0 = t0 - s4;                           /* 697c */
L_6980:
    s4 = s6 & 2;                            /* 6984 (delay) */
    if (a0 == 0)                            /* 6980 */
        goto L_6934;
    sceKernelDelayThread(a0);               /* 6988 */
    goto L_6934;                            /* 6990 */

L_6998:
    s7 = a2 + v1;                           /* 6998 (v1 = a2*8) */
    a1 = (s0 < 65);                         /* 699c */
    a2 = v1;                                /* 69a0 */
    if (a1 == 0) a2 = s7;                   /* 69a8 movz (delay) */
    goto L_68b8;                            /* 69a4 */

L_69ac:
    t2 = (s0 < 256);                        /* 69b0 (delay) */
    if (s2)                                 /* 69ac bnez s2 (s0<1024) */
        goto L_69c8;
    a1 = s0 << 2;                           /* 69b4 */
    s7 = a1 + s0;                           /* 69b8 sectors*5 */
    a3 = (s7 >> 9) & 0x3FFFFF;              /* 69bc ext */
    a0 = a3 + 870;                          /* 69c4 (delay) */
    goto L_6888;                            /* 69c0 */
L_69c8:
    v1 = (s0 < 128);                        /* 69cc (delay) */
    if (t2)                                 /* 69c8 bnez t2 (s0<256) */
        goto L_6a10;
    t3 = 2;                                 /* 69d0 */
    if (s3 == t3) {                         /* 69d4 beql variant==2 */
        a0 = 100;                           /* 69d8 (delay, taken) */
        goto L_69e8;
    }
L_69dc:
    t1 = t0 & 0x1f;                         /* 69dc */
    a0 = t1 + 850;                          /* 69e4 (delay) */
    goto L_6888;                            /* 69e0 */
L_69e8:
    t5 = (u32)((s32)s0 * (s32)a0);          /* 69e8 mult/mflo (s0*100) */
    t7 = 0x11170;                           /* 69f0 */
    t4 = (u32)((s32)t5 >> 31);              /* 69f8 sra */
    t9 = t4 >> 24;                          /* 69fc srl */
    t8 = t5 + t9;                           /* 6a00 */
    t6 = (u32)((s32)t8 >> 8);               /* 6a04 sra */
    a3 = t6 + t7;                           /* 6a0c (delay) */
    goto L_69dc;                            /* 6a08 */

L_6a10:
    t8 = (s0 < 64);                         /* 6a14 (delay) */
    if (v1)                                 /* 6a10 bnez v1 (s0<128) */
        goto L_6a54;
    s1 = 2;                                 /* 6a18 */
    t7 = 100;                               /* 6a20 (delay) */
    if (s3 == s1)                           /* 6a1c beq variant==2 */
        goto L_6a2c;
L_6a24:
    a0 = 800;                               /* 6a28 (delay) */
    goto L_6888;                            /* 6a24 */
L_6a2c:
    t3 = (u32)((s32)s0 * (s32)t7);          /* 6a2c mult/mflo (s0*100) */
    s7 = 0x11170;                           /* 6a34 */
    a3 = (u32)((s32)t3 >> 31);              /* 6a3c sra */
    t2 = a3 >> 25;                          /* 6a40 srl */
    a1 = t3 + t2;                           /* 6a44 */
    s2 = (u32)((s32)a1 >> 7);               /* 6a48 sra */
    a3 = s2 + s7;                           /* 6a50 (delay) */
    goto L_6a24;                            /* 6a4c */
L_6a54:
    a0 = 750;                               /* 6a58 (delay) */
    if (t8 == 0)                            /* 6a54 beqz t8 (s0>=64) */
        goto L_6888;
    t5 = (s0 < 32);                         /* 6a5c */
    a0 = 710;                               /* 6a60 */
    t9 = 640;                               /* 6a64 */
    if (t5) a0 = t9;                        /* 6a6c movn (delay) */
    goto L_6888;                            /* 6a68 */

L_6a70:
    s7 = s1 / a2;                           /* 6a74 divu (+guard) / 6a84 mflo */
    a1 = (u32)g_umd9660.timeCoeffA;         /* 6a80 */
    s2 = (a1 < s7);                         /* 6a88 */
    a2 = a1 - s7;                           /* 6a90 (delay) */
    if (s2)                                 /* 6a8c bnez s2 */
        goto L_6aa0;
    t3 = (a2 < 1000);                       /* 6a94 */
    if (t3 == 0)                            /* 6a98 beqz t3 */
        goto L_686c;
L_6aa0:
    a2 = 1000;                              /* 6aa4 (delay) */
    goto L_686c;                            /* 6aa0 */
L_6aa8:
    t6 = (a0 < s7);                         /* 6aa8 (a0 = lbn-0x6c0bf) */
    a2 = 1000;                              /* 6ab0 (delay) */
    if (t6)                                 /* 6aac bnez t6 */
        goto L_686c;
    t1 = (u32)g_umd9660.timeCoeffB;         /* 6ab4 */
    t4 = a0 / t1;                           /* 6abc divu (+guard) / 6ad0 mflo */
    t7 = (u32)g_umd9660.timeCoeffA;         /* 6acc */
    a2 = t4 + 1000;                         /* 6ad4 */
    t5 = (a2 < 1000);                       /* 6ad8 */
    t8 = (t7 < a2);                         /* 6adc */
    if (t5) a2 = 1000;                      /* 6ae0 movn */
    if (t8) a2 = t7;                        /* 6ae8 movn (delay) */
    goto L_686c;                            /* 6ae4 */

L_6aec:
    t3 = s0 - 65;                           /* 6aec */
    t2 = (t3 < 64);                         /* 6af0 */
    t9 = s0 - 33;                           /* 6af8 (delay) */
    if (t2 == 0)                            /* 6af4 beqz t2 */
        goto L_6b10;
    t7 = 2262;                              /* 6afc */
    a0 = 350;                               /* 6b04 */
    g_umd9660.timeCoeffA = (s32)t7;         /* 6b0c (delay) */
    goto L_6840;                            /* 6b08 */
L_6b10:
    t8 = (t9 < 32);                         /* 6b10 (t9 = s0-33) */
    t4 = 573;                               /* 6b18 (delay) */
    if (t8 == 0)                            /* 6b14 beqz t8 */
        goto L_6b30;
    t5 = 1717;                              /* 6b20 */
    g_umd9660.timeCoeffA = (s32)t5;         /* 6b24 */
    a0 = 617;                               /* 6b2c (delay) */
    goto L_6840;                            /* 6b28 */
L_6b30:
    g_umd9660.timeCoeffB = (s32)t4;         /* 6b34 (delay) = 573 */
    goto L_6844;                            /* 6b30 */
}

/*
 * sub_6c80: probe the cache rings for the byte range [start, start+len). With
 * `gate` non-zero the probe is skipped (returns 0). The range is split into
 * 16-aligned blocks; if they are all present in ring `ring` the function returns
 * 1 (and, for the large ring, sizes a follow-on prefetch at the aligned end).
 * Otherwise it re-probes the large ring, reporting the miss through outA/outB.
 */
static s32 umd9660_sub_6c80(u32 start, s32 len, s32 gate, s32 ring, s32 *outA, s32 *outB)
{
    u32 alignedStart;
    u32 alignedEnd;
    s32 count;

    if (gate != 0)
        return 0;
    count = umd9660_sub_70b0(start, (u32)len, &alignedStart, &alignedEnd);
    if (umd9660_sub_6dd0(alignedStart, count, ring, (s32 *)&alignedEnd, outB) != 0) {
        if (ring == 0)
            umd9660_sub_70e8(alignedEnd, 0);
        return 1;
    }
    return umd9660_sub_6dd0(alignedStart, 0, 0, outA, outB) != 0;
}

/*
 * sub_5d4c: read-ahead + UMD read-timing orchestrator. From how the requested
 * range relates to the previous read (unk1388 = last read-end LBA) it decides
 * whether the access is sequential, measures the elapsed time since the last
 * read, drives the mechanical read-timing model (sub_62b8 seek+read, or sub_6794
 * sequential read-ahead), and records the new drive state. Returns the
 * "fully cached" flag produced by the ring probe (sub_6c80).
 *
 * The control flow is a dense state machine; it is expressed here with the
 * seek-vs-read-ahead decision made explicit rather than as address-labelled
 * gotos.
 */
static s32 umd9660_sub_5d4c(u32 lbn, s32 sectors, s32 mode, s32 flag, s32 *out0, s32 *out1)
{
    s32 s3 = 0;                 /* ring-probe result (return value) */
    s32 s5 = 0;                 /* sequential-access flag */
    s32 s0 = mode;              /* reused: 0, or seek distance, or lbn+sectors */
    s32 zone = 0;               /* head-zone/direction code from sub_6b38 */
    s32 timeLo = 0;
    s32 timeHi = 0;
    s32 a3arg = 0;              /* timing-model zone argument */
    u32 a1v = 0;
    u32 pos = 0;
    s64 t;
    s32 useReadAhead = 0;       /* 0 => seek (sub_62b8), 1 => read-ahead (sub_6794) */

    /* The ring probe runs only for the mode-0 entry; otherwise s3 stays 0. */
    if (mode == 0)
        s3 = (umd9660_sub_6c80(lbn, sectors, mode, flag, out0, out1) != 0);

    /* Classify the access as sequential relative to the previous read tail. */
    a1v = (u32)g_umd9660.unk1388;
    if ((((flag & 2) | s3) == 0) && (sectors < 65)) {
        u32 dist = (lbn < a1v) ? (a1v - lbn) : (lbn - a1v);
        if ((u32)((u32)sectors + dist) < 65u) {
            if (a1v != 0)
                s5 = (lbn >= a1v) ? 1 : 0;
        }
    }

    /*
     * Seek distance: left at 0 only when the previous access already covered
     * this request (s0 == 0 && cached); otherwise the head model computes it.
     */
    if (s0 != 0 || s3 == 0)
        s0 = umd9660_sub_6b38(lbn, (u32)g_umd9660.unk147C, &zone);
    else
        s0 = 0;

    /*
     * Stamp the read-start time.  If a previous read is still open, fold its
     * elapsed interval into the timing model before overwriting the anchor.
     */
    t = sceKernelGetSystemTimeWide();
    timeLo = (s32)(u32)t;
    timeHi = (s32)(u32)((u64)t >> 32);
    {
        s32 prevLo = g_umd9660.unk1490;
        s32 prevHi = g_umd9660.unk1494;
        g_umd9660.unk1488 = timeLo;
        g_umd9660.unk148C = timeHi;
        if ((prevLo | prevHi) != 0) {
            s32 borrow = ((u32)timeLo < (u32)prevLo) ? 1 : 0;
            umd9660_sub_6dbc(timeLo - prevLo, (timeHi - prevHi) - borrow);
        }
    }
    pos = (u32)g_umd9660.unk1388;

    /*
     * Choose the mechanical model (seek vs read-ahead) and its timing zone from
     * how the requested LBA relates to the previous read position (pos).
     */
    if (lbn == pos) {
        a3arg = 1;
        useReadAhead = ((s3 | s5) != 0);
    } else if (lbn < pos && (lbn >> 4) == (pos >> 4)) {
        if ((s3 | s5) == 0) {
            useReadAhead = 0;
            a3arg = 3;
        } else {
            useReadAhead = 1;
            a3arg = 1;
        }
    } else {
        if (s3 != 0) {
            useReadAhead = 1;
            a3arg = 1;
        } else if (s5 != 0) {
            useReadAhead = 1;
            a3arg = 2;
        } else {
            u32 a0v = (u32)g_umd9660.unk1388;
            useReadAhead = 0;
            a3arg = 3;
            if (lbn < a0v) {
                if ((lbn >> 4) == (a0v >> 4)) {
                    useReadAhead = 1;
                    a3arg = 2;
                }
            } else if (a0v < lbn) {
                if ((lbn & 0x0ffffff0u) == (a0v >> 4)) {
                    useReadAhead = 1;
                    a3arg = 2;
                }
            }
        }
    }

    /* Drive the chosen model, then advance the running read-end (s0). */
    if (!useReadAhead) {
        umd9660_sub_62b8(lbn, sectors, s0, a3arg, zone, flag);
        s0 = (s32)(lbn + (u32)sectors);
    } else {
        umd9660_sub_6794(lbn, sectors, s0, a3arg, zone);
        s0 = (s32)(lbn + (u32)sectors);
        if (((s3 == 0 ? 1 : 0) & s5) != 0) {
            s5 = s0 + 128;
            g_umd9660.unk147C = s5;
        }
    }

    /* Record the new drive state and read-timing anchors. */
    t = sceKernelGetSystemTimeWide();
    timeLo = (s32)(u32)t;
    timeHi = (s32)(u32)((u64)t >> 32);
    g_umd9660.unk1470 = sectors;
    g_umd9660.unk1490 = timeLo;
    g_umd9660.unk1494 = timeHi;
    g_umd9660.unk1388 = s0;
    if (s3 != 0) {
        g_umd9660.unk1478 = flag | (s32)0xf0000000u;
        return s3;
    }
    g_umd9660.unk1478 = flag;
    g_umd9660.unk147C = (s32)(s0 + g_umd9660.unk1D10);
    return s3;
}

/*
 * sub_70b0: split the byte range [start, start+len) into 16-aligned blocks.
 * Returns the number of 16-byte blocks covering the range and reports the
 * aligned-down start and aligned-up end through the out pointers.
 */
static s32 umd9660_sub_70b0(u32 start, u32 len, u32 *alignedStart, u32 *alignedEnd)
{
    u32 base = start & ~0xFu;
    u32 lastBlock = (start + len - 1) & ~0xFu;

    *alignedStart = base;
    *alignedEnd = lastBlock + 16;
    if (base < lastBlock)
        return (s32)((lastBlock - base) >> 4) + 1;
    return 1;
}

/*
 * Append up to `count` consecutive 16-aligned block addresses (base, base+16,
 * ...) to one cache-directory ring. A free slot, if any, takes the first block;
 * otherwise insertion starts at the current ring index and overwrites. The ring
 * index is left pointing one past the last slot written.
 *
 * Retail inlines this identical loop once per ring (blocksA/blocksB); it is
 * factored here into a single helper.
 */
static void umd9660AddCacheBlocks(Umd9660CacheBlock *blocks, s32 cap, s32 *index,
                                  u32 base, s32 count)
{
    s32 i;
    s32 slot;
    s32 placed;
    u32 off;

    for (i = 0; i < cap; i++) {
        if (blocks[i].valid != 1)
            break;
    }
    if (i < cap) {
        slot = i;           /* free slot found */
        placed = 0;
    } else {
        slot = *index;      /* ring full: overwrite from the current index */
        placed = 1;
    }

    off = 0;
    for (i = 0; i < count; i++) {
        if (slot >= cap)
            slot = 0;
        *index = slot;
        if (!placed) {
            if (blocks[slot].valid != 1) {
                blocks[slot].valid = 1;
                blocks[slot].addr = base + off;
                off += 16;
                placed = 1;
            }
        } else {
            blocks[slot].addr = base + off;
            blocks[slot].valid = 1;
            off += 16;
        }
        if (i + 1 < count)
            slot++;
    }
    *index = slot + 1;
}

/*
 * sub_6ef8: add a run of 16-aligned block addresses to one of the two cache
 * directory rings. A non-zero `ring` selects the small ring (blocksB[8]); zero
 * selects the large ring (blocksA[232]).
 */
static void umd9660_sub_6ef8(u32 base, s32 count, s32 ring)
{
    if (ring != 0)
        umd9660AddCacheBlocks(g_umd9660.blocksB, 8, &g_umd9660.blockCountB, base, count);
    else
        umd9660AddCacheBlocks(g_umd9660.blocksA, 232, &g_umd9660.blockCountA, base, count);
}

/*
 * sub_70e8 / sub_7118: size the read-ahead prefetch for the current run and
 * queue it. The block count is derived from the 64-bit value
 * (prefetchCount:prefetchBase) - 40000 divided by 8000, biased by 64 and
 * clamped to 1008; the clamped byte count is recorded in unk1D10 and the
 * corresponding block count (/16) is inserted at `blockEnd`.
 */
static s32 umd9660_sub_70e8(u32 blockEnd, s32 ring)
{
    s32 count = g_umd9660.prefetchCount;    /* 0x14a4 */
    s32 base  = g_umd9660.prefetchBase;     /* 0x14a0 */
    s32 clamped;

    if (count > 0 || (count == 0 && (u32)base > 39999)) {
        u64 span = ((((u64)(u32)count) << 32) | (u32)base) - 40000;
        s32 scaled = (s32)(span / 8000) + 64;
        clamped = (scaled < 1008) ? scaled : 1008;
    } else {
        clamped = 64;
    }

    g_umd9660.unk1D10 = clamped;
    umd9660_sub_6ef8(blockEnd, clamped / 16, ring);
    return 0;
}

/*
 * sub_6d48: queue a read-ahead prefetch for the byte range [start, start+len).
 * The range is split into 16-aligned blocks (sub_70b0) which are inserted into
 * the directory; when `ring` is zero the aligned end is also sized and queued
 * through the prefetch sizer. The third argument is dead in retail.
 */
static s32 umd9660_sub_6d48(u32 start, s32 len, s32 unused, s32 ring)
{
    u32 alignedStart;
    u32 alignedEnd;
    s32 count;

    (void)unused;
    g_umd9660.unk1D10 = 0;
    count = umd9660_sub_70b0(start, (u32)len, &alignedStart, &alignedEnd);
    umd9660_sub_6ef8(alignedStart, count, ring);
    if (ring == 0)
        umd9660_sub_70e8(alignedEnd, 0);
    else
        g_umd9660.unk1D10 = 0;
    return 0;
}

/*
 * sub_2184 / sub_2244: the ISO9660 sector read engine (~690 instructions). It
 * builds a SCSI READ(10) descriptor, runs the read-ahead cache state machine,
 * serves a hit from the two sector buffers or issues the command through
 * sceUmdExecRead10Cmd, and drives a large SCSI-sense error-recovery loop.
 *
 * The read-ahead cache-extent classifier is expressed as an explicit decision
 * on the request's relation to the cached window, and the SCSI error recovery
 * as a bounded read-retry loop with a sense dispatch, rather than as the retail
 * routine's address-labelled basic blocks.
 */
static s32 umd9660_sub_2184(Umd9660Pool *unit, Umd9660ReadCmd *cmd, void *buf, s32 mode)
{
    Umd9660ScsiCmd sc;
    Umd9660RecoverCmd rc;
    u32 foundLba = 0;           /* sp48: sectors served from cache (3AD8E403) */
    s32 cacheBaseOut = -1;      /* sp52: reserved cache-slot base (3AD8E403) */
    s32 ioRet = 0;              /* sp56: running transfer/error status */
    s32 contig0 = 0, contig1 = 0; /* sp60/sp64: read-ahead probe outputs */
    SceUID alarm = 0;           /* sp72: command-timeout alarm */
    s32 retryCnt = 0;           /* sp76 */
    s32 modeFlag = 0;           /* sp80: cache-serve mode selector */
    void *cacheEntry = NULL;    /* sp84: reserved cache slot */
    s32 errCtx = 0;             /* sp88: extended transfer mode (mode 3 or 7) */
    void *senseBuf;             /* sp92: drive request-sense buffer (drive+0x28) */
    s32 disp = 0;               /* s6: cache-extent disposition code */
    s32 errFlag;                /* s6 (reused in the read loop) */
    s32 hit = 0;                /* s1 */
    u32 reqLbn;

    if (cmd == NULL || unit->drive == NULL || buf == NULL || (u32)mode >= 8)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    /* 0x2244: build the SCSI READ(10) descriptor on the stack. */
    sc.lbnLo = cmd->lbn;
    sc.lbnHi = 0;
    sc.sectors = (u16)cmd->sectors;
    sc.flags = (u8)((cmd->unk00 & 0xff) << 3);
    if (sceUmdMan_driver_65E2B3E0() != 0) {
        /* 0x2270: dual-layer remap for DVD-type media. */
        sc.lbnLo = umd9660DualLayerRemap(cmd->lbn);
        sc.lbnHi = 0;
        sc.modeByte = 0;
    } else {
        /* 0x2be8: add the medium base LBA and pick the transfer mode byte. */
        u32 base = sceUmdMan_driver_F31D8208();
        u32 oldLo = sc.lbnLo;
        sc.lbnLo = oldLo + base;
        sc.lbnHi = sc.lbnHi + (sc.lbnLo < oldLo ? 1u : 0u);
        switch (cmd->flags & 0xf) {
        case 1:  sc.modeByte = 32; break;
        case 2:  sc.modeByte = 64; break;
        case 3:  sc.modeByte = 96; break;
        default: sc.modeByte = 0;  break;
        }
    }

    reqLbn = sc.lbnLo;

    /*
     * Cache-extent classifier: relate the request to the cached window and pick
     * a disposition (disp): 1/2 extend a single-sector mode-1/4 window forward,
     * 3 extends a two-sector mode-5 window, 0 opens a fresh window. C is the
     * current window base.
     */
    {
        s32 C = g_umd9660.cachedBaseLba;
        s32 m14 = (mode == 1 || mode == 4);
        s32 hi0 = (sc.lbnHi == 0);

        if (reqLbn == (u32)C && hi0 && m14 && sc.sectors == 1 &&
            g_umd9660.cacheState != 2) {
            disp = 1;
            g_umd9660.cachedEndLba = (s32)reqLbn;
        } else if (reqLbn == (u32)(C + 1) && hi0 && m14 && sc.sectors == 1 &&
                   g_umd9660.cacheState == 5) {
            disp = 2;
            g_umd9660.cachedEndLba = (s32)reqLbn;
        } else if (reqLbn == (u32)C && hi0 && mode == 5 && sc.sectors == 2 &&
                   g_umd9660.cacheState == 5) {
            disp = 3;
            g_umd9660.cachedEndLba = (s32)(reqLbn + 1);
        } else {
            disp = 0;
            g_umd9660.cachedEndLba = (s32)(reqLbn + sc.sectors - 1);
            g_umd9660.engineState = 32;
            g_umd9660.cachedBaseLba = (s32)reqLbn;
        }
    }

    umd9660CacheSigWatchdog(g_umd9660.cachedBaseLba, sc.sectors);
    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED && !(cmd->flags & 0xf0)) {
        if (sceUmdCache_driver_FD44548C(sc.lbnLo, sc.lbnHi) == 0)
            hit = (sc.flags & 8) ? 0 : 1;
    }

    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED && hit) {
        /* Serve straight from the cache working set. */
        ioRet = sceUmdCache_driver_BAF33C55(sc.lbnLo, sc.sectors, cmd->bytes, buf, cmd->unk18,
                                            (cmd->flags & 1) ? 9 : mode);
        if (ioRet >= 0) {
            g_umd9660.engineState = 32;
            g_umd9660.cacheState = 0;
            sceKernelDelayThread(500);
            return 1;
        }
        /* Cache serve failed: spin the drive up and reserve a slot. */
        if (sceUmdMan_driver_9F106F73() < 0) {
            s32 w = sceUmdMan_driver_0DC8D26D();
            if (w < 0) {
                g_umd9660.cacheState = 0;
                return w;
            }
            ioRet = w;
            ioRet = sceUmdCache_driver_BAF33C55(sc.lbnLo, sc.sectors, cmd->bytes, buf,
                                                cmd->unk18, mode);
            if (ioRet >= 0) {
                g_umd9660.engineState = 32;
                sceUmdMan_driver_B0A43DA7();
                g_umd9660.cacheState = 0;
                return 1;
            }
            /* fall through to reserve a cache slot */
        }
        hit = 0;
        cacheEntry = sceUmdCache_driver_3AD8E403(sc.lbnLo, sc.sectors, &foundLba,
                                                 &cacheBaseOut, &ioRet);
        if (cacheEntry != NULL) {
            hit = 1;
            sc.sectors = (u16)foundLba;
            modeFlag = 2;
            umd9660InvalidateCache(cacheEntry, (s32)(foundLba << 11));
        }
    } else {
        /* Fresh read: spin up and invalidate the caller's buffer. */
        s32 w = sceUmdMan_driver_0DC8D26D();
        if (w < 0) {
            g_umd9660.cacheState = 0;
            return w;
        }
        ioRet = w;
        umd9660InvalidateCache(buf, cmd->bytes);
    }

    if (disp == 0) {
        sceKernelDcacheInvalidateRange(g_umd9660.sectorBuf0, 2048);
        sceKernelDcacheInvalidateRange(g_umd9660.sectorBuf1, 2048);
    }

    if (sceUmdGetDriveStatus() & 8) {
        /* Tray open: give up. */
        sceKernelDelayThread(1000);
        g_umd9660.engineState = 32;
        sceUmdMan_driver_B0A43DA7();
        g_umd9660.cacheState = 0;
        return (s32)0xc0210004;
    }

    if (disp != 0 && g_umd9660.engineState == 16) {
        /* Serve the window directly from the latched sector buffers. */
        if (mode == 1 || mode == 4) {
            s32 cs = g_umd9660.cacheState;
            void *b = NULL;
            if (cs == 1)
                b = g_umd9660.sectorBuf1;
            else if (cs == 4)
                b = g_umd9660.sectorBuf0;
            else if (cs == 5 && disp == 1)
                b = g_umd9660.sectorBuf1;
            else if (cs == 5 && disp == 2)
                b = g_umd9660.sectorBuf0;
            if (b != NULL) {
                memcpy(buf, (mode == 1) ? (void *)((u8 *)b + cmd->unk18) : b, cmd->bytes);
                sceUmdMan_driver_B0A43DA7();
                return 0;
            }
            /* else: fall through to a real read */
        } else if (mode == 5 && disp == 3) {
            memcpy(buf, (u8 *)&g_umd9660.cachedEndLba - cmd->unk18, cmd->unk18);
            memcpy((u8 *)buf + cmd->unk18, g_umd9660.sectorBuf0, cmd->unk1c);
            sceUmdMan_driver_B0A43DA7();
            return 0;
        }
        /* else: fall through to a real read */
    }

    /* Issue the read. */
    g_umd9660.engineState = 32;
    if (sceUmdMan_driver_65E2B3E0() != 0 && g_umd9660.unk1398 == 0)
        umd9660StampReadTime();
    alarm = sceUmdMan_driver_6519F8D1(0x3938700);
    errCtx = (mode == 3 || mode == 7);
    errFlag = (hit != 0);
    senseBuf = (u8 *)unit->drive + 0x28;

    /*
     * Read-with-recovery: each pass issues the command and either succeeds,
     * retries (continue), or leaves the loop with ioRet set (break). The sense
     * dispatch mirrors the retail error table; faults that need the command
     * timer fall through to the give-up check at the bottom of the loop.
     */
    for (;;) {
        if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED && errFlag) {
            ioRet = sceUmdMan_driver_E3716915(unit->drive, &sc, g_umd9660.sectorBuf1,
                                              (u32)(foundLba << 11), cacheEntry,
                                              g_umd9660.sectorBuf0, modeFlag);
            if (ioRet == 0) {
                /* Fill the reserved slot from the transfer buffers. */
                s32 off = (errCtx != 0) ? ((cmd->unk18 < 4) ? 0 : (cmd->unk18 & ~3))
                                        : cmd->unk18;
                sceUmdCache_driver_867AD031(cmd->bytes, cmd->unk18, cmd->bytesDup,
                                            g_umd9660.sectorBuf1, (u8 *)buf + off,
                                            g_umd9660.sectorBuf0, cacheEntry, mode);
                ioRet = sceUmdCache_driver_95E528B6(cacheBaseOut);
                break;
            }
        } else {
            sceKernelGetSystemTimeLow();
            ioRet = sceUmdMan_driver_E3716915(unit->drive, &sc, g_umd9660.sectorBuf1,
                                              (u32)cmd->bytesDup, (u8 *)buf + cmd->unk18,
                                              g_umd9660.sectorBuf0, mode);
            if (ioRet == 0)
                break;
        }

        /* Classify the fault. */
        if (sceUmdMan_driver_4FB913A3() & 0xf) {
            ioRet = (s32)0x80210001;
            break;
        }
        {
            s32 code = ioRet;
            if ((u32)(code + 0x7fdeeff8) < 2) {
                sceKernelDelayThread(1000);
                continue;
            }
            if (code == (s32)0x802110d0) {
                rc.op = 2;
                rc.unk10 = 0;
                rc.unk14 = 0;
                umd9660_sub_3cac(unit, &rc);
                continue;
            }
            if (code == (s32)0x80211017 || code == (s32)0x80010074 ||
                code == (s32)0xc0212004)
                continue;
            if (code == (s32)0x80010001 || code == (s32)0x80210003)
                break;
            if (code == (s32)0x80211020) {
                ioRet = (s32)0x80210001;
                break;
            }
        }
        sceUmdMan_driver_2CBE959B(unit->drive, senseBuf, 18);
        {
            s32 sense = sceUmdMan_driver_C8D137FA(senseBuf);
            if (sense == (s32)0x802110b2) {
                rc.op = 1;
                rc.unk10 = 0;
                rc.unk14 = 0;
                umd9660_sub_3cac(unit, &rc);
                continue;
            }
            ioRet = sense;
            if (sense == (s32)0x80211006) {
                sceKernelDelayThread(1000);
                sceUmdMan_driver_1FE34641();
                continue;
            }
            if (sense == (s32)0x80210002 || sense == (s32)0xc0210004)
                break;
            if (sense == (s32)0xc0210005) {
                s32 old = retryCnt;
                retryCnt = old + 1;
                if (old >= 4)
                    break;
                /* old < 4: fall through to the give-up check */
            } else if (sense == (s32)0x802110a0) {
                *((s32 *)((u8 *)unit->drive + 0x10)) = 32;
                *((s32 *)((u8 *)unit->drive + 0x0c)) = 16;
                ioRet = (s32)0x80210003;
                break;
            } else if (sense == (s32)0x802110a1) {
                *((s32 *)((u8 *)unit->drive + 0x10)) = 32;
                *((s32 *)((u8 *)unit->drive + 0x0c)) = 32;
                ioRet = (s32)0x80210003;
                break;
            } else if (sense == (s32)0x802110b1) {
                if (sceUmdMan_driver_1F9AFFF4(0) != 0 && retryCnt >= 6) {
                    rc.op = 2;
                    retryCnt = 0;
                    rc.unk10 = 0;
                    rc.unk14 = 0;
                    sceUmdMan_driver_17F40D76();
                    umd9660_sub_3cac(unit, &rc);
                }
                retryCnt++;
                /* fall through to the give-up check */
            } else if (sense == (s32)0x802110d0) {
                rc.op = 2;
                rc.unk10 = 0;
                rc.unk14 = 0;
                umd9660_sub_3cac(unit, &rc);
                continue;
            }
            /* default and the fall-through senses land on the give-up check */
        }

        /* Command timer still running: retry; otherwise give up. */
        if (sceUmdMan_driver_2CE918B1() != 1)
            continue;
        sceUmdMan_driver_1FE34641();
        ioRet = (s32)0x80010074;
        break;
    }

    /* Read epilogue: cancel the timeout alarm and schedule the next read-ahead. */
    sceUmdMan_driver_709E7035(alarm);
    if (ioRet >= 0) {
        if (sceUmdMan_driver_65E2B3E0() != 0 && g_umd9660.unk1398 == 0) {
            s32 flB = sc.flags & 8;
            s32 flC = cmd->flags & 3;
            contig0 = 0;
            if (g_umd9660.unk139C == 0) {
                if (umd9660_sub_5d4c(cmd->lbn, sc.sectors, flB, flC, &contig0, &contig1) == 0) {
                    s32 arg0, arg1;
                    if (contig0 != 0 && contig1 != 0) {
                        arg0 = contig0;
                        arg1 = contig1 << 4;
                    } else {
                        arg0 = cmd->lbn;
                        arg1 = sc.sectors;
                    }
                    umd9660_sub_6d48((u32)arg0, arg1, flB, flC);
                }
            } else {
                contig1 = 0;
            }
        }
        sceKernelGetSystemTimeLow();
    } else {
        g_umd9660.engineState = 32;
    }
    g_umd9660.cacheState = mode;
    sceUmdMan_driver_B0A43DA7();
    return ioRet;
}

/*
 * sub_2cfc: reassemble a read whose transfer spanned the sector-aligned work
 * buffers into the caller's output buffer. The selector (0..7) encodes which
 * combination of leading/trailing partial sectors was buffered; selectors 0 and
 * 2 need no copy. g_umd9660.engineState latches the "sector buffer valid" state
 * so the full-sector copies run only once per buffered sector.
 */
static s32 umd9660_sub_2cfc(Umd9660ReadCmd *cmd, void *buf, s32 sel)
{
    u8 *out = buf;

    if (cmd == NULL || buf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    switch (sel) {
    case 1:
        if (g_umd9660.engineState != 16) {
            memcpy(out, &g_umd9660.sectorBuf1[cmd->unk18], cmd->bytes);
            g_umd9660.engineState = 16;
        }
        break;
    case 3:
        memcpy(out, (u8 *)&g_umd9660.cachedEndLba - cmd->unk18, cmd->unk18);
        break;
    case 4:
        if (g_umd9660.engineState != 16) {
            memcpy(out, &g_umd9660.sectorBuf0[0], cmd->bytes);
            g_umd9660.engineState = 16;
        }
        break;
    case 5:
        if (g_umd9660.engineState != 16) {
            memcpy(out, (u8 *)&g_umd9660.cachedEndLba - cmd->unk18, cmd->unk18);
            memcpy(out + cmd->unk18, &g_umd9660.sectorBuf0[0], cmd->unk1c);
            g_umd9660.engineState = 16;
        }
        break;
    case 6:
        memcpy(out + cmd->bytesDup, &g_umd9660.sectorBuf0[0], cmd->unk1c);
        break;
    case 7:
        memcpy(out, &g_umd9660.sectorBuf1[2048 - cmd->unk18], cmd->unk18);
        memcpy(out + cmd->unk18 + cmd->bytesDup, &g_umd9660.sectorBuf0[0], cmd->unk1c);
        break;
    case 0:
    case 2:
        break;
    default:
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    }
    return 0;
}

/*
 * sub_2e88: the selector-3 and selector-7 variants of the reassembly above, for
 * reads whose leading fragment is not 4-byte aligned. The partial head already
 * copied into the output is first shifted up to the aligned boundary with a
 * memmove, then the sector-buffer tail is appended. Other selectors are no-ops.
 */
static s32 umd9660_sub_2e88(Umd9660ReadCmd *cmd, void *buf, s32 sel)
{
    u8 *out = buf;
    s32 u;

    if (cmd == NULL || buf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (sel >= 8)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    u = cmd->unk18;
    if (sel == 3) {
        if (u >= 5)
            memmove(out + u, out + (u & ~3), cmd->bytesDup);
        else if (u < 4)
            memmove(out + u, out, cmd->bytesDup);
        memcpy(out, (u8 *)&g_umd9660.cachedEndLba - u, u);
    } else if (sel == 7) {
        if (u >= 5)
            memmove(out + u, out + (u & ~3), cmd->bytesDup);
        else if (u < 4)
            memmove(out + u, out, cmd->bytesDup);
        memcpy(out, &g_umd9660.sectorBuf1[2048 - u], u);
        memcpy(out + u + cmd->bytesDup, &g_umd9660.sectorBuf0[0], cmd->unk1c);
    }
    return 0;
}

/*
 * sub_2c4c: after a cached/raw read completes, reassemble the transfer into the
 * caller's buffer. Builds the same 3-bit selector the read engine used (from the
 * leading/middle/trailing fragment lengths) and hands it to the matching slicer:
 * sub_2e88 for an unaligned leading fragment, sub_2cfc otherwise.
 */
static s32 umd9660_sub_2c4c(void *buf, Umd9660ReadCmd *cmd, s32 result)
{
    s32 sel;

    if (buf == NULL || cmd == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (result != 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    sel = (cmd->unk18 != 0);
    if (cmd->bytesDup != 0)
        sel |= 2;
    if (cmd->unk1c != 0)
        sel |= 4;

    if (sel == 3 || sel == 7) {
        if (cmd->unk18 == 0 || (cmd->unk18 >= 4 && (cmd->unk18 & 3) == 0))
            return umd9660_sub_2cfc(cmd, buf, sel);
        return umd9660_sub_2e88(cmd, buf, sel);
    }
    return umd9660_sub_2cfc(cmd, buf, sel);
}

/*
 * sub_39b8: sample the drive's current read-head sector. On non-UMD media the
 * module-local position export is returned; otherwise the head is read out of
 * the drive context (field 0x74) under the drive semaphore.
 */
static s32 umd9660_sub_39b8(void)
{
    if (sceUmdMan_driver_65E2B3E0() != 0)
        return sceUmd9660_driver_40FF9B68();

    sceUmdMan_driver_0DC8D26D();
    sceUmdMan_driver_D1478023();
    return *(s32 *)((u8 *)sceUmdMan_driver_B0A43DA7() + 116);
}

/* sub_4178: true when any of the low four interrupt-state bits are set. */
static s32 umd9660_sub_4178(void)
{
    return (sceUmdMan_driver_4FB913A3() & 0xf) != 0;
}

/*
 * sub_2fcc: the "SceUmd9660CacheIO" worker thread. It never returns; it blocks
 * for the next read-ahead request, paces itself against the predicted head
 * position, reserves a cache slot, and either serves the window straight from
 * cache or issues a READ(10) through sceUmdExecRead10Cmd. It is structured as a
 * worker loop: an outer request loop, an inner read-retry loop bounded to 30 s,
 * and a shared disc-change epilogue.
 */
static s32 umd9660CacheIoThread(SceSize args, void *argp)
{
    Umd9660Pool *pool;
    void *drive;
    void *senseBuf;
    Umd9660CacheReq req;
    Umd9660ScsiCmd sc;
    Umd9660RecoverCmd rc;
    s32 cacheBase = -1;         /* sp100: reserved cache-slot base (committed by 95E528B6) */
    s32 result = 0;             /* sp104: running request status */
    s32 probe0 = 0, probe1 = 0; /* sp108/sp112: read-ahead probe outputs */
    s32 head = 0;               /* s0 (first lifetime): predicted read-head LBA */
    void *slot = NULL;          /* s0 (second lifetime): reserved cache slot */
    s32 tgtLba = 0;             /* s1: read-ahead window target LBA */
    s32 prefetch = 0;           /* sp96: sectors to prefetch (served count after 3AD8E403) */
    s32 byteSize = 0;           /* s3: window size in bytes */
    u32 startTime = 0;          /* s2: read start timestamp */
    s32 t5, wait0;

    (void)args;
    (void)argp;

    pool = umd9660GetPool(0);
    drive = pool->drive;
    req = (Umd9660CacheReq){ 0 };
    senseBuf = (u8 *)drive + 0x28;

    for (;;) {
        /* Tear down the previous streaming handle when a flush was requested. */
        if (req.flush) {
            sceUmdCache_driver_BBB3F604();
            sceUmdCache_driver_40632C0B(req.handle, 0);
            sceUmdCache_driver_0E629562(req.handle);
            req = (Umd9660CacheReq){ 0 };
            sceUmdCache_driver_CF91F80F();
        }

        g_umd9660.cacheEnabled = 0;
        result = sceUmdCache_driver_1FF73218();
        if (result < 0)
            continue;
        g_umd9660.cacheEnabled = 1;
        head = umd9660_sub_39b8();
        sceUmdCache_driver_BBB3F604();
        result = sceUmdCache_driver_4C649052(&req);
        if (result <= 0) {
            sceUmdCache_driver_CF91F80F();
            continue;
        }

        t5 = req.span << 6;
        tgtLba = req.baseLba + t5 * req.mult;
        prefetch = (t5 < 3201) ? t5 : 3200;
        wait0 = ((u32)head < (u32)tgtLba);
        {
            u32 d = (u32)(req.pace * 5);
            sceKernelDelayThread(d < 25001u ? d : 25000u);
        }
        if (wait0) {
            sceUmdCache_driver_CF91F80F();
            continue;
        }

        if ((u32)(head + 1) < (u32)(tgtLba + prefetch))
            prefetch = head - tgtLba + 1;
        slot = sceUmdCache_driver_3AD8E403((u32)tgtLba, prefetch, (u32 *)&prefetch,
                                           &cacheBase, &result);
        if (slot == NULL) {
            sceUmdCache_driver_CF91F80F();
            continue;
        }

        sc.lbnLo = (u32)tgtLba;
        sc.lbnHi = 0;
        sc.sectors = (u16)prefetch;
        sc.flags = 0;
        sc.modeByte = 0;
        sc.unk0c = 0;
        byteSize = (s32)((u32)(u16)prefetch << 11);
        result = sceUmdCache_driver_BAF33C55((u32)tgtLba, prefetch, byteSize, slot, 0, 8);
        if (result >= 0) {
            /* queued for background read: release and wait for the next request */
            sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
            sceUmdCache_driver_CF91F80F();
            continue;
        }

        /* Synchronous fallback: the background read could not be queued. */
        result = sceUmdMan_driver_0DC8D26D();
        if (result < 0) {
            sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
            sceUmdCache_driver_CF91F80F();
            continue;
        }
        if (umd9660_sub_4178()) {
            result = (s32)0x80210001;
            sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
            sceUmdCache_driver_CF91F80F();
            sceUmdMan_driver_B0A43DA7();
            continue;
        }
        startTime = sceKernelGetSystemTimeLow();

        /*
         * Issue the read directly, retrying transient faults within a 30 s
         * budget.  Each path leaves the loop (break) for the disc-change
         * epilogue below, or re-reads (continue).
         */
        for (;;) {
            result = sceUmdMan_driver_E3716915(drive, &sc, g_umd9660.sectorBuf1,
                                               (u32)byteSize, slot, g_umd9660.sectorBuf0, 2);
            if (result == 0) {
                result = sceUmdCache_driver_95E528B6(cacheBase);
                sceKernelGetSystemTimeLow();
                break;
            }

            if (result == (s32)0x80211008 || result == (s32)0x80211009 ||
                result == (s32)0x8021100d || result == (s32)0x80211017 ||
                result == (s32)0x80010074 || result == (s32)0xc0212004) {
                sceKernelDelayThread(1000);
                /* fall through to the retry-budget check */
            } else if (result == (s32)0x80211020) {
                sceKernelDelayThread(5000);
                sceUmdMan_driver_1FE34641();
                /* fall through to the retry-budget check */
            } else if (result == (s32)0x8021100f) {
                s32 err;
                sceUmdMan_driver_2CBE959B(drive, senseBuf, 18);
                err = sceUmdMan_driver_C8D137FA(senseBuf);
                result = err;
                if (err == (s32)0x80210002 || err == (s32)0xc0210004) {
                    result = sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
                    break;
                }
                if (err == (s32)0x802110a0) {
                    *(s32 *)((u8 *)drive + 0x0c) = 16;
                    *(s32 *)((u8 *)drive + 0x10) = 32;
                    sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
                    result = (s32)0x80210003;
                    break;
                }
                if (err == (s32)0x802110a1) {
                    *(s32 *)((u8 *)drive + 0x10) = 32;
                    *(s32 *)((u8 *)drive + 0x0c) = 32;
                    sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
                    result = (s32)0x80210003;
                    break;
                }
                /* any other sense: fall through to the retry-budget check */
            } else if (result == (s32)0x802110d0) {
                rc.op = 2;
                rc.unk10 = 0;
                rc.unk14 = 0;
                result = umd9660_sub_3cac(pool, &rc);
                continue;
            } else {
                result = sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
                if (result < 0)
                    break;
                /* fall through to the retry-budget check */
            }

            /* retry budget (L_328c): give up through the disc-change epilogue */
            if (umd9660_sub_4178()) {
                result = sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
                if (result >= 0)
                    result = (s32)0x80210001;
                break;
            }
            if (30000000u < (u32)(sceKernelGetSystemTimeLow() - startTime)) {
                result = sceUmdCache_driver_0EB8FFF4((u32)tgtLba, prefetch, slot);
                break;
            }
            /* within budget: re-read */
        }

        /* Disc-change / read-ahead bookkeeping after a synchronous attempt. */
        if (sceUmdMan_driver_65E2B3E0() != 0 && g_umd9660.unk1398 == 0) {
            probe0 = 0;
            probe1 = 0;
            if (g_umd9660.unk139C == 0) {
                if (umd9660_sub_5d4c((u32)tgtLba, prefetch, 0, 0, &probe0, &probe1) == 0)
                    umd9660_sub_6d48((u32)tgtLba, prefetch, 0, 0);
            }
        }
        sceUmdCache_driver_CF91F80F();
        sceUmdMan_driver_B0A43DA7();
        g_umd9660.cacheEnabled = 0;
    }

    return 0;   /* not reached: the worker loops until the thread is deleted */
}

/*
 * sub_4bb0: create and start the cache worker thread (priority 16, 2 KiB
 * stack). The thread id is stashed for module shutdown and the cache-active
 * latch is cleared before the thread is scheduled.
 */
static s32 umd9660_sub_4bb0(void)
{
    SceUID thid;

    thid = sceKernelCreateThread("SceUmd9660CacheIO", umd9660CacheIoThread, 16, 2048, 1, NULL);
    if (thid < 0)
        return thid;

    g_umd9660.unk13A0 = thid;
    g_umd9660.cacheEnabled = 0;
    sceKernelStartThread(thid, 0, NULL);
    return 0;
}

/* sub_2124: validate the read parameters before entering the read engine. */
static s32 umd9660ReadExec(Umd9660Pool *unit, Umd9660ReadCmd *cmd, void *buf, s32 mode, s32 variant)
{
    if (unit == NULL || cmd == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (buf == NULL || mode >= 8)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if ((u32)variant >= 3)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return umd9660_sub_2184(unit, cmd, buf, mode);
}

/*
 * sub_1f4c: read sectors through the cache (or raw) with disc-change retry.
 * Builds a transfer mode from the command flags and the cache-enabled flag,
 * waits for the drive if the UMD is still spinning up, flushes/refreshes the
 * cache around a disc change, then runs the read engine.
 */
static s32 umd9660ReadWithCache(Umd9660Pool *unit, void *buf, s32 bytes, Umd9660ReadCmd *cmd)
{
    s32 mode;
    s32 variant;
    s32 ret;
    s32 retried = 0;

    if (unit == NULL || cmd == NULL || buf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (bytes < cmd->bytes)
        return SCE_ERROR_ERRNO_NO_FREE_BUF_SPACE;

    mode = (cmd->unk18 != 0) ? 1 : 0;
    if (cmd->bytesDup != 0)
        mode |= 2;
    if (cmd->unk1c != 0)
        mode |= 4;

    /*
     * Pick the entry path once: with the cache enabled and the medium present
     * the transfer runs straight away; a medium reported not present (or the
     * cache being disabled) first spins the drive up via sceUmdMan_driver_0DC8D26D.
     * Each path performs the single read below exactly once.
     */
    if (g_umd9660.cacheEnabled != 0 && sceUmdMan_driver_65E2B3E0() != 0) {
        if ((sceUmdMan_driver_4FB913A3() & 0x40) != 0) {
            ret = sceUmdMan_driver_0DC8D26D();
            if (ret < 0)
                return ret;
            retried = 1;
        }
    } else if (g_umd9660.cacheEnabled == 0) {
        ret = sceUmdMan_driver_0DC8D26D();
        if (ret < 0)
            return ret;
        retried = 1;
    }

    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED)
        sceUmdCache_driver_BBB3F604();

    if (mode == 3 || mode == 7) {
        s32 v = cmd->unk18;
        if (v == 0)
            variant = 1;
        else if (v < 4)
            variant = 2;
        else if ((v & 3) != 0)
            variant = 2;
        else
            variant = 1;
    } else {
        variant = 0;
    }

    ret = umd9660ReadExec(unit, cmd, buf, mode, variant);

    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED)
        sceUmdCache_driver_CF91F80F();
    if (retried)
        sceUmdMan_driver_B0A43DA7();
    return ret;
}

/*
 * sub_1ea0: validate the mount unit and transfer mode, then dispatch the read.
 * Only mode 1 (ordinary read) reaches the dispatcher; other modes are rejected.
 */
static s32 umd9660ReadSectorsInner(Umd9660Pool *unit, void *buf, s32 bytes,
                                   Umd9660ReadCmd *cmd, s32 mode)
{
    if (unit == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (buf == NULL || unit->drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (bytes == 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (mode == 1) {
        s32 ret = umd9660ReadWithCache(unit, buf, bytes, cmd);
        if (ret < 0)
            return ret;
        return umd9660_sub_2c4c(buf, cmd, ret);
    }
    return (mode == 2) ? SCE_ERROR_ERRNO_NOT_SUPPORTED : SCE_ERROR_ERRNO_INVALID_ARGUMENT;
}

/*
 * sub_1e34: validate that the output buffer lies in a readable main-memory
 * region (0x220202 selects the allowed 0x0800_0000-aligned windows) and is
 * word aligned, then perform an ordinary read.
 */
static s32 umd9660ReadSectors(Umd9660Pool *unit, void *buf, s32 bytes, Umd9660ReadCmd *cmd)
{
    u32 region = ((u32)buf >> 27) & 0x1f;

    if (buf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (((0x00220202u >> region) & 1) != 1)
        return SCE_ERROR_ERRNO_ADDR_OUT_OF_MAIN_MEM;
    if (((u32)buf & 3) != 0)
        return SCE_ERROR_ERRNO_FILE_INVALID_ADDR;
    return umd9660ReadSectorsInner(unit, buf, bytes, cmd, 1);
}

/*
 * @0x147c: unpack the read descriptor (passed through sceKernelExtendKernelStack)
 * and dispatch the transfer against the file's mount unit.
 */
static s32 umd9660ReadStackHandler(void *args)
{
    Umd9660ReadReq *req = args;
    Umd9660Pool *unit;

    if (req == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    unit = umd9660GetPool(req->iob->i_unit);
    return umd9660ReadSectors(unit, req->buf, req->bytes, req->cmd);
}

/*
 * read-inner @0x24c: lock the handle, clamp the request to the end of the file,
 * build the sector-read descriptor and run the transfer on a fresh kernel stack,
 * then advance both the handle and iob positions. "size" is a sector count.
 */
static SceSSize umd9660ReadFile(SceIoIob *iob, Umd9660File *handle, void *buf, SceSize size)
{
    Umd9660ReadReq req;
    Umd9660ReadCmd cmd;
    s32 sectors = (s32)size;
    u32 posLo;
    s32 bytes;
    s32 ret;

    ret = sceKernelWaitSema(handle->sema, 1, NULL);
    if (ret < 0) {
        sceUmdMan_driver_B0A43DA7();
        return ret;
    }

    posLo = (u32)handle->pos;
    if (handle->maxLba < posLo) {
        ret = SCE_UMD_ERROR_LBA_OUT_OF_RANGE;
    } else {
        if (handle->maxLba < posLo + (u32)sectors - 1)
            sectors = (s32)(handle->maxLba - posLo + 1);

        bytes = sectors << 11;      /* 2048 bytes per sector */

        cmd.unk00 = 0;
        cmd.flags = handle->flags & 0xf0;
        cmd.lbn = posLo;
        cmd.sectors = sectors;
        cmd.bytes = bytes;
        cmd.bytesDup = bytes;
        cmd.unk18 = 0;
        cmd.unk1c = 0;
        cmd.unk20 = 0;

        req.iob = iob;
        req.unk04 = 0;
        req.constant36 = 36;
        req.bytes = bytes;
        req.unk10 = 0;
        req.cmd = &cmd;
        req.buf = buf;

        ret = sceKernelExtendKernelStack(4096, umd9660ReadStackHandler, &req);
        if (ret == 0) {
            ret = sectors;
            handle->pos += (u32)sectors;
            iob->i_fpos += (u32)sectors;
        }
    }

    sceKernelSignalSema(handle->sema, 1);
    return sceUmd_040A7090(ret);
}

/*
 * sub_16d8: resolve an lseek on an open handle.  indata carries the signed
 * 64-bit offset (word 0 low, word 1 high) and a whence selector (word 3):
 * 0 seeks from the start, 1 from the current sector, 2 from the medium end
 * (maxLba).  The new position is validated against [0, maxLba] and committed
 * to handle->pos.
 *
 * The result is packed as a 64-bit value: on success the new position (whose
 * high word is 0), otherwise an error code in the low word with the high word
 * set to -1, so the caller detects failure with a single sign test.
 */
static s64 umd9660_sub_16d8(Umd9660File *handle, u32 offLo, u32 offHi, s32 whence)
{
    u64 base;
    u64 pos;

    if (handle == NULL)
        return (s64)(0xFFFFFFFF00000000ULL | (u32)SCE_ERROR_ERRNO_INVALID_ARGUMENT);

    switch (whence) {
    case 0:
        base = 0;
        break;
    case 1:
        base = (u64)handle->pos;
        break;
    case 2:
        base = (u64)handle->maxLba;
        break;
    default:
        return (s64)(0xFFFFFFFF00000000ULL | (u32)SCE_ERROR_ERRNO_INVALID_ARGUMENT);
    }

    pos = base + (((u64)offHi << 32) | offLo);
    if (pos > (u64)handle->maxLba)
        return (s64)(0xFFFFFFFF00000000ULL | 0x8001b003u);   /* out of range */

    handle->pos = (SceOff)pos;
    return (s64)pos;
}

/*
 * sub_5ffc: model the mechanical seek latency of a DVD-based UMD.  sub_6b38
 * classifies the move from the previous read-end LBA (unk147C) to lba into a
 * distance and a zone code; this routine turns that into a sceKernelDelayThread
 * so the read timing matches a real drive.  The per-zone distance bump tables
 * and the ~2.65 s clamp are reproduced from the retail firmware.  unk1474
 * carries the resulting head state (0 or 2) into the next seek.
 */
static void umd9660_sub_5ffc(u32 lba)
{
    s32 zone = 0;
    u32 dist;
    u32 delay;
    s32 state;

    dist = (u32)umd9660_sub_6b38(lba, (u32)g_umd9660.unk147C, &zone);
    delay = dist * 5;
    if (zone & 1)
        delay += 50000;

    state = g_umd9660.unk1474;
    if (state == 0 && (zone & 2)) {
        if ((u32)(dist - 10753) > 54782)
            delay += (dist > 65536) ? 0xa0000 : 0x28000;
        else
            delay += 0x60000;
    } else if ((state & 2) && !(zone & 2)) {
        if (dist < 12289)
            delay += 0x30000;
        else if (dist <= 65535)
            delay += 0x80000;
        else if ((u32)(dist - 0x10001) <= 0xffff)
            delay += 0x50000;
        else if (dist <= 0x2ffff)
            delay += 0xa0000;
    } else {
        if (dist < 65) {
            /* below the seek floor: no extra latency */
        } else if ((u32)(dist - 513) < 496) {
            delay += 0x15000;
        } else if ((u32)(dist - 1009) < 3088) {
            delay += 0x5000;
        } else if ((u32)(dist - 4097) <= 0xefff) {
            delay += 0x90000;
        }
    }

    if (delay > 0x28847a)
        delay = 0x28847a;
    if (delay != 0)
        sceKernelDelayThread(delay);

    g_umd9660.unk147C = (s32)lba;
    g_umd9660.unk1474 = (zone & 2) ? 2 : 0;
}

/*
 * sub_3b08: position the physical drive at lba and read the sector under a
 * 10-second watchdog.  When a cached disc-info snapshot exists the LBA is
 * rebased by the medium offset; otherwise it is remapped for a dual-layer disc
 * and, for a DVD medium with the cache idle, handed to the seek-latency model
 * first.  Transient SCSI sense makes the access retry until it clears, the
 * watchdog fires, or a terminal sense maps to a UMD error.
 */
static s32 umd9660_sub_3b08(Umd9660Pool *pool, u32 lba)
{
    void *drive;
    u8 *sense;
    SceUID alarm;
    u32 target;
    s32 result = SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    if (pool == NULL)
        return result;

    drive = pool->drive;

    if (sceUmdMan_driver_3A05AC3C() != 0) {
        target = lba + sceUmdMan_driver_F31D8208();
    } else {
        target = umd9660DualLayerRemap(lba);
        if (sceUmdMan_driver_65E2B3E0() != 0 &&
            g_umd9660.unk1398 == 0 && g_umd9660.unk139C == 0)
            umd9660_sub_5ffc(target);
    }

    sense = (u8 *)drive + 0x28;
    sceUmdMan_driver_0DC8D26D();
    alarm = sceUmdMan_driver_6519F8D1(10000000);

    for (;;) {
        if (sceUmdMan_driver_2CE918B1() == 1) {
            result = (s32)0x80010074;
            break;
        }
        result = sceUmdMan_driver_B01F65CE(drive, target, 0);
        if (result == 0)
            break;
        if (result == (s32)0x80211020) {
            result = (s32)0x80210001;
            break;
        }
        sceUmdMan_driver_2CBE959B(drive, sense, 18);
        result = sceUmdMan_driver_C8D137FA(sense);
        if (result == (s32)0x80210001 || result == (s32)0x80210002 ||
            result == (s32)0xc0210005)
            break;
        if (result == (s32)0x802110a0 || result == (s32)0x802110a1) {
            result = (s32)0x80210003;
            break;
        }
    }

    sceUmdMan_driver_709E7035(alarm);
    sceUmdMan_driver_B0A43DA7();
    return result;
}

/* df_ioctl dispatch @0x6a8. */
static int umd9660IoctlInternal(SceIoIob *iob, int cmd, void *indata, SceSize inlen,
                                void *outdata, SceSize outlen)
{
    Umd9660File *handle = iob->i_private;
    Umd9660Pool *pool;
    s32 ret;

    ret = sceKernelWaitSema(handle->sema, 1, NULL);
    if (ret < 0)
        return ret;

    pool = umd9660GetPool(iob->i_unit);
    if (pool == NULL) {
        sceKernelSignalSema(handle->sema, 1);
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    }

    switch ((u32)cmd) {
    case 0x208001:      /* control codes with no device action */
    case 0x208006:
    case 0x20800c:
    case 0x208010:
    case 0x208011:
    case 0x208081:
    case 0x208082:
        ret = 0;
        break;

    case 0x1D20001:     /* query the current sector position */
        if (outdata == NULL || outlen < 4) {
            ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        } else {
            *(u32 *)outdata = (u32)handle->pos;
            ret = 0;
        }
        break;

    case 0x1F30003: {   /* read a run of sectors straight into outdata */
        Umd9660ReadCmd rc;
        u32 posLo;
        s32 sectors;
        s32 bytes;

        if (indata == NULL || inlen < 4 || outdata == NULL) {
            ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;
            break;
        }
        sectors = *(s32 *)indata;
        if (outlen < (SceSize)sectors) {
            ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;
            break;
        }
        posLo = (u32)handle->pos;
        if ((u64)handle->pos + (u64)(s64)sectors > (u64)handle->maxLba)
            sectors = (s32)(handle->maxLba - posLo + 1);
        bytes = sectors << 11;

        rc.unk00 = 1;
        rc.flags = 0;
        rc.lbn = posLo;
        rc.sectors = sectors;
        rc.bytes = bytes;
        rc.bytesDup = bytes;
        rc.unk18 = 0;
        rc.unk1c = 0;

        ret = umd9660ReadSectors(handle->unit, outdata, bytes, &rc);
        if (ret == 0) {
            handle->pos += (u32)sectors;
            ret = sectors;
        }
        break;
    }

    case 0x1F100A6: {   /* seek the handle, then position the drive */
        u32 *in = indata;
        s64 np;

        if (indata == NULL || inlen < 4) {
            ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;
            break;
        }
        np = umd9660_sub_16d8(handle, in[0], in[1], (s32)in[3]);
        iob->i_fpos = np;
        if (np < 0)
            ret = (s32)np;
        else
            ret = umd9660_sub_3b08(pool, (u32)handle->pos);
        break;
    }

    case 0x1F010DB:     /* notify the UMD cache after a disc event */
        if (sceUmd9660_driver_44FD6377("umd") == 0)
            ret = 0;
        else
            ret = sceUmdCache_driver_0A9E1368();
        break;

    default:
        ret = SCE_ERROR_ERRNO_NOT_SUPPORTED;
        break;
    }

    sceKernelSignalSema(handle->sema, 1);
    return sceUmd_040A7090(ret);
}

/* ------------------------------------------------------------------------- */
/* df_devctl helper graph: UMD-cache leaves, drive-control wrappers, the SCSI  */
/* issuers, the "umdN:" device parser and the mount chain.                     */
/* ------------------------------------------------------------------------- */

/*
 * sub_4360 (@0x4360): forward a "read disc structure" request to the UMD cache
 * when a disc change is pending, remapping the LBA for a dual-layer DVD.
 * mode 1 issues only; mode 2 also returns the cache result through outbuf.
 */
static s32 umd9660_sub_4360(const s32 *indata, s32 mode, s32 *outbuf)
{
    u32 lba;
    s32 ret;

    if (g_umd9660.discChangeFlag != UMD9660_DISC_CHANGED)
        return 0;
    if (indata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (mode == 2 && outbuf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    if (sceUmdMan_driver_65E2B3E0() != 0)
        lba = umd9660DualLayerRemap((u32)indata[1]);
    else
        lba = (u32)indata[1];

    ret = sceUmdCache_driver_C024773B(lba, indata[3], 0, mode);
    if (ret < 0)
        return ret;
    if (mode == 2)
        *outbuf = ret;
    return 0;
}

/* sub_4430 (@0x4430): query a UMD-cache value; 0 when no disc change pending. */
static s32 umd9660_sub_4430(s32 val, s32 *out)
{
    if (g_umd9660.discChangeFlag != UMD9660_DISC_CHANGED) {
        *out = 0;
        return 0;
    }
    return sceUmdCache_driver_755CD150(val, out);
}

/* sub_4afc (@0x4afc) / sub_4b74 (@0x4b74): cache ops gated on a pending change. */
static s32 umd9660_sub_4afc(s32 handle)
{
    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED)
        return sceUmdCache_driver_D53A5C0D(handle);
    return 0;
}

static s32 umd9660_sub_4b74(s32 handle)
{
    if (g_umd9660.discChangeFlag == UMD9660_DISC_CHANGED)
        return sceUmdCache_driver_79D5BE47(handle);
    return 0;
}

/*
 * Drive-control wrappers (@0x4808..0x4958). Each takes the manager lock
 * (sceUmdMan_driver_0DC8D26D), forwards to the drive, then releases it
 * (sceUmdMan_driver_B0A43DA7). Pattern A null-checks both the pool and its
 * drive context before locking.
 */
static s32 umd9660_sub_4808(Umd9660Pool *pool)
{
    void *drive;
    s32 ret;
    if (pool == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    if (drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_43894A44(drive);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_485c(Umd9660Pool *pool)
{
    void *drive;
    s32 ret;
    if (pool == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    if (drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_CADCF4E0(drive);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_48b0(Umd9660Pool *pool)
{
    void *drive;
    s32 ret;
    if (pool == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    if (drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_88162E10(drive);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_4904(Umd9660Pool *pool)
{
    void *drive;
    s32 ret;
    if (pool == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    if (drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_1EC3FD42(drive);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_4958(Umd9660Pool *pool, void *arg)
{
    void *drive;
    s32 ret;
    if (pool == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    if (drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_32FB5BB9(drive, arg);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

/*
 * Pattern B (@0x368c..0x457c): only the pool is null-checked; the drive context
 * is read under the lock and passed through without a second check.
 */
static s32 umd9660_sub_368c(Umd9660Pool *pool, const s32 *indata, SceSize inlen)
{
    void *drive;
    s32 ret;
    if (pool == NULL || indata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (inlen < 20)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_BE985DA1(drive, indata[0], indata[1], indata[2], indata[3], indata[4]);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_4608(Umd9660Pool *pool, const s32 *indata, SceSize inlen)
{
    void *drive;
    s32 ret;
    if (pool == NULL || indata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (inlen < 4)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_A684063D(drive, indata[0]);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_467c(Umd9660Pool *pool, SceSize outlen, void *outdata)
{
    void *drive;
    s32 ret;
    if (pool == NULL || outdata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_E779ECEF(drive, outlen, outdata);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_4794(Umd9660Pool *pool, s32 a, s32 b, s32 c)
{
    void *drive;
    s32 ret;
    if (pool == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_F62A8245(drive, a, b, c);
    sceUmdMan_driver_B0A43DA7();
    return ret;
}

static s32 umd9660_sub_457c(Umd9660Pool *pool, s32 *outdata, SceSize outlen)
{
    void *drive, *p;
    s32 ret;
    if (pool == NULL || outdata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (outlen < 4)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    sceUmdMan_driver_0DC8D26D();
    ret = sceUmdMan_driver_7BD87F0C(*(s8 *)(*(void **)drive));
    sceUmdMan_driver_B0A43DA7();
    p = sceUmdMan_driver_47E2B6D8(*(s8 *)(*(void **)drive));
    *outdata = *(s32 *)((u8 *)p + 4);
    return ret;
}

/* Small no-lock devctl helpers (@0x46ec..0x4a5c). */
static s32 umd9660_sub_46ec(Umd9660Pool *pool, s32 *outdata)
{
    if (pool == NULL || outdata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (sceUmdMan_driver_65E2B3E0() != 0)
        return 0;
    outdata[0] = 0;
    outdata[1] = 0;
    outdata[2] = 0;
    return 0;
}

static s32 umd9660_sub_4744(Umd9660Pool *pool, void *indata, void *outdata)
{
    (void)pool; (void)indata; (void)outdata;
    return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
}

static s32 umd9660_sub_49bc(Umd9660Pool *pool, s32 arg)
{
    (void)arg;
    if (pool == NULL || pool->drive == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return 0;
}

static s32 umd9660_sub_4a30(s32 mode)
{
    if ((u32)mode >= 3)
        mode = 0;
    sceUmdMan_driver_806CE160(mode);
    return 0;
}

static s32 umd9660_sub_4a5c(s32 *out)
{
    if (out == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    *out = sceUmdMan_driver_0F648A61();
    return 0;
}

/*
 * sub_3a08 (@0x3a08): issue a drive command with the standard retry loop
 * (command-timer guard, sense read on failure). No-op on a DVD medium.
 */
static s32 umd9660_sub_3a08(Umd9660Pool *pool, s32 op)
{
    void *drive;
    SceUID alarm;
    s32 result;

    if (pool == NULL || op == 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    drive = pool->drive;
    if (sceUmdMan_driver_65E2B3E0() != 0)
        return 0;

    sceUmdMan_driver_0DC8D26D();
    alarm = sceUmdMan_driver_6519F8D1(10000000);
    for (;;) {
        if (sceUmdMan_driver_2CE918B1() == 1) {
            result = (s32)0x80010074;
            break;
        }
        result = sceUmdMan_driver_EEBF3121(drive, op);
        if (result == 0)
            break;
        if (result == (s32)0x80211020) {
            result = (s32)0x80210001;
            break;
        }
        sceUmdMan_driver_2CBE959B(drive, (u8 *)drive + 40, 18);
    }
    sceUmdMan_driver_709E7035(alarm);
    sceUmdMan_driver_B0A43DA7();
    return result;
}

/*
 * sub_37c4 (@0x37c4): build and issue a 12-byte positioning command, retrying
 * and mapping SCSI sense to a UMD error. No-op on a DVD medium.
 */
static s32 umd9660_sub_37c4(Umd9660Pool *pool, const s32 *indata)
{
    void *drive;
    SceUID alarm;
    s32 result, code;
    u8 cmd[12];

    if (pool == NULL || indata == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (sceUmdMan_driver_65E2B3E0() != 0)
        return 0;
    drive = pool->drive;

    *(s32 *)(cmd + 0) = indata[1] + (s32)sceUmdMan_driver_F31D8208();
    *(s32 *)(cmd + 4) = 0;
    *(u16 *)(cmd + 8) = (u16)indata[2];
    cmd[10] = 0;
    cmd[11] = 0;
    if (*(const u8 *)indata != 0)
        cmd[10] = 4;
    if (((const u8 *)indata)[1] != 0)
        cmd[10] |= 1;

    sceUmdMan_driver_0DC8D26D();
    alarm = sceUmdMan_driver_6519F8D1(10000000);
    for (;;) {
        if (sceUmdMan_driver_1F9AFFF4(0) == 0) {
            *(s32 *)((u8 *)drive + 16) = 32;
            *(s32 *)((u8 *)drive + 12) = 16;
            result = (s32)0x80210003;
            break;
        }
        if (sceUmdMan_driver_2CE918B1() == 1) {
            result = (s32)0x80010074;
            break;
        }
        result = sceUmdMan_driver_C615D6C9(drive, cmd);
        if (result == 0)
            break;
        sceUmdMan_driver_2CBE959B(drive, (u8 *)drive + 40, 18);
        code = sceUmdMan_driver_C8D137FA((u8 *)drive + 40);
        result = code;
        if (code == (s32)0x80210001 || code == (s32)0xc0210004 || code == (s32)0xc0210005)
            break;
        if (code == (s32)0x802110a0) {
            *(s32 *)((u8 *)drive + 16) = 32;
            *(s32 *)((u8 *)drive + 12) = 16;
            result = (s32)0x80210003;
            break;
        }
        if (code == (s32)0x802110a1) {
            *(s32 *)((u8 *)drive + 16) = 32;
            *(s32 *)((u8 *)drive + 12) = 32;
            result = (s32)0x80210003;
            break;
        }
    }
    sceUmdMan_driver_709E7035(alarm);
    sceUmdMan_driver_B0A43DA7();
    return result;
}

/*
 * sub_3e78 (@0x3e78): return the current media descriptor. Uses the cached
 * snapshot when one is available, else reads the media-type byte on a DVD.
 */
static s32 umd9660_sub_3e78(s32 *out)
{
    s32 r;

    sceUmdMan_driver_0DC8D26D();
    if (sceUmdMan_driver_3A05AC3C() != 0) {
        r = sceUmdMan_driver_B8DC7B48(out);
        sceUmdMan_driver_B0A43DA7();
        return r;
    }
    if (sceUmdMan_driver_65E2B3E0() == 0) {
        sceUmdMan_driver_B0A43DA7();
        return -1;
    }
    r = umd9660_sub_61ac();
    out[1] = r;
    out[2] = (r != 0) ? 15 : -1;
    sceUmdMan_driver_B0A43DA7();
    return 0;
}

/*
 * sub_35a4 (@0x35a4): parse a "umdN:" device string and return the hex unit
 * number N. Leading whitespace is skipped via look_ctype_table (_S = 0x08).
 */
static s32 umd9660_sub_35a4(const char *str)
{
    const char *s = str;
    const char *colon;
    char buf[16];
    s32 len;

    if (str == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    if ((s8)str[0] > 0) {
        s32 i = 0;
        const char *p = str;
        for (;;) {
            i++;
            if ((look_ctype_table((s8)*p) & 0x08) == 0)
                break;
            p = str + i;
            s++;
            if (i >= (s8)str[i])
                break;
        }
    }

    if (strncmp(s, "umd", 3) != 0)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    colon = strchr(s, ':');
    if (colon == NULL)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    len = (s32)(colon - s) - 3;
    memcpy(buf, s + 3, (u32)len);
    buf[len] = '\0';
    return strtol(buf, NULL, 16);
}

/*
 * sub_58f0 (@0x58f0): read the dual-layer disc structure. Issues a short
 * READ DVD STRUCTURE to learn the response length, then the full read,
 * retrying each on a sense condition.
 */
static s32 umd9660_sub_58f0(void *drive, u8 *respBuf, u8 *cmdBuf)
{
    if (drive == NULL || cmdBuf == NULL || respBuf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    cmdBuf[0] = 8;
    cmdBuf[1] = 26;
    *(u16 *)(cmdBuf + 4) = 8;
    while (sceUmdMan_driver_EB0841CE(drive, cmdBuf, respBuf) != 0)
        sceUmdMan_driver_2CBE959B(drive, (u8 *)drive + 40, 18);

    cmdBuf[0] = 8;
    cmdBuf[1] = 90;
    *(u16 *)(cmdBuf + 4) = (u16)(((respBuf[0] << 8) | respBuf[1]) + 4);
    while (sceUmdMan_driver_EB0841CE(drive, cmdBuf, respBuf) != 0)
        sceUmdMan_driver_2CBE959B(drive, (u8 *)drive + 40, 18);

    return 0;
}

/* sub_4ca0 (@0x4ca0): mount the dual-layer structure when the medium calls for it. */
static s32 umd9660_sub_4ca0(void *drive)
{
    s32 kind = *(s32 *)((u8 *)(*(void **)drive) + 8);
    u8 cmdBuf[16], respBuf[16];

    if (kind == 176)
        return 0;
    if (kind != 192)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return umd9660_sub_58f0(drive, respBuf, cmdBuf);
}

/*
 * sub_3f88 (@0x3f88): poll the drive for readiness, then classify the medium
 * from the SCSI sense into the four-word descriptor at out[0..3].
 */
static s32 umd9660_sub_3f88(Umd9660Pool *pool, s32 *out)
{
    void *drive;
    SceUID alarm;
    s32 code, cls;

    if (pool == NULL || out == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    sceUmdMan_driver_0DC8D26D();
    drive = pool->drive;
    alarm = sceUmdMan_driver_6519F8D1(10000000);
    for (;;) {
        u8 sense[20];
        if (sceUmdMan_driver_2CE918B1() == 1)
            break;
        sceUmdMan_driver_D372D6F3(drive);
        if (sceUmdMan_driver_2CBE959B(drive, sense, 18) == 0)
            break;
    }
    sceUmdMan_driver_709E7035(alarm);

    code = sceUmdMan_driver_C8D137FA((u8 *)drive + 40);
    cls = (code == (s32)0x80210001) ? 1
        : (code == (s32)0x802110a0) ? 2
        : (code == (s32)0x802110a1) ? 3
        : (code == (s32)0xc0210005) ? 4 : 10;

    out[0] = 1;
    out[1] = 1;
    out[2] = 1;
    out[3] = 1;
    switch (cls) {
    case 2:
        out[0] = 1; out[1] = 1; out[2] = 1; out[3] = 1;
        break;
    case 3:
        out[0] = 2; out[1] = 1; out[2] = 1; out[3] = 0;
        break;
    case 1:
    case 4:
        out[0] = (cls == 1) ? 1 : 128;
        out[1] = 1;
        if (sceUmdMan_driver_65E2B3E0() != 0) {
            out[2] = 0;
            out[3] = 0;
        } else {
            out[2] = (*(s32 *)((u8 *)drive + 16) != 16) ? 1 : 0;
            out[3] = (*(s32 *)((u8 *)drive + 12) == 16) ? 1 : 0;
        }
        break;
    default:
        out[0] = 0;
        out[1] = 0;
        if (sceUmdMan_driver_65E2B3E0() != 0) {
            out[2] = 0;
            out[3] = 0;
        } else {
            out[2] = (*(s32 *)((u8 *)drive + 16) != 16) ? 1 : 0;
            out[3] = (*(s32 *)((u8 *)drive + 12) == 16) ? 1 : 0;
        }
        break;
    }

    sceUmdMan_driver_B0A43DA7();
    return 0;
}

/* sub_3f04 (@0x3f04): determine the medium type (16 or 32) and cache it. */
static s32 umd9660_sub_3f04(Umd9660Pool *pool)
{
    void *drive = pool->drive;
    s32 kind;

    if (sceUmdMan_driver_65E2B3E0() != 0) {
        s32 buf[4];
        umd9660_sub_3f88(pool, buf);
        kind = (buf[2] != 0) ? 32 : 16;
    } else {
        kind = (sceUmdMan_driver_1F9AFFF4(0) != 0) ? 16 : 32;
    }
    *(s32 *)((u8 *)drive + 16) = kind;
    return kind;
}

/*
 * sub_1a94 (@0x1a94): mount the medium in a unit. Probes for a disc, attaches
 * a fresh drive context, classifies the medium, primes the DVD descriptor and
 * mounts the dual-layer structure, then bumps the per-unit mount counter.
 */
static s32 umd9660_sub_1a94(void *indata, SceSize inlen, int *unitPtr, s32 mode)
{
    Umd9660Ctx *mgr;
    Umd9660Pool *pool;
    void *drive;
    s32 r;

    (void)inlen;
    (void)mode;

    mgr = umd9660GetCtx();
    if ((u32)*unitPtr >= 2)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    r = sceUmdMan_driver_CB794884(indata ? *(s32 *)indata : 2);
    if (r != 0) {
        if (r == (s32)0x802110a0 || r == (s32)0x802110a1)
            return (s32)0x80210003;
        return r;
    }

    pool = umd9660GetPool(*unitPtr);
    drive = sceUmdMan_driver_47E2B6D8(0);
    if (drive == NULL)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    pool->drive = drive;

    if (sceUmdMan_driver_65E2B3E0() != 0) {
        s32 cmd[4];
        r = umd9660_sub_3f04(pool);
        mgr->discType = (r == 16) ? 0 : 1;
        cmd[0] = *(u8 *)(*(void **)drive);
        cmd[1] = 1;
        cmd[2] = 3;
        cmd[3] = 0;
        sceUmdMan_driver_BEEE1B85(drive, 239, cmd, 16, 0, 0);
        cmd[1] = 8;
        sceUmdMan_driver_BEEE1B85(drive, 239, cmd, 16, 0, 0);
    } else {
        r = umd9660_sub_3f04(pool);
        mgr->discType = (r == 16) ? 0 : 1;
    }

    *(s32 *)((u8 *)drive + 40) = 0;
    *(s32 *)((u8 *)drive + 44) = 0;
    *(s32 *)((u8 *)drive + 48) = 0;
    *(s32 *)((u8 *)drive + 52) = 0;
    *(s32 *)((u8 *)drive + 56) = 0;
    *(s32 *)((u8 *)drive + 60) = 0;

    r = umd9660_sub_4ca0(drive);
    if (r != 0)
        return r;
    pool->drive = drive;
    pool->unk38 = pool->unk38 + 1;
    return 0;
}

/*
 * sub_0f10 (@0x0f10): secondary devctl dispatch for commands df_devctl's own
 * switch does not handle. iob and cmd are revalidated here (cmd may be any
 * non-negative value). Unknown commands return SCE_ERROR_ERRNO_NOT_SUPPORTED.
 */
static s32 umd9660_sub_0f10(SceIoIob *iob, char *dev, s32 cmd, void *indata,
                            SceSize inlen, void *outdata, SceSize outlen)
{
    Umd9660Pool *pool;
    s32 ret = SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    (void)dev;

    if (iob == NULL || cmd < 0)
        return ret;
    pool = umd9660GetPool(iob->i_unit);

    switch ((u32)cmd) {
    case 0x1E000D5:
        ret = umd9660_sub_485c(pool);
        break;
    case 0x1E080A8:
        ret = umd9660_sub_1a94(indata, inlen, &iob->i_unit, 4);
        break;
    case 0x1E080D4:
        ret = umd9660_sub_4808(pool);
        break;
    case 0x1E080D7:
        ret = umd9660_sub_4904(pool);
        break;
    case 0x1E080D8:
        ret = umd9660_sub_48b0(pool);
        break;
    case 0x1E18021:
        ret = umd9660_sub_4608(pool, (const s32 *)indata, inlen);
        break;
    case 0x1E18024:
        ret = umd9660_sub_368c(pool, (const s32 *)indata, inlen);
        break;
    case 0x1E18030:
        ret = umd9660_sub_4958(pool, indata);
        break;
    case 0x1E18033:
        if (inlen >= 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4a30(*(s32 *)indata);
        break;
    case 0x1E180C1:
        ret = umd9660_sub_37c4(pool, (const s32 *)indata);
        break;
    case 0x1E180D0:
        ret = umd9660_sub_3a08(pool, *(s32 *)outdata);
        break;
    case 0x1E180D3:
        ret = umd9660_sub_3cac(pool, (Umd9660RecoverCmd *)indata);
        break;
    case 0x1E180D6:
        ret = umd9660_sub_4794(pool, *(s32 *)((u8 *)indata + 12),
                               *(s32 *)((u8 *)indata + 16), *(s32 *)((u8 *)indata + 20));
        break;
    case 0x1E280A9:
        *(s32 *)outdata = 2048;
        return 0;
    case 0x1E280D1:
        ret = umd9660_sub_46ec(pool, (s32 *)outdata);
        break;
    case 0x1E280D2:
        ret = umd9660_sub_4744(pool, indata, outdata);
        break;
    case 0x1E280D9:
        return 0;
    case 0x1E280DA:
        if (outdata == NULL || outlen < 16)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_3e78((s32 *)outdata);
        break;
    case 0x1E38031:
        ret = umd9660_sub_49bc(pool, *(s32 *)indata);
        break;
    case 0x1E38032:
        if (outdata == NULL || outlen >= 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4a5c((s32 *)outdata);
        break;
    case 0x1E38034: {
        s32 r = umd9660_sub_35a4((const char *)indata);
        if (r < 0)
            return r;
        *(s32 *)outdata = r;
        return 0;
    }
    case 0x1F00003:
        ret = umd9660_sub_1a94(indata, inlen, &iob->i_unit, 4);
        break;
    case 0x1F000A6: {
        s32 b = 32;
        ret = umd9660_sub_4608(pool, &b, 4);
        break;
    }
    case 0x1F100A3:
        ret = umd9660_sub_3b08(pool, (u32)*(s32 *)indata);
        break;
    case 0x1F20001:
        if (outdata == NULL || outlen < 8)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660GetUmdInfoCb((SceUmdDiscInfo *)outdata);
        break;
    case 0x1F20002:
        *(s32 *)outdata = umd9660_sub_39b8();
        return 0;
    case 0x1F20003:
        sceUmd9660SetPFI();
        *(s32 *)outdata = pool->unk58;
        return 0;
    case 0x1F20014:
        if (outdata == NULL || outlen == 0)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_467c(pool, outlen, outdata);
        break;
    case 0x1F200A0:
        ret = umd9660_sub_457c(pool, (s32 *)outdata, outlen);
        break;
    case 0x208810:
    case 0x208811:
        return 0;
    default:
        /* includes 0x1E28013 */
        ret = SCE_ERROR_ERRNO_NOT_SUPPORTED;
        break;
    }
    return ret;
}

/*
 * df_devctl secondary half (@0x9d0): command dispatch. The entry validation
 * (iob, unit range, cmd > 0) is done by umd9660DrvDevctl; this static is its
 * single caller and GCC folds the two back into the one retail function.
 * Per-case argument validation returns the error code raw; every dispatched
 * result is normalized through sceUmd_040A7090.
 */
static int umd9660DevctlInternal(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen,
                                 void *outdata, SceSize outlen)
{
    Umd9660Pool *pool;
    s32 ret;

    switch ((u32)cmd) {
    case 0x1E380C0: {
        Umd9660ReadReq req;
        if (umd9660IsCacheReady() && sceKernelIsUserModeThread() &&
            sceKernelGetCompiledSdkVersion() > 0x03000000) {
            sceKernelDelayThread(10000);
            return (s32)0x80210001;
        }
        /* Only the fields the stack handler reads are set; retail additionally
         * dead-stores the other frame words (accepted divergence). */
        req.iob = iob;
        req.bytes = (s32)outlen;
        req.cmd = (Umd9660ReadCmd *)indata;
        req.buf = outdata;
        ret = sceKernelExtendKernelStack(0x1000, umd9660ReadStackHandler, &req);
        break;
    }
    case 0x1F100A4:
        if (indata == NULL || inlen < 16)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4360((const s32 *)indata, 1, NULL);
        break;
    case 0x1F300A5:
        if (indata == NULL || inlen < 16)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        if (outdata == NULL || outlen < 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4360((const s32 *)indata, 2, (s32 *)outdata);
        break;
    case 0x1F100A6:
        if (indata == NULL || inlen < 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4afc(*(s32 *)indata);
        break;
    case 0x1F300A7:
        if (indata == NULL || inlen < 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        {
            s32 out;
            s32 r = umd9660_sub_4430(*(s32 *)indata, &out);
            ret = (r < 0) ? r : out;
        }
        break;
    case 0x1F100A8:
        if (indata == NULL || inlen < 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4b74(*(s32 *)indata);
        break;
    case 0x1F100A9:
        if (indata == NULL || inlen < 4)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        ret = umd9660_sub_4b38(*(s32 *)indata);
        break;
    case 0x1E38012:
        if (outdata == NULL || outlen < 40)
            return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
        pool = umd9660GetPool(iob->i_unit);
        sceUmd9660SetPFI();
        memcpy(outdata, &pool->unk3c, 40);
        ret = 0;
        break;
    case 0x1F200A1:
        if (umd9660CheckUserPtr(outdata))
            return (s32)0x80210001;
        pool = umd9660GetPool(iob->i_unit);
        ret = sceUmd9660ReadPvd(pool, outdata, (Umd9660ReadCmd *)indata);
        break;
    case 0x1E28035:
        pool = umd9660GetPool(iob->i_unit);
        *(void **)outdata = (u8 *)pool->drive + 68;
        ret = 0;
        break;
    case 0x1F200A2:
        if (umd9660CheckUserPtr(outdata))
            return (s32)0x80210001;
        pool = umd9660GetPool(iob->i_unit);
        ret = sceUmd9660ReadPathTable(pool, outdata, (s32)outlen, (Umd9660ReadCmd *)indata);
        break;
    default:
        ret = umd9660_sub_0f10(iob, dev, cmd, indata, inlen, outdata, outlen);
        break;
    }
    return sceUmd_040A7090(ret);
}

/* ========================================================================= */
/* IoFileMgr driver callbacks                                                */
/* ========================================================================= */

/* df_init @0x0ee8: thin wrapper over the exported init worker. */
static int umd9660DrvInit(SceIoDeviceEntry *entry)
{
    if (entry == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return sceUmd9660Init(entry);
}

/* df_exit @0x0394. */
static int umd9660DrvExit(SceIoDeviceEntry *entry)
{
    s32 ret = 0;

    if (entry == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    if (sceUmdMan_driver_65E2B3E0() != 0) {
        umd9660_sub_4778();
        ret = umd9660_sub_59ec();
        if (ret != 0)
            return ret;
    }
    sceUmdManUnRegisterInsertEjectUMDCallBack(16);
    sceUmd9660Term();
    return 0;
}

/* df_open @0x03fc. */
static int umd9660DrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode)
{
    Umd9660Pool *unit;
    s32 ret;

    (void)mode;
    if (iob == NULL || path == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (iob->i_unit >= UMD9660_MAX_FILES)
        return SCE_ERROR_ERRNO_INVALID_UNIT_NUM;
    unit = umd9660GetPool(iob->i_unit);     /* NULL unless unit is 0 or 1 */
    if (unit == NULL)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    ret = umd9660CheckOpenFlags(flags);
    if (ret != 0)
        return ret;
    return umd9660OpenFile(iob, path, flags, unit);
}

/* df_close @0x00e0. */
static int umd9660DrvClose(SceIoIob *iob)
{
    Umd9660File *handle;
    s32 ret;

    if (iob == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    handle = iob->i_private;
    if (handle == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (handle->state != UMD9660_FILE_OPEN)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    ret = sceKernelWaitSema(handle->sema, 1, NULL);
    if (ret < 0)
        return ret;
    ret = umd9660CloseFile(iob);
    if (ret == 0)
        iob->i_private = NULL;
    sceKernelSignalSema(handle->sema, 1);
    return ret;
}

/* df_read @0x0190. */
static SceSSize umd9660DrvRead(SceIoIob *iob, void *outdata, SceSize size)
{
    Umd9660File *handle;

    if (iob == NULL)
        return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
    if (iob->i_private == NULL)
        return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
    if (outdata == NULL || size == 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (umd9660GetPool(0) == NULL)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;

    handle = iob->i_private;
    if (handle->state != UMD9660_FILE_OPEN)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    if (umd9660CheckUserPtr(outdata) != 0)
        return SCE_UMD_ERROR_NOT_DEVICE_READY;

    /* The semaphore lock, length clamp and completion mapping live in the body. */
    return umd9660ReadFile(iob, handle, outdata, size);
}

/* df_ioctl @0x0608. */
static int umd9660DrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    Umd9660File *handle;

    if (iob == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    handle = iob->i_private;
    if (handle == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (handle->state != UMD9660_FILE_OPEN)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    return umd9660IoctlInternal(iob, cmd, indata, inlen, outdata, outlen);
}

/* df_devctl @0x0968. */
static int umd9660DrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    if (iob == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (iob->i_unit < 0 || iob->i_unit >= 3 || cmd < 1)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return umd9660DevctlInternal(iob, dev, cmd, indata, inlen, outdata, outlen);
}

/* ========================================================================= */
/* Exported driver API (sceUmd9660_driver_*, Sony-unnamed NIDs)              */
/* ========================================================================= */

/*
 * Export 12A69916 (@0x44f4): validated entry point to the raw sector read.
 * Rejects a NULL unit, buffer or command block, then reads with the byte count
 * taken from the command block itself (cmd->bytes at +0x10).
 */
s32 sceUmd9660ReadPvd(Umd9660Pool *unit, void *buf, Umd9660ReadCmd *cmd)
{
    if (unit == NULL || buf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (cmd == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return umd9660ReadSectors(unit, buf, cmd->bytes, cmd);
}

/*
 * Export 393951B3 (@0x4538): validated entry point to the raw sector read with
 * an explicit byte count. Rejects a NULL unit, buffer or command block.
 */
s32 sceUmd9660ReadPathTable(Umd9660Pool *unit, void *buf, s32 bytes, Umd9660ReadCmd *cmd)
{
    if (unit == NULL || buf == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (cmd == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return umd9660ReadSectors(unit, buf, bytes, cmd);
}

/*
 * Export 3CC9CE54 (@0x4aec): mark the UMD cache driver as present by writing the
 * 0x5678 sentinel into the cache-driver state word, and return that sentinel.
 */
s32 sceUmd9660_driver_3CC9CE54(void)
{
    g_umd9660.discChangeFlag = UMD9660_DISC_CHANGED;
    return UMD9660_DISC_CHANGED;
}
static s32 umd9660_sub_61ac(void) { return g_umd9660.unk1420; }
static u8  umd9660_sub_61c4(void) { return g_umd9660.unk1418; }
static u8  umd9660_sub_61d0(void) { return g_umd9660.unk141A; }
static u8  umd9660_sub_61dc(void) { return g_umd9660.unk1419; }
static u8  umd9660_sub_61e8(void) { return g_umd9660.unk141B; }

/*
 * Export 7C89B826 (@0x19a0): copy the current disc-layout fields into both
 * secondary pool entries. When a disc is present (sceUmdMan 65E2B3E0 != 0) the
 * values come from the manager's own disc-layout globals; otherwise they are
 * read straight out of the live drive context returned by sceUmdMan D1478023.
 */
s32 sceUmd9660SetPFI(void)
{
    u8 f3c, f3d, f3e, f3f;
    s32 f44, f48, f58;
    s32 i;
    Umd9660Pool *pool;

    if (sceUmdMan_driver_65E2B3E0() != 0) {
        f3c = umd9660_sub_61c4();
        f3e = umd9660_sub_61d0();
        f3d = umd9660_sub_61dc();
        f44 = umd9660_sub_61ac();
        f48 = sceUmd9660_driver_40FF9B68();
        f58 = sceUmd9660_driver_7EB57F56();
        f3f = umd9660_sub_61e8();
    } else {
        u8 *ctx = (u8 *)sceUmdMan_driver_D1478023();
        f3c = ctx[100];
        f3e = ctx[102];
        f3d = ctx[101];
        f3f = ctx[103];
        f44 = *(s32 *)(ctx + 108);
        f48 = *(s32 *)(ctx + 116);
        f58 = *(s32 *)(ctx + 112);
    }
    for (i = 0; i < 2; i++) {
        pool = umd9660GetPool(i);
        pool->unk58 = f58;
        pool->unk3c = f3c;
        pool->unk3e = f3e;
        pool->unk3f = f3f;
        pool->unk3d = f3d;
        pool->unk44 = f44;
        pool->unk48 = f48;
    }
    return 0;
}
/*
 * sub_34f0 (export 9565BF47): validate a "umd" device-name string. Rejects a
 * NULL pointer and names of 32 bytes or more, skips any leading whitespace-class
 * characters (look_ctype_table bit 0x8), then requires the remaining text to
 * begin with "umd". Returns 1 on a match, or an errno-style error otherwise.
 */
s32 sceUmd9660InvalidateDeviceName(const char *name)
{
    const char *p = name;
    s32 i = 0;

    if (name == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    if (strlen(name) >= 32)
        return SCE_ERROR_ERRNO_NAME_TOO_LONG;
    if (name[0] != '\0') {
        do {
            if ((look_ctype_table(*p) & 0x8) == 0)
                break;
            i++;
            p++;
        } while (name[i] != '\0');
    }
    if (strncmp("umd", p, 3) == 0)
        return 1;
    return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
}
/*
 * Export FE3A8B67 (@0x4ae0): clear the cache-driver state word. The retail
 * function leaves no defined return value, so this is void.
 */
void sceUmd9660_driver_FE3A8B67(void)
{
    g_umd9660.discChangeFlag = 0;
}

/*
 * Export 44FD6377 (@0x419c): probe for the UMD cache driver. The cache-driver
 * state word starts at the sentinel UMD9660_CACHE_UNPROBED (15, from the .data
 * image); on the first call it is resolved by searching for the
 * "sceUmdCache_driver" module and latched to 0x5678 (present) or 0 (absent).
 * Later calls just report the latched state.
 * Returns 1 when the cache driver is present, 0 otherwise. The device-name
 * argument is accepted for call-site compatibility but unused.
 */
s32 sceUmd9660_driver_44FD6377(const char *dev)
{
    s32 state = g_umd9660.discChangeFlag;

    (void)dev;
    if (state != UMD9660_CACHE_UNPROBED)
        return (state == UMD9660_DISC_CHANGED) ? 1 : 0;
    if (sceKernelSearchModuleByName("sceUmdCache_driver") > 0) {
        g_umd9660.discChangeFlag = UMD9660_DISC_CHANGED;
        return 1;
    }
    g_umd9660.discChangeFlag = 0;
    return 0;
}
/*
 * Export 65B9585C (@0x17b4): one-time module initialiser, invoked from df_init.
 * Creates the private file heap, sets up the two drive-pool entries (each bound
 * to a UMD drive context), and prepares the eight open-file handles, giving each
 * its own access semaphore. On a semaphore-creation failure the first two
 * handle semaphores are torn down and the heap released before the error is
 * returned (matching the retail cleanup, which deletes a fixed two entries).
 */
s32 sceUmd9660Init(SceIoDeviceEntry *entry)
{
    s32 i;
    SceUID heap;

    (void)entry;

    heap = sceKernelCreateHeap(1, 4096, 1, "SceUmd9660Heap");
    if (heap < 0)
        return heap;
    g_umd9660.ctx.heapId = heap;

    for (i = 0; i < 2; i++) {
        Umd9660Pool *pool = &g_umd9660.pool[i];
        pool->drive = sceUmdMan_driver_47E2B6D8(0);
        pool->unk34 = 0;
        pool->unk38 = 0;
        pool->unk28 = 1;
        pool->unk24 = -1;
        pool->unk2c = 0;
        pool->unk30 = 0;
        snprintf(pool->name, 32, "umd%01x:", i);
    }

    for (i = 0; i < UMD9660_MAX_FILES; i++) {
        Umd9660File *file = &g_umd9660.files[i];
        SceUID sema;

        file->pos = 0;
        file->unit = &g_umd9660.pool[0];
        file->state = 1;
        file->iob = NULL;
        file->unk50 = 0;
        file->maxLba = 0;
        file->unk58 = 0;
        file->flags = 0;
        memset(file->name, 0, 32);
        memset(file->name2, 0, 32);

        sema = sceKernelCreateSema("SceUmd9660DeviceFile", 1, 1, 1, NULL);
        if (sema < 0) {
            s32 j;
            for (j = 0; j <= 1; j++) {
                if (g_umd9660.files[j].sema >= 0)
                    sceKernelDeleteSema(g_umd9660.files[j].sema);
            }
            sceKernelDeleteHeap(g_umd9660.ctx.heapId);
            return sema;
        }
        file->sema = sema;
    }

    return 0;
}
/*
 * sub_1d10: scan the open-handle table for entries still in use. An entry
 * counts as in use when it still owns an iob or a drive-pool unit. For every
 * such entry the zero-based slot index is appended to outIndices, outCount is
 * updated with the running total, and the function remembers that at least one
 * handle was open (0x80010016). Returns 0 when the table is clean.
 */
static s32 umd9660_sub_1d10(s32 *outIndices, s32 *outCount)
{
    Umd9660File *entry = &g_umd9660.files[0];
    s32 count = g_umd9660.ctx.unk10;
    s32 found = 0;
    s32 ret = 0;
    s32 i;

    for (i = 0; i < count; i++, entry++) {
        if (entry->iob != NULL || entry->unit != NULL) {
            found++;
            *outIndices++ = i;
            *outCount = found;
            ret = (s32)0x80010016;
        }
    }
    return ret;
}

/*
 * sub_1c88: with interrupts disabled, enumerate the still-open handles and
 * force each of them back to the free state. Returns 0x80010016 when any
 * handle was open (so the caller can refuse to tear the driver down), 0 when
 * the table was already clean. Retail passes the enumerator result - not the
 * saved interrupt level - to sceKernelCpuResumeIntr; reproduced verbatim.
 */
static s32 umd9660_sub_1c88(void)
{
    s32 indices[UMD9660_MAX_FILES];
    s32 count = 0;
    s32 ret;
    s32 k;

    sceKernelCpuSuspendIntr();
    ret = umd9660_sub_1d10(indices, &count);
    if (ret != 0 && count > 0) {
        for (k = 0; k < count; k++) {
            Umd9660File *file = &g_umd9660.files[indices[k]];
            file->unit = NULL;
            file->state = 1;
            file->iob = NULL;
        }
    }
    sceKernelCpuResumeIntr(ret);
    return ret;
}

/*
 * sub_3728 (export 3821FA94): tear the driver's file layer down - the inverse
 * of the initialiser 65B9585C. Refuse while any handle is still open; then
 * delete the eight per-handle semaphores, clear the two drive pools' transient
 * state, delete the file heap and reset the open-handle count.
 */
s32 sceUmd9660Term(void)                                            /* @0x3728 */
{
    s32 ret;
    s32 i;

    ret = umd9660_sub_1c88();
    if (ret != 0)
        return ret;

    for (i = 0; i < UMD9660_MAX_FILES; i++)
        sceKernelDeleteSema(g_umd9660.files[i].sema);

    for (i = 0; i < 2; i++) {
        g_umd9660.pool[i].unk2c = 0;
        g_umd9660.pool[i].unk30 = 0;
        g_umd9660.pool[i].unk34 = 0;
    }

    sceKernelDeleteHeap(g_umd9660.ctx.heapId);
    g_umd9660.ctx.unk10 = 0;
    return 0;
}

/* The following exports are simple accessors to the disc-layout fields of the
   manager, populated while mounting the UMD. Names are the raw Sony NIDs as
   they are not documented; behaviour is reversed from 6.60. */
s32 sceUmd9660_driver_7EB57F56(void) { return g_umd9660.unk1424; }
s32 sceUmd9660_driver_40FF9B68(void) { return g_umd9660.unk1428; }
s32 sceUmd9660_driver_887C3193(void) { return g_umd9660.unk1434; }
s32 sceUmd9660_driver_C0933C16(void) { return g_umd9660.unk1438; }
s32 sceUmd9660_driver_56D806DD(void) { return g_umd9660.unk143C; }

/* ========================================================================= */
/* Module entry points                                                       */
/* ========================================================================= */

/* module_start @0x0de4 (syslib D632ACDB). */
s32 umd9660Init(SceSize argSize, const void *argBlock)
{
    (void)argSize; (void)argBlock;

    umd9660GetCtx()->unk10 = 8;

    if (sceIoAddDrv(&g_umd9660Drv) < 0)
        return SCE_KERNEL_NO_RESIDENT;

    if (sceUmdManRegisterInsertEjectUMDCallBack(16, (void *)umd9660InsertEjectCb,
                                                umd9660GetPool(0)) < 0) {
        sceIoDelDrv("umd");
        return SCE_KERNEL_NO_RESIDENT;
    }

    if (sceUmd9660_driver_44FD6377("umd") != 0) {
        if (umd9660_sub_4bb0() < 0) {
            sceIoDelDrv("umd");
            return SCE_KERNEL_NO_RESIDENT;
        }
    }

    umd9660_sub_4204();

    if (sceUmdMan_driver_65E2B3E0() != 0) {
        umd9660_sub_4d98();
        umd9660_sub_4750();
        umd9660_sub_6c2c();
    }

    g_umd9660.partInfo.size = sizeof(SceSysmemPartitionInfo);
    sceKernelQueryMemoryPartitionInfo(SCE_KERNEL_VSHELL_PARTITION, &g_umd9660.partInfo);
    g_umd9660.partInfo.startAddr &= ~(7u << 29);

    return SCE_KERNEL_RESIDENT;
}

/* module_reboot_before @0x49e0: tear down the per-file semaphores. */
s32 umd9660RebootBefore(void *arg0, s32 arg1, s32 arg2, s32 arg3)
{
    s32 i;

    (void)arg0; (void)arg1; (void)arg2; (void)arg3;

    for (i = 0; i < UMD9660_MAX_FILES; i++)
        sceKernelDeleteSema(g_umd9660.files[i].sema);

    return 0;
}
