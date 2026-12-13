/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * IO Space Interface
 * - Contains the shared kernel io space interface
 *   that all sub-layers / architectures must conform to
 */

#ifndef __VALI_IOSPACE_H__
#define __VALI_IOSPACE_H__

#include <os/types/deviceio.h>
#include <os/volatile.h>
#include <os/osdefs.h>

/* RegisterSystemDeviceIo
 * Registers a new device memory io with the operating system. If this memory range
 * overlaps any existing io range, this request will be denied by the system. */
KERNELAPI oserr_t KERNELABI
RegisterSystemDeviceIo(
    _In_ DeviceIo_t* ioSpace);

/**
 * @brief Removes a registration made by RegisterSystemDeviceIo and destroys
 * its handle.
 *
 * The range is taken out of the registry before this call returns, so the
 * same range can be registered again at once. A range that is still acquired
 * stays registered, as its mapping still exists. The handle's own cleanup runs
 * later and only frees what is left.
 *
 * @param id The handle of the registration. The caller must hold it.
 * @return OS_EOK, OS_ENOENT if the caller holds no such handle, or the error
 *         of destroying the handle.
 */
KERNELAPI oserr_t KERNELABI
DestroySystemDeviceIo(
    _In_ uuid_t id);

/* AcquireSystemDeviceIo
 * Tries to claim a given io-space, only one driver can claim a single io-space 
 * at a time, to avoid two drivers using the same device */
KERNELAPI oserr_t KERNELABI
AcquireSystemDeviceIo(
    _In_ DeviceIo_t* devIO);

/* ReleaseSystemDeviceIo
 * Tries to release a given io-space, only one driver can claim a single io-space 
 * at a time, to avoid two drivers using the same device */
KERNELAPI oserr_t KERNELABI
ReleaseSystemDeviceIo(
    _In_ DeviceIo_t* devIO);

/**
 * @brief Map a bounded alias of a registered MMIO region in the current space.
 *
 * The caller keeps the registration alive. The exclusive driver claim is not
 * changed. The resulting device mapping can be released with MemorySpaceUnmap.
 * @param id Registered memory I/O identifier.
 * @param offset Byte offset in the region.
 * @param length Nonzero byte length.
 * @param mappingOut Receives the mapped address, including its page offset.
 * @return OS_EOK on success or a validation/mapping error.
 */
KERNELAPI oserr_t KERNELABI
MapSystemDeviceIo(
    _In_  uuid_t     id,
    _In_  size_t     offset,
    _In_  size_t     length,
    _Out_ uintptr_t* mappingOut);

/* AcquireKernelSystemDeviceIo
 * Creates a kernel mapped copy of the passed device-io. This can then be released
 * and cleaned up by the opposite call. */
KERNELAPI oserr_t KERNELABI
CreateKernelSystemDeviceIo(
    _In_  DeviceIo_t*  sourceIoSpace,
    _Out_ DeviceIo_t** systemIoSpace);

/* ReleaseKernelSystemDeviceIo 
 * Releases the kernel mapped copy of the passed device-io. */
KERNELAPI oserr_t KERNELABI
ReleaseKernelSystemDeviceIo(
    _In_ DeviceIo_t* systemIoSpace);

/* ValidateDeviceIoMemoryAddress (@interrupt_context)
 * Tries to validate the given virtual address by 
 * checking if any process has an active io-space
 * that involves that virtual address */
KERNELAPI uintptr_t KERNELABI
ValidateDeviceIoMemoryAddress(
    _In_ uintptr_t Address);

#endif //!__VALI_IOSPACE_H__
