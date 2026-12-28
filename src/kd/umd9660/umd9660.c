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
 * Reverse engineered from the retail 6.60 module; reconstruction in progress.
 * Field offsets and call order are kept byte-accurate against the 6.60 layout;
 * functions not yet reversed are marked as such and will be filled in by
 * cluster (see NOTES-umd9660.md: C1 lifecycle done here; C2..C6 pending).
 */

#include <common_imp.h>
#include <interruptman.h>
#include <iofilemgr_kernel.h>
#include <mediaman_kernel.h>
#include <sysmem_kernel.h>
#include <sysmem_sysclib.h>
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

/* Maximum number of files that can be open at once on the "umd" device. */
#define UMD9660_MAX_FILES 8

/**
 * Per-open-file descriptor (manager.files[]).
 *
 * 0x68 bytes (stride confirmed from the module_reboot_before array walk).
 * Only the fields used so far are named; see NOTES-umd9660.md.
 */
typedef struct {
    u8 unk00[0x48];
    SceUID sema;            /* 0x48: access semaphore, deleted in module_reboot_before */
    u8 unk4C[0x1C];         /* 0x4C: state (0x80 == open) + handle fields (RE in progress) */
} Umd9660File;              /* 0x68 */

/** Element of the secondary 2-entry pool at manager+0x1c40 (0x68 each). */
typedef struct {
    u8 unk00[0x68];
} Umd9660Pool;              /* 0x68 */

/** Sub-context returned by the +0x28 accessor (field +0x10 initialised to 8). */
typedef struct {
    u8 unk00[0x10];
    s32 unk10;              /* +0x10 (manager +0x38): set to 8 in module_start */
    u8 unk14[0x04];
} Umd9660Ctx;               /* 0x18 */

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
    u8 unk0000[0x10];                       /* 0x0000 */
    SceSysmemPartitionInfo partInfo;        /* 0x0010: user-memory bounds (queried in start) */
    u8 unk0020[0x08];                       /* 0x0020 */
    Umd9660Ctx ctx;                         /* 0x0028 */
    Umd9660File files[UMD9660_MAX_FILES];   /* 0x0040 .. 0x0380 */
    u8 unk0380[0x1424 - 0x380];             /* 0x0380 */
    /* Disc-layout fields, populated while mounting the UMD (dual-layer aware). */
    s32 unk1424;                            /* 0x1424 (export 7EB57F56) */
    s32 unk1428;                            /* 0x1428 (export 40FF9B68) */
    u8 unk142C[0x1434 - 0x142C];            /* 0x142C */
    s32 unk1434;                            /* 0x1434 (export 887C3193) */
    s32 unk1438;                            /* 0x1438 (export C0933C16) */
    s32 unk143C;                            /* 0x143C (export 56D806DD) */
    u8 unk1440[0x1c40 - 0x1440];            /* 0x1440 */
    Umd9660Pool pool[2];                    /* 0x1c40 .. 0x1d10 */
    u8 unk1d10[0x1d14 - 0x1d10];            /* 0x1d10 .. 0x1d14 */
} Umd9660Mgr;

static Umd9660Mgr g_umd9660;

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
static s32 umd9660InsertEjectCb(void);                /* retail callback @0x14c8 */

/*
 * Workers reached from the lifecycle path but belonging to later clusters
 * (ISO9660 mount / sector IO). Declared here and stubbed below; they are
 * replaced with their reversed bodies in clusters C3..C5.
 */
static s32 umd9660_sub_4204(void);
static s32 umd9660_sub_4750(void);
static s32 umd9660_sub_4778(void);
static s32 umd9660_sub_4bb0(void);
static s32 umd9660_sub_4d98(void);
static s32 umd9660_sub_59ec(void);
static s32 umd9660_sub_6c2c(void);

/* Exported API used by the lifecycle (defined further below). */
s32 sceUmd9660_driver_44FD6377(const char *dev);
s32 sceUmd9660_driver_65B9585C(SceIoDeviceEntry *entry);
s32 sceUmd9660_driver_3821FA94(void);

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

/* ------------------------------------------------------------------------- */
/* TODO: reverse (clusters C2..C5). Placeholder bodies keep the lifecycle     */
/* call order intact while the ISO9660/sector-IO code is reconstructed.       */
/* ------------------------------------------------------------------------- */
static s32 umd9660InsertEjectCb(void) { return 0; }
static s32 umd9660_sub_4204(void) { return 0; }
static s32 umd9660_sub_4750(void) { return 0; }
static s32 umd9660_sub_4778(void) { return 0; }
static s32 umd9660_sub_4bb0(void) { return 0; }
static s32 umd9660_sub_4d98(void) { return 0; }
static s32 umd9660_sub_59ec(void) { return 0; }
static s32 umd9660_sub_6c2c(void) { return 0; }

/* ========================================================================= */
/* IoFileMgr driver callbacks                                                */
/* ========================================================================= */

/* df_init @0x0ee8: thin wrapper over the exported init worker. */
static int umd9660DrvInit(SceIoDeviceEntry *entry)
{
    if (entry == NULL)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;
    return sceUmd9660_driver_65B9585C(entry);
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
    sceUmd9660_driver_3821FA94();
    return 0;
}

static int umd9660DrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode)
{
    (void)iob; (void)path; (void)flags; (void)mode;
    return 0;   /* TODO: reverse (cluster C2) */
}

static int umd9660DrvClose(SceIoIob *iob)
{
    (void)iob;
    return 0;   /* TODO: reverse (cluster C2) */
}

static SceSSize umd9660DrvRead(SceIoIob *iob, void *outdata, SceSize size)
{
    (void)iob; (void)outdata; (void)size;
    return 0;   /* TODO: reverse (cluster C2) */
}

static int umd9660DrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    (void)iob; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen;
    return 0;   /* TODO: reverse (cluster C2) */
}

static int umd9660DrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    (void)iob; (void)dev; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen;
    return 0;   /* TODO: reverse (cluster C2) */
}

/* ========================================================================= */
/* Exported driver API (sceUmd9660_driver_*, Sony-unnamed NIDs)              */
/* ========================================================================= */

/* TODO: reverse (clusters C2..C6). */
s32 sceUmd9660_driver_12A69916(void) { return 0; }
s32 sceUmd9660_driver_393951B3(void) { return 0; }
s32 sceUmd9660_driver_3CC9CE54(void) { return 0; }
s32 sceUmd9660_driver_7C89B826(void) { return 0; }
s32 sceUmd9660_driver_9565BF47(void) { return 0; }
s32 sceUmd9660_driver_FE3A8B67(void) { return 0; }

s32 sceUmd9660_driver_44FD6377(const char *dev) { (void)dev; return 0; }        /* @0x419c */
s32 sceUmd9660_driver_65B9585C(SceIoDeviceEntry *entry) { (void)entry; return 0; } /* @0x17b4 */
s32 sceUmd9660_driver_3821FA94(void) { return 0; }                              /* @0x3728 */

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
