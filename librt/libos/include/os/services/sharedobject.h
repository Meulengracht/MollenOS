/**
 * Copyright 2019, Philip Meulengracht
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
 *
 *
 * DLL Service Definitions & Structures
 * - This header describes the base library-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __OS_SERVICES_SHAREDOBJECT_H__
#define __OS_SERVICES_SHAREDOBJECT_H__

#include <os/osdefs.h>

_CODE_BEGIN

/**
 * @brief Load a shared object given a path which must exists otherwise NULL is returned
 * @param library Path of the shared object to load. NULL or an empty path
 *                gives HANDLE_GLOBAL, the program's own image.
 * @return A shared object handle, or NULL (HANDLE_INVALID) with errno set if
 *         loading fails: ENOENT if no file with that path was found, ENOMEM if
 *         memory ran out, or the errno value of the process service's status.
 */
CRTDECL(Handle_t,
OSLibraryLoad(
        _In_ const char* library));

/**
 * @brief Load a function-address given an shared object handle and a function name,
 * function must exist otherwise null is returned
 * @param handle Shared object handle from OSLibraryLoad. HANDLE_GLOBAL looks
 *               in the program's own image and needs no loaded library.
 * @param function Function name to look up.
 * @return The function address, or NULL with errno set:
 *         ENOENT if the shared object does not export the function.
 *         EINVAL if handle is HANDLE_INVALID, function is NULL, or the
 *         process service knows no shared object for the handle.
 *         ENOTSUP if the export is forwarded to another shared object.
 *         ENOSYS if handle is not HANDLE_GLOBAL and no library was loaded yet.
 */
CRTDECL(void*,
OSLibraryLookupFunction(
        _In_ Handle_t    handle,
        _In_ const char* function));

/**
 * @brief Unloads a valid shared object handle
 * @param handle Shared object handle to unload.
 * @return OS_EOK on success; otherwise, an error code.
 */
CRTDECL(oserr_t,
OSLibraryUnload(
        _In_ Handle_t handle));

_CODE_END

#endif //!__OS_SERVICES_SHAREDOBJECT_H__
