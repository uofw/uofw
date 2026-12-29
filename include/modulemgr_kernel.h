/* Copyright (C) 2011 - 2015 The uOFW team
   See the file COPYING for copying permission.
*/

#ifndef MODULEMGR_KERNEL_H
#define	MODULEMGR_KERNEL_H

#include "common_header.h"
#include "modulemgr_moduleInfo.h"
#include "modulemgr_options.h"

/** Length (in bytes) of a secure install ID. */
#define SCE_SECURE_INSTALL_ID_LEN       (16)
/** Length (in bytes) of an NPDRM licensee key. */
#define SCE_NPDRM_LICENSEE_KEY_LEN      (16)

/** NPDRM information used when loading an NPDRM SPRX module. */
typedef struct {
    /** The size of this structure. */
    SceSize size; //0
    s32 unk4; //4
    /** The offset of the module data inside the file. */
    SceOff fileOffset; //8
    /** The NPDRM key data. */
    u8 keyData[SCE_NPDRM_LICENSEE_KEY_LEN]; //16  -- TODO: Confirm
} SceNpDrm;

/* load module */

/**
 * Load a module from a file path on behalf of LoadExec, specifying the API type.
 *
 * Internal entry point used by the LoadExec module while booting an executable. The module is only
 * loaded (and relocated), not started. Must be called from a kernel context.
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param file A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if a provided pointer is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleForLoadExecForUser(s32 apiType, const char *file, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a UMD disc on behalf of LoadExec (internal boot API).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_DISC API type. Must be called from a kernel context.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if a provided pointer is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleForLoadExecVSHDisc(const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a UMD disc updater on behalf of LoadExec (internal boot API).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_DISC_UPDATER API type. Must be called from a kernel context.
 * Error codes and parameters are identical to ::sceKernelLoadModuleForLoadExecVSHDisc().
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecVSHDisc()
 */
