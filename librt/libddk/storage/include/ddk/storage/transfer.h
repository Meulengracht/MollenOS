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
 * Sector transfers between an SHM buffer and a storage driver. filed and the
 * filesystem modules send them with StorageTransfer, and a storage driver
 * attaches to the buffer of a request with StorageAttachTransfer. StorageFlush
 * asks a storage driver to make the writes it has completed durable.
 */

#ifndef __DDK_STORAGE_TRANSFER_H__
#define __DDK_STORAGE_TRANSFER_H__

#include <ddk/ddkdefs.h>
#include <os/convert/grants.h>
#include <os/shm.h>

_CODE_BEGIN

/**
 * @brief Transfers a range of a local SHM buffer to or from a storage device.
 * A temporary grant token is created for the range, and the sector size comes
 * from the cached device geometry. The driver checks the sector size and byte
 * length again on its side.
 * When the driver answers OS_EBUSY, the transfer is sent again every 20 ms,
 * at most 50 times, with a new grant token each time. OS_EBUSY is returned
 * if the driver is still busy after that. Must be called from a usched job,
 * as the wait between attempts puts the job to sleep.
 */
DDKDECL(oserr_t,
StorageTransfer(
    _In_  uuid_t              driverID,
    _In_  uuid_t              deviceID,
    _In_  uuid_t              bufferID,
    _In_  size_t              offset,
    _In_  const UInteger64_t* sector,
    _In_  size_t              sectorSize,
    _In_  size_t              count,
    _In_  bool                write,
    _Out_ size_t*             completed));

/**
 * @brief Asks a storage driver to store its completed writes on non-volatile
 * media (ctt_storage flush).
 * On OS_EOK, every write that the driver answered before it received the
 * flush is stored on non-volatile media. Writes that are still in progress are
 * not covered, so the caller must wait for the answers of the writes it wants
 * stored first. When the driver answers OS_EBUSY, the flush is sent again
 * every 20 ms, at most 50 times, the same way as StorageTransfer. OS_EBUSY is
 * returned if the driver is still busy after that. Must be called from a
 * usched job, as the wait between attempts puts the job to sleep.
 *
 * @param driverID Handle of the storage driver.
 * @param deviceID Device ID of the disk, as given by the driver.
 * @return OS_EOK when the writes are stored. The driver's error, for example
 *         OS_ENOENT for an unknown or removed disk, OS_EUNKNOWN when the
 *         request could not be sent, or OS_EPROTOCOL when the answer could
 *         not be read.
 */
DDKDECL(oserr_t,
StorageFlush(
    _In_ uuid_t driverID,
    _In_ uuid_t deviceID));

/**
 * @brief Validates a decoded storage request and attaches to its restricted buffer.
 * buffer must be an empty handle on entry. The driver can release it once it has
 * set up its own mapping or reference to the memory, or once CPU access is done.
 */
static inline oserr_t
StorageAttachTransfer(
    _In_  const struct sys_shm_transfer* description,
    _In_  size_t                         sectorSize,
    _In_  size_t                         count,
    _In_  bool                           write,
    _Out_ OSHandle_t*                    buffer,
    _Out_ size_t*                        offsetOut)
{
    SHMTransfer_t transfer;
    unsigned int  scope = write ? GrantTokenScopeRead : GrantTokenScopeWrite;
    size_t        length;
    oserr_t       status;

    status = __FromSysSHMTransfer(description, &transfer);
    if (status != OS_EOK) {
        return status;
    }
    
    if (sectorSize == 0 || count == 0 || count > UINT32_MAX / sectorSize) {
        return OS_EINVALPARAMS;
    }
    
    length = __SHMTransferLength(&transfer);
    if (length != count * sectorSize) {
        return OS_EINVALPARAMS;
    }

    status = __SHMTransferAttach(&transfer, scope, buffer);
    if (status == OS_EOK) {
        *offsetOut = transfer.RelativeOffset;
    }
    return status;
}

_CODE_END
#endif //!__DDK_STORAGE_TRANSFER_H__
