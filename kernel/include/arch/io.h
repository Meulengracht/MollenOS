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
 * Direct I/O Interface
 * - Architecture glue for raw port/MMIO access and per-space port permissions.
 */

#ifndef __VALI_ARCH_IO_H__
#define __VALI_ARCH_IO_H__

#include <os/osdefs.h>
#include <memoryspace.h>
#include <deviceio.h>

/**
 * @brief Reads a value from a raw hardware I/O source.
 *
 * Accepted widths are 1, 2, 4, or 8 bytes.
 *
 * @param type     I/O access type (port or MMIO).
 * @param address  Port number or mapped virtual address.
 * @param width    Transfer width in bytes.
 * @param valueOut Receives the read value.
 * @return OS_EOK on success, or an error code for invalid type or width.
 */
KERNELAPI oserr_t KERNELABI
ArchIoRead(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        valueOut);

/**
 * @brief Writes a value to a raw hardware I/O source.
 *
 * Accepted widths are 1, 2, 4, or 8 bytes.
 *
 * @param type    I/O access type (port or MMIO).
 * @param address Port number or mapped virtual address.
 * @param width   Transfer width in bytes.
 * @param value   Value to write.
 * @return OS_EOK on success, or an error code for invalid type or width.
 */
KERNELAPI oserr_t KERNELABI
ArchIoWrite(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value);

/**
 * @brief Enables or disables direct I/O port access for a memory space.
 *
 * @param coreId      Target processor core ID.
 * @param memorySpace Memory space whose permission bitmap is updated.
 * @param port        Port number.
 * @param enable      Non-zero to allow access, 0 to revoke access.
 * @return OS_EOK on success, or OS_ENOTSUPPORTED if the architecture has no I/O ports.
 */
KERNELAPI oserr_t KERNELABI
ArchIoSetAccess(
    _In_ uuid_t         coreId,
    _In_ MemorySpace_t* memorySpace,
    _In_ uint16_t       port,
    _In_ int            enable);

#endif //!__VALI_ARCH_IO_H__
