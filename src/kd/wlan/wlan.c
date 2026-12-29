/* Copyright (C) The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * uofw/src/kd/wlan/wlan.c
 *
 * sceWlan_Driver - PSP Wi-Fi (802.11b) hardware driver.
 *
 * Owns the Wi-Fi chip: GPIO power sequencing, firmware upload (the firmware
 * image itself lives in the separate wlanfirm module), the GameMode (ad-hoc
 * "GP") send/receive engine, the network-interface glue and the attach/detach
 * lifecycle. Exports sceWlanDrv, sceWlanDrv_lib and sceWlanDrv_driver.
 *
 * NOTE: this file is being reverse-engineered from the 6.60 retail wlan.prx.
 * Scaffolding stubs below are being replaced cluster by cluster with real,
 * disassembly-verified bodies; the final module carries no stubs.
 */

#include <common_imp.h>
#include <threadman_kernel.h>
#include <net/psp_net_error.h>

SCE_MODULE_INFO("sceWlan_Driver", SCE_MODULE_KERNEL | SCE_MODULE_ATTR_CANT_STOP
                                          | SCE_MODULE_ATTR_EXCLUSIVE_LOAD
                                          | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 9);
SCE_SDK_VERSION(SDK_VERSION);

/*
 * uOFW note: value taken from the 6.60 disassembly; no published SCE name.
 * Returned by sceWlanGPRegisterCallback when a GP callback is already set.
 */
#define SCE_WLAN_ERROR_GP_CALLBACK_ALREADY_SET  0x80410D81

/*
 * Wi-Fi device context. Field offsets are verified against the 6.60 retail
 * wlan.prx; the gaps (unkNNN) hold fields not yet reversed and will be split
 * out as they are identified.
 */
typedef struct {
    u32 flags;              /* 0x000: bit0x800 = GameMode, 0x80/0x200 = ... */
    u8  unk004[0x180];      /* 0x004 */
    void *hwDev;            /* 0x184: low-level device handle (status word at +0, bit0 = power on) */
    u8  unk188[0x44];       /* 0x188 */
    s32 gpCallback;         /* 0x1CC: GameMode (GP) receive callback UID, 0 if none */
    s32 switchState;        /* 0x1D0: cached WLAN switch position */
} WlanContext;

/* Global device-context pointer (retail: single relocated global). */
static WlanContext *g_wlanCtx;

/* ------------------------------------------------------------------------- */
/* Scaffolding - temporary stub bodies (replaced incrementally).             */
/* ------------------------------------------------------------------------- */

s32 module_start(SceSize args, void *argp);
s32 module_stop(SceSize args, void *argp);
s32 module_reboot_before(void *arg0, s32 arg1, s32 arg2, s32 arg3);

s32 module_start(SceSize args, void *argp)
{
    (void)args; (void)argp;
    return 0;
}

s32 sceWlanDevAttach(void)
{
    return 0;
}

s32 sceWlanDevDetach(void)
{
    return 0;
}

s32 sceWlanDevGetMacAddr(void *arg0, void *arg1)
{
    (void)arg0; (void)arg1;
    return 0;
}

