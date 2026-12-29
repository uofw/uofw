/* Copyright (C) 2011 - 2015 The uOFW team
   See the file COPYING for copying permission.
*/

#ifndef MODULEMGR_USER_H
#define	MODULEMGR_USER_H

#include "common_header.h"
#include "modulemgr_moduleInfo.h"
#include "modulemgr_options.h"
#include "sysmem_user.h"

/** Length (in bytes) of a secure install ID, as used by ::sceKernelLoadModuleDNAS(). */
#define SCE_SECURE_INSTALL_ID_LEN       (16)

/* load module */

/**
 * Load a module from a file path.
 *
 * The module is only loaded (and relocated) into memory, it is not started.
 * Use ::sceKernelStartModule() on the returned ID to run it.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if a provided pointer is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.71 and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModule(const char *path, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a module from an already opened file descriptor.
 *
 * @param inputId The file descriptor obtained by opening the module with sceIoOpen().
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the pointer to the ::SceKernelLMOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoValidateFd() on failure.
 */
SceUID sceKernelLoadModuleByID(SceUID inputId, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load a module from a file path into a specific memory block at a given offset.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param blockId The ID of the memory block the module will be loaded into.
 * @param offset The offset (from the start of the memory block) the module will be loaded at. Must be aligned to 64 bytes.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the path pointer is NULL/inaccessible, or the memory block cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_INVALID_ARGUMENT if the offset is out of range for the block or is not aligned to 64 bytes.
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() or sceKernelQueryMemoryBlockInfo() on failure.
 */
SceUID sceKernelLoadModuleWithBlockOffset(const char *path, SceUID blockId, SceOff offset);

/**
 * Load a module from an already opened file descriptor into a specific memory block at a given offset.
 *
 * @param inputId The file descriptor obtained by opening the module with sceIoOpen().
 * @param blockId The ID of the memory block the module will be loaded into.
 * @param offset The offset (from the start of the memory block) the module will be loaded at. Must be aligned to 64 bytes.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the memory block cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_INVALID_ARGUMENT if the offset is out of range for the block or is not aligned to 64 bytes.
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoValidateFd() or sceKernelQueryMemoryBlockInfo() on failure.
 */
SceUID sceKernelLoadModuleByIDWithBlockOffset(SceUID inputId, SceUID blockId, SceOff offset);

/**
 * Load an NPDRM SPRX module.
 *
 * ::sceNpDrmSetLicenseeKey() has to be called beforehand in order to set the decryption key.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the path is NULL, or path/pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_ERROR if no NPDRM module-key callback has been registered.
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 *
 * @see sceNpDrmSetLicenseeKey()
 */
SceUID sceKernelLoadModuleNpDrm(const char *path, s32 flag, const SceKernelLMOption *pOption);

/**
 * Load an encrypted (DNAS) module from a file path.
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param secureInstallId A pointer to a ::SCE_SECURE_INSTALL_ID_LEN byte secure install ID, the encryption key
 *               used to decrypt the module (e.g. "123456789abcdef123456789abcdef12").
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if path, secureInstallId or pOption is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() or sceIoIoctl() on failure.
 */
SceUID sceKernelLoadModuleDNAS(const char *path, const char *secureInstallId, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a file path using the Memory Stick API.
 *
 * The calling thread must run at the Memory Stick user level (::SCE_USER_LEVEL_MS).
 *
 * @param path A pointer to a '\0' terminated string containing the path to the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the Memory Stick user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if path or pOption is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE_FILE if the path contains a '%' (protection against format string attacks).
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 * @return SCE_ERROR_KERNEL_PROHIBIT_LOADMODULE_DEVICE if the module may not be loaded from its device.
 * @return One of the errors of sceIoOpen() on failure.
 */
SceUID sceKernelLoadModuleMs(const char *path, s32 flag, const SceKernelLMOption *pOption);

/* load module buffer */

/**
 * Load a module from a buffer in memory using the USB/WLAN API.
 *
 * Used for external bootable binaries sent and booted through the game sharing API, so they can
 * load the modules that were sent alongside the executable. The calling thread must run at the
 * Memory Stick (::SCE_USER_LEVEL_MS) or USB/WLAN (::SCE_USER_LEVEL_USBWLAN) user level.
 *
 * @param size The size (in bytes) of the buffer containing the module.
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the Memory Stick / USB-WLAN user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferUsbWlan(SceSize size, void *base, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a buffer in memory using the Memory Stick API.
 *
 * The calling thread must run at the Memory Stick (::SCE_USER_LEVEL_MS) or application
 * (::SCE_USER_LEVEL_APP) user level.
 *
 * @param bufSize The size (in bytes) of the buffer containing the module.
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the Memory Stick / application user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferMs(SceSize bufSize, void *base, s32 flag,
    const SceKernelLMOption *pOption);

/**
 * Load a module from a buffer in memory using the application API.
 *
 * The calling thread must run at the application user level (::SCE_USER_LEVEL_APP).
 *
 * @param size The size (in bytes) of the buffer containing the module.
 * @param base A pointer to the start of the buffer containing the module.
 * @param flag Unused, pass 0.
 * @param pOption A pointer to a ::SceKernelLMOption structure specifying how to load the module.
 *               Pass NULL to use the default options.
 *
 * @return The ID of the loaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_PERMISSION_CALL if the function was not called from a user context, or the caller is not at the application user level.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the buffer or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pOption->size != sizeof(SceKernelLMOption).
 */
SceUID sceKernelLoadModuleBufferApp(SceSize size, void *base, s32 flag,
    const SceKernelLMOption *pOption);

/* start module */

/**
 * Start a loaded module.
 *
 * A new thread is created to run the module's entry point. The function waits for that thread to
 * finish before returning.
 *
 * @param modId The ID of the module to start (as returned by one of the sceKernelLoadModule*() functions).
 * @param args The size (in bytes) of the argument data pointed to by argp.
 * @param argp A pointer to the arguments passed to the module's entry point. Pass NULL for none.
 * @param pModResult A pointer to a variable receiving the value the module returned from its entry point.
 *               Pass NULL if not needed.
 * @param pOption A pointer to a ::SceKernelSMOption structure specifying the attributes of the thread
 *               running the module. Pass NULL to use the default attributes.
 *
 * @return The ID of the started module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if argp (when not NULL), pModResult (when not NULL) or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelSMOption).
 */
s32 sceKernelStartModule(SceUID modId, SceSize args, const void *argp, s32 *pModResult,
    const SceKernelSMOption *pOption);

/* stop module */

/**
 * Stop a running module.
 *
 * A new thread is created to run the module's stop handler. The function waits for that thread to
 * finish before returning. The calling module has to be currently loaded.
 *
 * @param modId The ID of the module to stop.
 * @param args The size (in bytes) of the argument data pointed to by argp.
 * @param argp A pointer to the arguments passed to the module's stop handler. Pass NULL for none.
 * @param pModResult A pointer to a variable receiving the value the module returned from its stop handler.
 *               Pass NULL if not needed.
 * @param pOption A pointer to a ::SceKernelSMOption structure specifying the attributes of the thread
 *               running the stop handler. Pass NULL to use the default attributes.
 *
 * @return SCE_ERROR_OK (or the module ID) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if argp (when not NULL), pModResult (when not NULL) or pOption cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelSMOption).
 * @return SCE_ERROR_KERNEL_MODULE_CANNOT_STOP if the calling module cannot be found, or the target module is flagged as non-stoppable.
 */
s32 sceKernelStopModule(SceUID modId, SceSize args, const void *argp, s32 *pModResult,
    const SceKernelSMOption *pOption);

/* unload module */

/**
 * Unload a stopped module and free its memory.
 *
 * The module has to have been stopped beforehand (see ::sceKernelStopModule()).
 *
 * @param modId The ID of the module to unload.
 *
 * @return The ID of the unloaded module (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 */
SceUID sceKernelUnloadModule(SceUID modId);

/**
 * Stop and unload the module the caller belongs to, specifying its exit status.
 *
 * Stops the calling module, deletes the calling thread, then unloads the module. This function
 * does not return to the caller when it succeeds.
 *
 * @param exitStatus The exit status the calling thread terminates with.
 * @param args The size (in bytes) of the argument data pointed to by argp.
 * @param argp A pointer to the arguments passed to the module's stop handler. Pass NULL for none.
 * @param pModResult A pointer to a variable receiving the value the module returned from its stop handler.
 *               Pass NULL if not needed.
 * @param pOption A pointer to a ::SceKernelSMOption structure specifying the attributes of the thread
 *               running the stop handler. Pass NULL to use the default attributes.
 *
 * @return Does not return on success; one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if argp (when not NULL), pModResult (when not NULL), pOption or the caller's return address cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelSMOption).
 * @return SCE_ERROR_KERNEL_MODULE_CANNOT_STOP if the calling module cannot be found, or is flagged as non-stoppable.
 */
s32 sceKernelStopUnloadSelfModuleWithStatus(s32 exitStatus, SceSize args, void *argp,
    s32 *pModResult, const SceKernelSMOption *pOption);

/**
 * Stop and unload the module the caller belongs to.
 *
 * Equivalent to ::sceKernelStopUnloadSelfModuleWithStatus() with an exit status of SCE_ERROR_OK.
 * This function does not return to the caller when it succeeds.
 *
 * @param args The size (in bytes) of the argument data pointed to by argp.
 * @param argp A pointer to the arguments passed to the module's stop handler. Pass NULL for none.
 * @param pModResult A pointer to a variable receiving the value the module returned from its stop handler.
 *               Pass NULL if not needed.
 * @param pOption A pointer to a ::SceKernelSMOption structure specifying the attributes of the thread
 *               running the stop handler. Pass NULL to use the default attributes.
 *
 * @return Does not return on success; one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if argp (when not NULL), pModResult (when not NULL), pOption or the caller's return address cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if pOption is not NULL and pOption->size != sizeof(SceKernelSMOption).
 * @return SCE_ERROR_KERNEL_MODULE_CANNOT_STOP if the calling module cannot be found, or is flagged as non-stoppable.
 */
s32 sceKernelStopUnloadSelfModule(SceSize args, void *argp, s32 *pModResult,
    const SceKernelSMOption *pOption);

/**
 * Stop and unload the module the caller belongs to (legacy variant kept for backward compatibility).
 *
 * This function does not return to the caller when it succeeds.
 *
 * @param exitStatus The exit status the calling thread terminates with.
 * @param args The size (in bytes) of the argument data pointed to by argp.
 * @param argp A pointer to the arguments passed to the module's stop handler. Pass NULL for none.
 *
 * @return Does not return on success; one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if argp (when not NULL) or the caller's return address cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_MODULE_CANNOT_STOP if the calling module cannot be found, or is flagged as non-stoppable.
 */
s32 sceKernelSelfStopUnloadModule(s32 exitStatus, SceSize args, void *argp); /* backward compatibility. */

/* obtain module information */

/**
 * Retrieve information about a loaded module.
 *
 * In user mode, only modules the caller is entitled to inspect can be queried (user modules at a
 * matching privilege level).
 *
 * @param modId The ID of the module to query.
 * @param pModInfo A pointer to a ::SceKernelModuleInfo structure filled with the module's information on
 *               success. Its `size` field must be set to sizeof(SceKernelModuleInfoV1) or sizeof(SceKernelModuleInfo)
 *               before the call.
 *
 * @return SCE_ERROR_OK on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if pModInfo is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_SIZE if the compiled SDK version is >= 2.80 and pModInfo->size is neither sizeof(SceKernelModuleInfoV1) nor sizeof(SceKernelModuleInfo).
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE if no module with the given ID exists.
 * @return SCE_ERROR_KERNEL_CANNOT_GET_MODULE_INFO if the caller is not allowed to query this module, or the module is not currently loaded.
 */
s32 sceKernelQueryModuleInfo(SceUID modId, SceKernelModuleInfo *pModInfo);

/**
 * Get the ID of the module the caller belongs to.
 *
 * @return The caller's module ID (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if the caller's return address cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_ERROR if the caller's module cannot be found.
 */
SceUID sceKernelGetModuleId(void);

/**
 * Get the ID of the module an address belongs to.
 *
 * @param addr An address located inside the module.
 *
 * @return The module's ID (>= 0) on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_CANNOT_BE_CALLED_FROM_INTERRUPT if the function was called from an interrupt context.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if addr cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE if no module contains the given address.
 */
SceUID sceKernelGetModuleIdByAddress(const void *addr);

/**
 * Get the GP (global pointer) register value of the module an address belongs to.
 *
 * @param addr An address located inside the module.
 * @param pGP A pointer to a variable receiving the module's GP value on success.
 *
 * @return SCE_ERROR_OK on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if addr or pGP is NULL or cannot be accessed from the current context.
 * @return SCE_ERROR_KERNEL_UNKNOWN_MODULE if no module contains the given address.
 */
s32 sceKernelGetModuleGPByAddress(const void *addr, u32 *pGP);

/**
 * Get the list of IDs of the modules currently loaded in the system.
 *
 * In user mode only user modules are listed.
 *
 * @param pModIdList A pointer to a buffer receiving the module IDs.
 * @param size The size (in bytes) of the buffer pointed to by pModIdList.
 * @param pIdCount A pointer to a variable receiving the number of loaded modules. This can be greater
 *               than the number of IDs actually written into the buffer when the buffer is too small.
 *
 * @return SCE_ERROR_OK on success, one of the error codes below otherwise.
 * @return SCE_ERROR_KERNEL_ILLEGAL_ADDR if pModIdList or pIdCount is NULL or cannot be accessed from the current context.
 */
s32 sceKernelGetModuleIdList(SceUID *pModIdList, SceSize size, u32 *pIdCount);

/* Misc */

/**
 * Verify the integrity of the text (code) segment of the module most recently tracked by the module manager.
 *
 * Computes a checksum over the module's text segment and compares it against the checksum stored
 * when the module was loaded.
 *
 * @return SCE_TRUE if the checksum matches (or if no module is currently being tracked), SCE_FALSE otherwise.
 */
SceBool sceKernelCheckTextSegment(void);

#endif	/* MODULEMGR_USER_H */
