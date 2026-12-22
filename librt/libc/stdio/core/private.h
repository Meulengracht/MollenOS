/**
 * Copyright 2023, Philip Meulengracht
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
 */

#ifndef __STDIO_PRIVATE_H__
#define __STDIO_PRIVATE_H__

#include <ds/hashtable.h>
#include <internal/_io.h>
#include <os/types/grants.h>

/**
 * @brief Describes one selected descriptor's token and transferable mode flags.
 * The caller must keep the descriptor and attachment unchanged while preparing
 * the snapshot. This function creates no token and adds no references.
 */
oserr_t
CRTPrepareInheritedHandle(
    _In_  const stdio_handle_t* handle,
    _Out_ unsigned int*         flagsOut,
    _Out_ GrantTokenOptions_t*  optionsOut);

/**
 * @brief Checks that a descriptor type is supported and that its mode flags are
 * allowed for that type. A type is supported when it is in the inheritance table.
 * Token scope is not checked here. The kernel limits access through the
 * installed reference.
 */
oserr_t
CRTValidateInheritedDescriptor(
    _In_ unsigned int signature,
    _In_ unsigned int flags);

/**
 * @brief Reconstructs one validated resource from an installed child reference.
 * The caller attaches aliases only after success. A failure requires startup
 * termination to release references not registered locally.
 */
oserr_t
CRTAdoptInheritedHandle(
    _In_  unsigned int signature,
    _In_  uuid_t       reference,
    _Out_ OSHandle_t*  handle);

/**
 * @brief Adds intrinsic stream flags to previously validated descriptor modes.
 */
unsigned int
CRTInheritedLocalFlags(
    _In_ unsigned int signature,
    _In_ unsigned int flags);

/**
 * @brief Looks up the handle of a descriptor without taking a use on it. Only the
 * start-up code may call this: StdioConfigureStandardHandles and
 * CRTReadInheritanceBlock. They run before the process has a second thread, so
 * nobody can close the descriptor and free the handle while it is used. Everybody
 * else must use stdio_handle_acquire. The lookup takes the descriptor table lock,
 * so callers must not hold it.
 *
 * @param iod The io-descriptor to lookup.
 * @return The handle, or NULL if the descriptor is not open.
 */
extern stdio_handle_t*
stdio_handle_get(
    _In_ int iod);

/**
 * @brief Calls a function for every open descriptor. The element is a
 * struct stdio_object_entry.
 *
 * The table lock is held during the whole call. The callback may only read the
 * entry and its handle, and store what it needs in the context. To keep a handle
 * after the call it must take a use, by adding one to Uses. It must not
 * flush, close, log or call any function that takes a descriptor number. Do
 * that work after this function has returned.
 *
 * @param callback Function to call for each entry, in no particular order.
 * @param context Passed on to the callback.
 */
extern void
stdio_handle_enumerate(
    _In_ hashtable_enumfn callback,
    _In_ void*            context);

/**
 * @brief Decides whether stdio_handle_find may return a handle. Called with the
 * table lock held, so the rules for callbacks of stdio_handle_enumerate apply.
 */
typedef bool (*stdio_handle_matchfn)(const stdio_handle_t* handle, unsigned int flags);

/**
 * @brief Finds the open descriptor with the lowest number above after that
 * matches, and takes a use on its handle. With the number of the last result as
 * after, repeated calls visit every descriptor at most once, also while others
 * open and close descriptors. The caller must not hold the table lock.
 *
 * @param after Number to start above. Use -1 for the first descriptor.
 * @param match Function that says whether a handle matches.
 * @param flags Passed on to match.
 * @return The handle, or NULL if there is none. Give the use back with
 *         stdio_handle_release.
 */
extern stdio_handle_t*
stdio_handle_find(
    _In_ int                  after,
    _In_ stdio_handle_matchfn match,
    _In_ unsigned int         flags);

/**
 * @brief Converts a signature to their respective implementation
 * operations.
 * @param signature The signature of the stdio operations.
 * @return A pointer to operations.
 */
stdio_ops_t*
CRTSignatureOps(
        _In_ unsigned int signature);

#endif //!__STDIO_PRIVATE_H__
