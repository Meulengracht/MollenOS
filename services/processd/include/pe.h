/**
 * Copyright 2022, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef __PE_IMAGE_LOADER__
#define __PE_IMAGE_LOADER__

#include <os/osdefs.h>
#include <os/types/process.h>
#include <ds/list.h>
#include <ds/mstring.h>
#include <ds/hashtable.h>
#include <os/pe.h>
#include <time.h>

#if defined(i386) || defined(__i386__)
#define PE_CURRENT_MACHINE                  PE_MACHINE_X32
#define PE_CURRENT_ARCH                     PE_ARCHITECTURE_32
#elif defined(amd64) || defined(__amd64__)
#define PE_CURRENT_MACHINE                  PE_MACHINE_X64
#define PE_CURRENT_ARCH                     PE_ARCHITECTURE_64
#elif defined(__aarch64__)
#define PE_CURRENT_MACHINE                  PE_MACHINE_ARM64
#define PE_CURRENT_ARCH                     PE_ARCHITECTURE_64
#else
#error "Unhandled PE architecture used"
#endif

struct PEImageLoadContext {
    uuid_t     Scope;
    uuid_t     MemorySpace;
    uuid_t     SecurityGroupID;
    uintptr_t  LoadAddress;
    char*      Paths;
    mstring_t* RootModule;

    // IDBitmap is a bitmap tracking used loader IDs.
    uint8_t IDBitmap[PROCESS_MAXMODULES/sizeof(uint8_t)];

    // Loaded modules indexed by name: <string, ModuleMapEntry>.
    hashtable_t ModuleMap;
};

/**
 * @brief
 * @param scope
 * @param paths
 * @return
 */
struct PEImageLoadContext*
PEImageLoadContextNew(
        _In_ uuid_t      scope,
        _In_ const char* paths);

/**
 * @brief
 * @param loadContext
 */
void
PEImageLoadContextDelete(
        _In_ struct PEImageLoadContext* loadContext);

/**
 * @brief
 * @param loadContext
 * @return
 */
int
PEImageLoadContextGetID(
        _In_ struct PEImageLoadContext* loadContext);

/**
 * @brief
 * @param loadContext
 * @param id
 */
void
PEImageLoadContextPutID(
        _In_ struct PEImageLoadContext* loadContext,
        _In_ int                        id);

/**
 * @brief
 * @param loadContext
 * @param mappedAddress
 * @param moduleBaseOut
 * @param moduleNameOut
 * @return
 */
oserr_t
PEImageLoadContextImageDetailsByAddress(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  uintptr_t                  mappedAddress,
        _Out_ uintptr_t*                 moduleBaseOut,
        _Out_ mstring_t**                moduleNameOut);

/**
 * @brief
 * @param loadContext
 * @param moduleName
 * @param modulePathOut
 * @return
 */
oserr_t
PEImageLoadContextModulePath(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  mstring_t*                 moduleName,
        _Out_ mstring_t**                modulePathOut);

/**
 * @brief
 * @param loadContext
 * @param moduleName
 * @param moduleEntryPointOut
 * @return
 */
oserr_t
PEImageLoadContextModuleEntryPoint(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  mstring_t*                 moduleName,
        _Out_ uintptr_t*                 moduleEntryPointOut);

/**
 * @brief Initializes the PE cache subsystem.
 * @return OS_EOK if successful
 *         OS_EOOM if no memory could be allocated.
 */
oserr_t
PECacheInitialize(void);

/**
 * Frees any resources allocated by the PE cache subsystem.
 */
void
PECacheDestroy(void);

/**
 * @brief
 * @param loadContext
 * @param path
 * @param dependency
 * @return
 */
extern oserr_t
PEImageLoad(
        _In_ struct PEImageLoadContext* loadContext,
        _In_ mstring_t*                 path,
        _In_ bool                       dependency);

/**
 * @brief
 * @param loadContext
 * @param imageKey
 * @param force
 * @return
 */
oserr_t
PEImageUnload(
        _In_ struct PEImageLoadContext* loadContext,
        _In_ void*                      imageKey,
        _In_ bool                       force);

/**
 * @brief
 * @param loadContext
 * @param libraryPath
 * @param imageKey
 * @return
 */
oserr_t
PEImageLoadLibrary(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  mstring_t*                 libraryPath,
        _Out_ void**                     imageKeyOut,
        _Out_ uintptr_t*                 imageEntryPointOut);

/**
 * @brief Finds the address of a function that a loaded image exports by name.
 * @param loadContext Load context of the process that has the image loaded.
 * @param imageKey Name of the image, as PEImageLoadLibrary returned it or as
 *                 the RootModule of the load context.
 * @param functionName Name of the exported function, as a null-terminated string.
 * @param functionAddressOut Receives the address of the function inside the
 *                           process. Set to 0 when the lookup fails.
 * @return OS_EOK when the function was found.
 *         OS_EINVALPARAMS if a parameter is NULL, or no image with that name
 *         is loaded in the load context.
 *         OS_ENOENT if the image does not export a function with that name.
 *         OS_ENOTSUPPORTED if the export is forwarded to another image.
 */
oserr_t
PEImageFindExport(
        _In_  struct PEImageLoadContext* loadContext,
        _In_  void*                      imageKey,
        _In_  const char*                functionName,
        _Out_ uintptr_t*                 functionAddressOut);

/**
 * @brief
 * @param loadContext
 * @param moduleKeys
 * @param moduleCountOut
 * @return
 */
oserr_t
PEModuleKeys(
        _In_  struct PEImageLoadContext* loadContext,
        _Out_ Handle_t*                  moduleKeys,
        _Out_ int*                       moduleCountOut);

/**
 * @brief Lists the entry points of the loaded modules, in the order their
 * initializers must run: a module comes after the modules it depends on, so
 * the main program is the last entry. A module without an entry point is
 * left out.
 * @param loadContext     The load context of the process.
 * @param moduleAddresses Receives the addresses. Must have room for every
 *                        module of the load context.
 * @param moduleCountOut  Receives the number of addresses written.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_EOOM.
 */
oserr_t
PEModuleEntryPoints(
        _In_  struct PEImageLoadContext* loadContext,
        _Out_ uintptr_t*                 moduleAddresses,
        _Out_ int*                       moduleCountOut);

/**
 * @brief Checks the image headers and checksum in a file buffer of the given length.
 * @param buffer
 * @param length
 * @param checksumOut
 * @return
 */
extern oserr_t
PEValidateImageChecksum(
        _In_  uint8_t*  buffer,
        _In_  size_t    length,
        _Out_ uint32_t* checksumOut);

#endif //!__PE_IMAGE_LOADER__
