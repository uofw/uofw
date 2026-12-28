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
 * cluster (see NOTES-umd9660.md: C1 lifecycle and C2 driver-callback shells
 * done here; the ISO9660/sector-IO workers C3..C5 are pending).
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

/* Maximum file-unit number accepted by the "umd" device (iob->i_unit < 8). */
#define UMD9660_MAX_FILES 8

/* Value of Umd9660File.state for an open file handle. */
#define UMD9660_FILE_OPEN 128

/*
 * sceUmdMan_driver entry points imported by this module but not declared in
 * umdman.h; declared here with their observed ABI. The stub import library
 * exports them under exactly these sceUmdMan_driver_<NID> symbol names.
 */
extern s32 sceUmdMan_driver_4FB913A3(void);     /* cache/media status bits */
extern s32 sceUmdMan_driver_8FF7C13A(void);     /* cache/media status */
extern s32 sceUmdMan_driver_B0A43DA7(void);     /* read-error notify */

/**
 * Per-open-file descriptor (manager.files[]), pointed to by iob->i_private.
 *
 * 0x68 bytes (stride confirmed from the module_reboot_before array walk).
 * Only the fields used so far are named; see NOTES-umd9660.md.
 */
typedef struct {
    u8 unk00[0x48];
    SceUID sema;            /* 0x48: access semaphore, deleted in module_reboot_before */
    s32 state;             /* 0x4c: UMD9660_FILE_OPEN when the handle is in use */
    u8 unk50[0x18];        /* 0x50: sector position/size/flags (RE in progress, C5) */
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

/* Fully-reversed leaves used by the driver callbacks. */
static s32 umd9660CheckOpenFlags(s32 flags);          /* sub_0d58 */
static s32 umd9660CheckUserPtr(const void *ptr);      /* sub_0d74 */
static s32 umd9660IsCacheReady(void);                 /* sub_4a98 */
static s32 umd9660CloseFile(SceIoIob *iob);           /* sub_4470 */

/*
 * Workers reached from the lifecycle and driver-callback paths but belonging
 * to later clusters (ISO9660 mount / sector IO). Declared here and stubbed
 * below; they are replaced with their reversed bodies in clusters C3..C5.
 */
static s32 umd9660_sub_4204(void);
static s32 umd9660_sub_4750(void);
static s32 umd9660_sub_4778(void);
static s32 umd9660_sub_4bb0(void);
static s32 umd9660_sub_4c10(SceIoIob *iob);
static s32 umd9660_sub_4d98(void);
static s32 umd9660_sub_59ec(void);
static s32 umd9660_sub_6c2c(void);
static int umd9660OpenFile(SceIoIob *iob, char *path, int flags, Umd9660Pool *unit);
static SceSSize umd9660ReadFile(SceIoIob *iob, Umd9660File *handle, void *buf, SceSize size);
static int umd9660IoctlInternal(SceIoIob *iob, int cmd, void *indata, SceSize inlen,
                                void *outdata, SceSize outlen);
static int umd9660DevctlInternal(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen,
                                 void *outdata, SceSize outlen);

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
/* TODO: reverse (clusters C3..C5). Placeholder bodies keep the lifecycle and */
/* driver-callback call order intact while the ISO9660/sector-IO code is      */
/* reconstructed.                                                             */
/* ------------------------------------------------------------------------- */
static s32 umd9660InsertEjectCb(void) { return 0; }
static s32 umd9660_sub_4204(void) { return 0; }
static s32 umd9660_sub_4750(void) { return 0; }
static s32 umd9660_sub_4778(void) { return 0; }
static s32 umd9660_sub_4bb0(void) { return 0; }
static s32 umd9660_sub_4c10(SceIoIob *iob) { (void)iob; return 0; }
static s32 umd9660_sub_4d98(void) { return 0; }
static s32 umd9660_sub_59ec(void) { return 0; }
static s32 umd9660_sub_6c2c(void) { return 0; }

/* open-main @0x4a0: allocate a handle and resolve the path (ISO9660 lookup). */
static int umd9660OpenFile(SceIoIob *iob, char *path, int flags, Umd9660Pool *unit)
{
    (void)iob; (void)path; (void)flags; (void)unit;
    return 0;
}

/* read-inner @0x24c: clamp to the file size and read the sectors (via umdman). */
static SceSSize umd9660ReadFile(SceIoIob *iob, Umd9660File *handle, void *buf, SceSize size)
{
    (void)iob; (void)handle; (void)buf; (void)size;
    return 0;
}

/* df_ioctl dispatch @0x6a8. */
static int umd9660IoctlInternal(SceIoIob *iob, int cmd, void *indata, SceSize inlen,
                                void *outdata, SceSize outlen)
{
    (void)iob; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen;
    return 0;
}

/* df_devctl dispatch @0x9d0. */
static int umd9660DevctlInternal(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen,
                                 void *outdata, SceSize outlen)
{
    (void)iob; (void)dev; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen;
    return 0;
}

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
    SceSSize ret;

    if (iob == NULL)
        return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
    if (iob->i_private == NULL)
        return SCE_ERROR_ERRNO_FILE_NOT_FOUND;
    if (outdata == NULL || size == 0)
        return SCE_ERROR_ERRNO_INVALID_ARGUMENT;

    handle = iob->i_private;
    if (handle->state != UMD9660_FILE_OPEN)
        return SCE_ERROR_ERRNO_DEVICE_NOT_FOUND;
    if (umd9660CheckUserPtr(outdata) != 0)
        return SCE_UMD_ERROR_NOT_DEVICE_READY;

    ret = sceKernelWaitSema(handle->sema, 1, NULL);
    if (ret < 0) {
        sceUmdMan_driver_B0A43DA7();
        return ret;
    }
    ret = umd9660ReadFile(iob, handle, outdata, size);
    sceKernelSignalSema(handle->sema, 1);
    return ret;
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
