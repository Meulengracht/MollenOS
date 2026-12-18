/**
 * Copyright, Philip Meulengracht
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
 * Return of external storage to its backend.
 *
 * External storage wraps memory that belongs to a backend, for example an
 * adapter receive buffer (see NetPacketImport). When the last packet that uses
 * it is released, the storage waits here until the backend has taken the memory
 * back. The packet layer never calls the backend. The caller takes one pending
 * return at a time, performs it and reports the outcome.
 */

#ifndef __NETD_PACKET_STORAGE_H__
#define __NETD_PACKET_STORAGE_H__

#include "packet.h"

/**
 * @brief Describes one external storage return that the backend must perform.
 */
typedef struct NetStorageReturn {
    // Storage and Generation identify the record when reporting the outcome.
    uint32_t Storage;
    uint64_t Generation;
    // The opaque value given to NetPacketImport.
    uint64_t Key;
    // The number of earlier attempts that failed.
    uint32_t Attempts;
} NetStorageReturn_t;

/**
 * @brief Selects the oldest external storage whose return is due and marks it
 * as being returned. The caller then performs the return to the backend and
 * reports the outcome with exactly one of NetStorageCompleteReturn,
 * NetStorageRetryReturn or NetStorageFailReturn. Nothing is selected twice
 * in the meantime. Release of packets never calls the backend.
 *
 * @param now Current monotonic time in nanoseconds. Returns scheduled for a
 *        later retry are skipped until then, and the oldest due one is taken.
 * @return OS_EOK with returnOut filled in, or OS_ENOENT if nothing is due.
 */
__EXTERN oserr_t
NetStorageNextReturn(
    _In_  NetPacketContext_t* context,
    _In_  uint64_t            now,
    _Out_ NetStorageReturn_t* returnOut);

/**
 * @brief Reports that the backend accepted the return. The external record is
 * freed and its resource charge is removed.
 */
__EXTERN oserr_t
NetStorageCompleteReturn(
    _In_ NetPacketContext_t*        context,
    _In_ const NetStorageReturn_t*  ret);

/**
 * @brief Reports a temporary backend failure. The record keeps its charge and
 * is offered again by NetStorageNextReturn once now reaches retryAt.
 */
__EXTERN oserr_t
NetStorageRetryReturn(
    _In_ NetPacketContext_t*        context,
    _In_ const NetStorageReturn_t*  ret,
    _In_ uint64_t                   retryAt);

/**
 * @brief Reports a failure that retrying cannot fix. The record is kept, with
 * its charge, in the RETURN_FAILED state so that it stays visible and is never
 * reused or freed.
 */
__EXTERN oserr_t
NetStorageFailReturn(
    _In_ NetPacketContext_t*        context,
    _In_ const NetStorageReturn_t*  ret);

/**
 * @brief Reports when the next external return becomes due.
 *
 * @param deadlineOut Receives the earliest retry time of all pending returns,
 *        which is zero for a return that never failed. Not written when
 *        OS_ENOENT is returned.
 * @return OS_EOK, or OS_ENOENT if no return is pending.
 */
__EXTERN oserr_t
NetStorageGetReturnDeadline(
    _In_  NetPacketContext_t* context,
    _Out_ uint64_t*           deadlineOut);

#endif //!__NETD_PACKET_STORAGE_H__
