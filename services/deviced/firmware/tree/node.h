/**
 * Copyright 2026, Philip Meulengracht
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
 * The packed firmware description of one device node, as drivers receive it
 * through OSIOCTLREQUEST_FIRMWARE_NODE. The layout is described in
 * ddk/devices/firmware-node.h. Everything here reads the device tree only. No
 * hardware is touched, and no binding is decoded.
 */

#ifndef __FIRMWARE_NODE_H__
#define __FIRMWARE_NODE_H__

#include <firmware/tree/tree.h>
#include <ddk/devices/firmware-node.h>

/**
 * @brief Write one window of the description of a node.
 *
 * The description is built the same way on every call, so a driver can read
 * it in windows of any size. The bytes from offset up to offset + capacity,
 * or up to the end of the description, are written to buffer.
 *
 * The caller must hold a tree reference during this call.
 *
 * @param tree Parsed firmware tree.
 * @param node Node offset of the device.
 * @param offset First description byte to write. Must not be past the end.
 * @param buffer Receives the bytes.
 * @param capacity Room in buffer.
 * @param length Receives the length of the whole description.
 * @param count Receives the number of bytes written to buffer.
 * @return OS_EOK on success. On failure length and count are unchanged, and
 *         buffer may hold part of the window.
 *         OS_ENOENT for a disabled node.
 *         OS_EINVALPARAMS for a missing or malformed node, a missing pointer,
 *         or an offset past the end of the description.
 *         OS_ENOTSUPPORTED when the description is larger than
 *         DEVICE_FIRMWARE_NODE_MAX_LENGTH.
 *         OS_EOOM when the children cannot be visited.
 */
__EXTERN oserr_t
FdtNodeDescriptionRead(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _In_  uint32_t              offset,
    _Out_ uint8_t*              buffer,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             length,
    _Out_ uint32_t*             count);

#endif //!__FIRMWARE_NODE_H__