s32 sceWlanGetEtherAddr(void *arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanSetWakeUp(s32 arg0, s32 arg1, s32 arg2, s32 arg3)
{
    (void)arg0; (void)arg1; (void)arg2; (void)arg3;
    return 0;
}

s32 sceWlanSetHostDiscover(s32 arg0, s32 arg1, s32 arg2, s32 arg3)
{
    (void)arg0; (void)arg1; (void)arg2; (void)arg3;
    return 0;
}

s32 sceWlanDevSetGPIO(s32 arg0, s32 arg1)
{
    (void)arg0; (void)arg1;
    return 0;
}

s32 sceWlanDevGetStateGPIO(void *arg0)
{
    (void)arg0;
    return 0;
}

s32 module_stop(SceSize args, void *argp)
{
    (void)args; (void)argp;
    return 0;
}

s32 module_reboot_before(void *arg0, s32 arg1, s32 arg2, s32 arg3)
{
    (void)arg0; (void)arg1; (void)arg2; (void)arg3;
    return 0;
}

s32 sceWlanDevIsPowerOn(void)
{
    WlanContext *ctx = g_wlanCtx;
    void *hw = ctx->hwDev;

    if (hw != NULL && (*(u32 *)hw & 1) != 0)
        return 1;

    return 0;
}

s32 sceWlanDevIsGameMode(void)
{
    return (s32)((g_wlanCtx->flags >> 11) & 1);
}

s32 sceWlanGPPrevEstablishActive(s32 arg0, s32 arg1)
{
    (void)arg0; (void)arg1;
    return 0;
}

s32 sceWlanDrv_lib_6D5C839E(s32 arg0, s32 arg1)
{
    (void)arg0; (void)arg1;
    return 0;
}

s32 sceWlanGPSend(s32 arg0, s32 arg1, s32 arg2)
{
    (void)arg0; (void)arg1; (void)arg2;
    return 0;
}

s32 sceWlanGPRecv(s32 arg0, s32 arg1, s32 arg2, s32 arg3)
{
    (void)arg0; (void)arg1; (void)arg2; (void)arg3;
    return 0;
}

s32 sceWlanGPRegisterCallback(SceUID cbId)
{
    WlanContext *ctx = g_wlanCtx;
    s32 ret = 0;

    if (cbId <= 0)
        return SCE_NET_WLAN_ERROR_INVALID_ARG;

    if (ctx->gpCallback <= 0)
        ctx->gpCallback = cbId;
    else
        ret = SCE_WLAN_ERROR_GP_CALLBACK_ALREADY_SET;

    return ret;
}

s32 sceWlanGPUnRegisterCallback(void)
{
    WlanContext *ctx = g_wlanCtx;
    s32 oldK1 = pspShiftK1();
    s32 cbId = ctx->gpCallback;

    if (cbId > 0) {
        sceKernelCancelCallback(cbId);
        ctx->gpCallback = 0;
    }

    pspSetK1(oldK1);
    return 0;
}

s32 sceWlanDrv_lib_81579D36(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_5BAA1FE5(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_4C14BACA(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_2D0FAE4E(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_56F467CA(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanGetSwitchState(void)
{
    return (s32)(g_wlanCtx->switchState == 1);
}

s32 sceWlanDrv_lib_40B0AA4A(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_8D5F551B(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_driver_90E5530F(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_driver_7DD3787C(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_1AE1B369(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_lib_4ADEA1CF(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_driver_EDD207B1(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_driver_2519EAA7(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_driver_B6A9700D(s32 arg0)
{
    (void)arg0;
    return 0;
}

s32 sceWlanDrv_driver_325F7172(s32 arg0)
{
    (void)arg0;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Aliased exports (same code address in retail, exported under a second     */
/* NID in sceWlanDrv_driver / across libs).                                  */
/* ------------------------------------------------------------------------- */

s32 sceWlanDrv_driver_A9E6A56D(SceSize args, void *argp) __attribute__((alias("module_start")));
s32 sceWlanDrv_driver_1C18F5FE(void) __attribute__((alias("sceWlanDevAttach")));
s32 sceWlanDrv_driver_8DF43D4C(void) __attribute__((alias("sceWlanDevDetach")));
s32 sceWlanDrv_driver_0CAB500F(s32, s32, s32, s32) __attribute__((alias("sceWlanSetWakeUp")));
s32 sceWlanDrv_driver_58EDD140(s32, s32, s32, s32) __attribute__((alias("sceWlanSetHostDiscover")));
s32 sceWlanDrv_driver_C4BCD411(s32, s32) __attribute__((alias("sceWlanDevSetGPIO")));
s32 sceWlanDrv_driver_67645D5F(void *) __attribute__((alias("sceWlanDevGetStateGPIO")));
s32 sceWlanDrv_driver_EE744B5C(SceSize, void *) __attribute__((alias("module_stop")));
s32 sceWlanDrv_driver_0387523A(void) __attribute__((alias("sceWlanDevIsPowerOn")));
s32 sceWlanDrv_driver_7C0EC2A9(void) __attribute__((alias("sceWlanDevIsGameMode")));
s32 sceWlanDrv_driver_ED79DCD4(s32, s32) __attribute__((alias("sceWlanGPPrevEstablishActive")));
s32 sceWlanDrv_driver_60A078E9(s32, s32) __attribute__((alias("sceWlanDrv_lib_6D5C839E")));
s32 sceWlanDrv_driver_EEC2F8AB(s32, s32, s32) __attribute__((alias("sceWlanGPSend")));
s32 sceWlanDrv_driver_04DBA413(s32, s32, s32, s32) __attribute__((alias("sceWlanGPRecv")));
s32 sceWlanDrv_driver_02E66C38(SceUID) __attribute__((alias("sceWlanGPRegisterCallback")));
s32 sceWlanDrv_driver_54764A18(void) __attribute__((alias("sceWlanGPUnRegisterCallback")));
s32 sceWlanDrv_driver_5E3A5AD3(s32) __attribute__((alias("sceWlanDrv_lib_81579D36")));
s32 sceWlanDrv_driver_B17481BB(s32) __attribute__((alias("sceWlanDrv_lib_5BAA1FE5")));
s32 sceWlanDrv_driver_F713143F(s32) __attribute__((alias("sceWlanDrv_lib_4C14BACA")));
s32 sceWlanDrv_driver_041810C3(s32) __attribute__((alias("sceWlanDrv_lib_2D0FAE4E")));
s32 sceWlanDrv_driver_53F89D4E(s32) __attribute__((alias("sceWlanDrv_lib_56F467CA")));
s32 sceWlanDrv_driver_A082E6A2(s32) __attribute__((alias("sceWlanDrv_lib_40B0AA4A")));
s32 sceWlanDrv_driver_561FD176(s32) __attribute__((alias("sceWlanDrv_lib_8D5F551B")));
s32 sceWlanDrv_driver_1AE1B369(s32) __attribute__((alias("sceWlanDrv_lib_1AE1B369")));
s32 sceWlanDrv_driver_4ADEA1CF(s32) __attribute__((alias("sceWlanDrv_lib_4ADEA1CF")));
