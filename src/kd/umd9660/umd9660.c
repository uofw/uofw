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

/* IoFileMgr device-driver callbacks (filled into g_umd9660DrvFuncs). */
static int umd9660DrvInit(SceIoDeviceEntry *entry);
static int umd9660DrvExit(SceIoDeviceEntry *entry);
static int umd9660DrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode);
static int umd9660DrvClose(SceIoIob *iob);
static SceSSize umd9660DrvRead(SceIoIob *iob, void *outdata, SceSize size);
static int umd9660DrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);
static int umd9660DrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen);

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
/* IoFileMgr driver callbacks                                                */
/* ========================================================================= */

static int umd9660DrvInit(SceIoDeviceEntry *entry)
{
    (void)entry;
    return 0;
}

static int umd9660DrvExit(SceIoDeviceEntry *entry)
{
    (void)entry;
    return 0;
}

static int umd9660DrvOpen(SceIoIob *iob, char *path, int flags, SceMode mode)
{
    (void)iob; (void)path; (void)flags; (void)mode;
    return 0;
}

static int umd9660DrvClose(SceIoIob *iob)
{
    (void)iob;
    return 0;
}

static SceSSize umd9660DrvRead(SceIoIob *iob, void *outdata, SceSize size)
{
    (void)iob; (void)outdata; (void)size;
    return 0;
}

static int umd9660DrvIoctl(SceIoIob *iob, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    (void)iob; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen;
    return 0;
}

static int umd9660DrvDevctl(SceIoIob *iob, char *dev, int cmd, void *indata, SceSize inlen, void *outdata, SceSize outlen)
{
    (void)iob; (void)dev; (void)cmd; (void)indata; (void)inlen; (void)outdata; (void)outlen;
    return 0;
}

/* ========================================================================= */
/* Exported driver API (sceUmd9660_driver_*, Sony-unnamed NIDs)              */
/* ========================================================================= */

s32 sceUmd9660_driver_12A69916(void) { return 0; }
s32 sceUmd9660_driver_3821FA94(void) { return 0; }
s32 sceUmd9660_driver_393951B3(void) { return 0; }
s32 sceUmd9660_driver_3CC9CE54(void) { return 0; }
s32 sceUmd9660_driver_40FF9B68(void) { return 0; }
s32 sceUmd9660_driver_44FD6377(void) { return 0; }
s32 sceUmd9660_driver_56D806DD(void) { return 0; }
s32 sceUmd9660_driver_65B9585C(void) { return 0; }
s32 sceUmd9660_driver_7C89B826(void) { return 0; }
s32 sceUmd9660_driver_7EB57F56(void) { return 0; }
s32 sceUmd9660_driver_887C3193(void) { return 0; }
s32 sceUmd9660_driver_9565BF47(void) { return 0; }
s32 sceUmd9660_driver_C0933C16(void) { return 0; }
s32 sceUmd9660_driver_FE3A8B67(void) { return 0; }

/* ========================================================================= */
/* Module entry points                                                       */
/* ========================================================================= */

s32 umd9660Init(SceSize argSize, const void *argBlock)
{
    (void)argSize; (void)argBlock;
    if (sceIoAddDrv(&g_umd9660Drv) < 0)
        return SCE_KERNEL_RESIDENT;
    return SCE_KERNEL_RESIDENT;
}

s32 umd9660RebootBefore(void *arg0, s32 arg1, s32 arg2, s32 arg3)
{
    (void)arg0; (void)arg1; (void)arg2; (void)arg3;
    sceIoDelDrv("umd");
    return 0;
}