SceUID sceKernelLoadModuleForLoadExecVSHDiscUpdater(const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a UMD disc in debug mode on behalf of LoadExec (internal boot API).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_DISC_DEBUG API type. Must be called from a kernel context.
 * Error codes and parameters are identical to ::sceKernelLoadModuleForLoadExecVSHDisc().
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecVSHDisc()
 */
SceUID sceKernelLoadModuleForLoadExecVSHDiscDebug(const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a disc image emulator on behalf of LoadExec (internal boot API).
 *
 * Must be called from a kernel context. Error codes and parameters match
 * ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHDiscEmu(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module on behalf of LoadExec, clearing the secure install ID (internal boot API).
 *
 * Must be called from a kernel context. Error codes and parameters match
 * ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID ModuleMgrForKernel_C2A5E6CA(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a Memory Stick on behalf of LoadExec, variant 1 (internal boot API).
 *
 * Must be called from a kernel context. Error codes and parameters match
 * ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHMs1(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a Memory Stick on behalf of LoadExec, variant 2 (internal boot API).
 *
 * Must be called from a kernel context. Error codes and parameters match
 * ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHMs2(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a Memory Stick on behalf of LoadExec, variant 3 (internal boot API).
 *
 * Clears the secure install ID before loading. Must be called from a kernel context. Error codes and
 * parameters match ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHMs3(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a Memory Stick on behalf of LoadExec, variant 4 (internal boot API).
 *
 * Must be called from a kernel context. Error codes and parameters match
 * ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHMs4(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a Memory Stick on behalf of LoadExec, variant 5 (internal boot API).
 *
 * Derives the secure install ID from the file (via sceKernelGetId()) before loading. Must be called
 * from a kernel context. Error codes and parameters match ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHMs5(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a Memory Stick on behalf of LoadExec, variant 6 (internal boot API).
 *
 * Derives the secure install ID from the file (via sceKernelGetId()) before loading. Must be called
 * from a kernel context. Error codes and parameters match ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID sceKernelLoadModuleForLoadExecVSHMs6(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module on behalf of LoadExec, clearing the secure install ID (internal boot API).
 *
 * Must be called from a kernel context. Error codes and parameters match
 * ::sceKernelLoadModuleForLoadExecForUser().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleForLoadExecForUser()
 */
SceUID ModuleMgrForKernel_8DD336D4(s32 apiType, const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load an NPDRM module on behalf of LoadExec (internal boot API).
 *
 * Seeks to the given file offset and applies the provided secure install ID before loading. Must be
 * called from a kernel context.
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param fileOffset The offset inside the file where the module data starts.
 * @param secureInstallId A pointer to a ::SCE_SECURE_INSTALL_ID_LEN byte secure install ID (decryption key).
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if path, secureInstallId or pOption is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleForLoadExecNpDrm(s32 apiType, const char *path, SceOff fileOffset,
    const char *secureInstallId, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a VSH module from a file path.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_VSH API type. The calling thread must run
 * at the VSH user level (::SCE_USER_LEVEL_VSH).
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the VSH user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if path or pOption is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleVSH(const char *path, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a VSH module from an already opened file descriptor.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_VSH API type. The calling thread must run
 * at the VSH user level (::SCE_USER_LEVEL_VSH).
 *
 * @param inputId The file descriptor obtained by opening the module with sceIoOpen().
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the VSH user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoValidateFd() on failure.
 */
SceUID sceKernelLoadModuleVSHByID(SceUID inputId, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a kernel module from a file path.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_KERNEL API type. Must be called from a
 * kernel context.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if path or pOption is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleForKernel(const char *path, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a kernel module from an already opened file descriptor.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_KERNEL API type. Must be called from a
 * kernel context.
 *
 * @param inputId The file descriptor obtained by opening the module with sceIoOpen().
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoValidateFd() on failure.
 */
SceUID sceKernelLoadModuleByIDForKernel(SceUID inputId, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a kernel module from a file path into a specific memory block.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_KERNEL_BLOCK API type. Must be called from
 * a kernel context.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param blockId The ID of the memory block the module will be loaded into.
 * @param pNewBlockId A pointer to a variable receiving the ID of the resulting memory block on success.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *               When provided, pOption->position must be ::SCE_KERNEL_LM_POS_LOW or ::SCE_KERNEL_LM_POS_HIGH.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if path or pNewBlockId is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_INVALID_ARGUMENT if pNewBlockId is NULL, or pOption->position is invalid.
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleToBlock(const char *path, SceUID blockId, SceUID *pNewBlockId,
    s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a boot-init-config module from a file path (development tools only).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_BOOT_INIT_CONFIG API type. Only available
 * in development tool mode and must be called from a kernel context.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if not running in development tool mode, or not called from a kernel context.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleBootInitConfig(const char *path, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module through the DECI debugger from a file path (development tools only).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_DECI API type. Only available in
 * development tool mode and must be called from a kernel context.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if not running in development tool mode, or not called from a kernel context.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleDeci(const char *path, s32 flag, const SceKernelLMOption *pOption);

/* load module buffer */

/**
 * Load a module from a buffer in memory using the Memory Stick API.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelLoadModuleBufferMs().
 */
SceUID sceKernelLoadModuleBufferMs(SceSize size, void *base, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a module from a buffer in memory using the application API.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelLoadModuleBufferApp().
 */
SceUID sceKernelLoadModuleBufferApp(SceSize size, void *base, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a VSH module from a buffer in memory.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_BUFFER_VSH API type. The calling thread
 * must run at the VSH user level (::SCE_USER_LEVEL_VSH).
 *
 * @param size The size (in bytes) of the buffer containing the module.
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the VSH user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferVSH(SceSize size, void *base, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a kernel module from a buffer in memory.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_BUFFER_KERNEL API type. Must be called from
 * a kernel context.
 *
 * @param size The size (in bytes) of the buffer containing the module.
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferForKernel(SceSize size, void *base, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a boot-init-btcnf module from a buffer in memory.
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_MODULE_BUFFER_BOOT_INIT_BTCNF API type. Must be
 * called from a kernel context.
 *
 * @param size The size (in bytes) of the buffer containing the module.
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 * @param opt Unused.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferBootInitBtcnf(SceSize size, void *base, s32 flag,
    const SceKernelLMOption *pOption, s32 opt);

/**
 * Stubbed out in this firmware; always returns an error.
 *
 * @return Always SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL.
 */
s32 sceKernelLoadModuleBufferBootInitConfig(void);

/**
 * Load a module from a buffer for a game-exit transition (internal, used by LoadExec).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_VSH_1 API type. Must be called from a kernel context.
 *
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 * @param opt Unused.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferForExitGame(void *base, s32 flag, const SceKernelLMOption *pOption, s32 opt);

/**
 * Load a kernel module from a buffer for a VSH-exit transition (internal, used by LoadExec).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_KERNEL_1 API type. Must be called from a kernel context.
 * Parameters and error codes match ::sceKernelLoadModuleBufferForExitGame().
 *
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 * @param opt Unused.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleBufferForExitGame()
 */
SceUID sceKernelLoadModuleBufferForExitVSHKernel(void *base, s32 flag, const SceKernelLMOption *pOption, s32 opt);

/**
 * Load a kernel module from a buffer for a reboot transition (internal, used by LoadExec).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_KERNEL_REBOOT API type. Must be called from a kernel context.
 * Parameters and error codes match ::sceKernelLoadModuleBufferForExitGame().
 *
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 * @param opt Unused.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleBufferForExitGame()
 */
SceUID sceKernelLoadModuleBufferForRebootKernel(void *base, s32 flag, const SceKernelLMOption *pOption, s32 opt);

/**
 * Load a module from a buffer for a VSH-exit-to-VSH transition (internal, used by LoadExec).
 *
 * The module is assigned the ::SCE_EXEC_FILE_APITYPE_VSH_2 API type. Must be called from a kernel context.
 * Parameters and error codes match ::sceKernelLoadModuleBufferForExitGame().
 *
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 * @param opt Unused.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleBufferForExitGame()
 */
SceUID sceKernelLoadModuleBufferForExitVSHVSH(void *base, s32 flag, const SceKernelLMOption *pOption, s32 opt);

/**
 * Load a module from a buffer on behalf of LoadExec, specifying the API type (internal boot API).
 *
 * Must be called from a kernel context.
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a kernel context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferForLoadExecBufferVSHUsbWlan(s32 apiType, void *base, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a buffer on behalf of LoadExec in debug mode, specifying the API type (internal boot API).
 *
 * Must be called from a kernel context. Parameters and error codes match
 * ::sceKernelLoadModuleBufferForLoadExecBufferVSHUsbWlan().
 *
 * @param apiType The executable API type assigned to the module (one of the SCE_EXEC_FILE_APITYPE_* values).
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module. Pass NULL for the defaults.
 *
 * @return The ID of the loaded module (>= 0) on success, a negative error code otherwise.
 *
 * @see sceKernelLoadModuleBufferForLoadExecBufferVSHUsbWlan()
 */
SceUID sceKernelLoadModuleBufferForLoadExecBufferVSHUsbWlanDebug(s32 apiType, void *base, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Stubbed out in this firmware; always returns an error.
 *
 * @param base Unused.
 * @param flag Unused.
 * @param pOption Unused.
 *
 * @return Always SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL.
 */
s32 sceKernelLoadModuleBootInitBtcnf(void *base, s32 flag, const SceKernelLMOption *pOption);

/* start module */

/**
 * Start a loaded module.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelStartModule().
 */
s32 sceKernelStartModule(SceUID modId, SceSize args, const void *argp, s32 *pModResult,
    const SceKernelSMOption *pOption);

/* stop module */

/**
 * Stop a running module.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelStopModule().
 */
s32 sceKernelStopModule(SceUID modId, SceSize args, const void *argp, s32 *pModResult,
    const SceKernelSMOption *pOption);

/* unload module */

/**
 * Unload a stopped module and free its memory.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelUnloadModule().
 */
SceUID sceKernelUnloadModule(SceUID modId);

/**
 * Stop and unload the module the caller belongs to, specifying its exit status.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelStopUnloadSelfModuleWithStatus().
 */
s32 sceKernelStopUnloadSelfModuleWithStatus(s32 exitStatus, SceSize args, void *argp,
    s32 *pModResult, const SceKernelSMOption *pOption);

/**
 * Stop and unload the module the caller belongs to.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelStopUnloadSelfModule().
 */
s32 sceKernelStopUnloadSelfModule(SceSize args, void *argp, s32 *pModResult,
    const SceKernelSMOption *pOption);

/**
 * Stop and unload the module the caller belongs to (legacy variant kept for backward compatibility).
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelSelfStopUnloadModule().
 */
s32 sceKernelSelfStopUnloadModule(s32 exitStatus, SceSize args, void *argp); /* backward compatibility. */

/* obtain module information */

/**
 * Retrieve information about a loaded module.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelQueryModuleInfo().
 */
s32 sceKernelQueryModuleInfo(SceUID modId, SceKernelModuleInfo *pModInfo);

/**
 * Get the ID of the module the caller belongs to.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelGetModuleId().
 */
SceUID sceKernelGetModuleId(void);

/**
 * Get the ID of the module an address belongs to.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelGetModuleIdByAddress().
 */
SceUID sceKernelGetModuleIdByAddress(const void *addr);

/**
 * Find a module by its name.
 *
 * @param name A pointer to a '\0' terminated string holding the module name to look up.
 *
 * @return The module's ID (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if name is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE if no module with the given name exists.
 */
SceUID sceKernelSearchModuleByName(const char *name);

/**
 * Find a module by an address it contains.
 *
 * @param addr An address located inside the module.
 *
 * @return The module's ID (>= 0) on success, SCE_ERROR_KERNEL_UNKNOWN_MODULE if no module contains the given address.
 */
SceUID sceKernelSearchModuleByAddress(const void *addr);

/**
 * Get the list of IDs of the modules currently loaded in the system.
 *
 * @see modulemgr_user.h for the full description. This is the kernel-exported counterpart of
 *      the user export ::sceKernelGetModuleIdList().
 */
s32 sceKernelGetModuleIdList(SceUID *pModIdList, SceSize size, u32 *pIdCount);

/* PSP reboot phase functions */

/**
 * Run the "reboot before" handler of every started user module.
 *
 * Invoked during a reboot/exec transition. For each loaded, started user module that registered a
 * module_reboot_before handler, a thread is created to run it and the function waits for it to finish.
 *
 * @param arg A pointer to a 16 byte argument block passed to each handler.
 *
 * @return SCE_ERROR_OK on success, or one of the errors of sceKernelGetModuleListWithAlloc() on failure.
 */
s32 sceKernelRebootBeforeForUser(void *arg);

/**
 * Run the "reboot phase" handler of every started kernel module.
 *
 * Invoked during a reboot/exec transition. For each loaded, started kernel module that registered a
 * module_reboot_phase handler, the handler is called directly with the given arguments.
 *
 * @param arg1 First argument forwarded to each handler.
 * @param argp Pointer argument forwarded to each handler.
 * @param arg3 Third argument forwarded to each handler.
 * @param arg4 Fourth argument forwarded to each handler.
 *
 * @return SCE_ERROR_OK (or a negative value) on success, or one of the errors of sceKernelGetModuleListWithAlloc() on failure.
 */
s32 sceKernelRebootPhaseForKernel(s32 arg1, void *argp, s32 arg3, s32 arg4);

/**
 * Run the "reboot before" handler of every started kernel module.
 *
 * Invoked during a reboot/exec transition. For each loaded, started kernel module that registered a
 * module_reboot_before handler, the handler is called directly with the given arguments.
 *
 * @param argp Pointer argument forwarded to each handler.
 * @param arg2 Second argument forwarded to each handler.
 * @param arg3 Third argument forwarded to each handler.
 * @param arg4 Fourth argument forwarded to each handler.
 *
 * @return SCE_ERROR_OK (or a negative value) on success, or one of the errors of sceKernelGetModuleListWithAlloc() on failure.
 */
s32 sceKernelRebootBeforeForKernel(void *argp, s32 arg2, s32 arg3, s32 arg4);

/* NP-DRM key functions */

/**
 * Register the callback used to retrieve the decryption key of NPDRM modules.
 *
 * @param function The callback invoked with the module's file descriptor to obtain its key, or NULL to clear it.
 *
 * @return SCE_ERROR_OK.
 */
s32 sceKernelSetNpDrmGetModuleKeyFunction(s32(*function)(SceUID fd, void *, void *));

/**
 * Retrieve the decryption key of an NPDRM module through the registered callback.
 *
 * @param fd The file descriptor of the NPDRM module.
 * @param arg2 A pointer forwarded to the key callback (receives the key data).
 * @param arg3 A pointer forwarded to the key callback.
 *
 * @return SCE_ERROR_OK on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if arg2 or arg3 is NULL.
 * @return SCE_ERROR_KERNEL_ERROR if no key callback has been registered (see ::sceKernelSetNpDrmGetModuleKeyFunction()).
 */
s32 sceKernelNpDrmGetModuleKey(SceUID fd, void *arg2, void *arg3);

/* Misc */

/**
 * Set the module manager mode.
 *
 * This function is a no-op in this firmware; the mode argument is ignored.
 *
 * @param mode Unused.
 *
 * @return SCE_ERROR_OK.
 */
s32 sceKernelModuleMgrMode(s32 mode);

#endif	/* MODULEMGR_KERNEL_H */
