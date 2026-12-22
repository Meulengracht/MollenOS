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
 * The packed firmware description of one device node, or of the node and the
 * nodes below it, as drivers receive it through OSIOCTLREQUEST_FIRMWARE_NODE. The layout is described in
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
 * Depth 0 describes the node alone (version 1). Depth 1 to
 * DEVICE_FIRMWARE_NODE_MAX_DEPTH describes the node and the nodes below it
 * down to that many levels (version 2), disabled ones included, with their
 * enabled flag clear. The description is built the same way on every call,
 * so a driver can read it in windows of any size. The bytes from offset up to
 * offset + capacity, or up to the end of the description, are written to
 * buffer.
 *
 * The caller must hold a tree reference during this call.
 *
 * @param tree Parsed firmware tree.
 * @param node Node offset of the device.
 * @param depth Levels below the node to describe, 0 for the node alone.
 * @param offset First description byte to write. Must not be past the end.
 * @param buffer Receives the bytes.
 * @param capacity Room in buffer.
 * @param length Receives the length of the whole description.
 * @param count Receives the number of bytes written to buffer.
 * @return OS_EOK on success. On failure length and count are unchanged, and
 *         buffer may hold part of the window.
 *         OS_ENOENT for a disabled node.
 *         OS_EINVALPARAMS for a missing or malformed node, a malformed node
 *         below it within depth, a missing pointer, a depth above
 *         DEVICE_FIRMWARE_NODE_MAX_DEPTH, or an offset past the end of the
 *         description.
 *         OS_ENOTSUPPORTED when the description is larger than
 *         DEVICE_FIRMWARE_NODE_MAX_LENGTH. Nothing of it is handed out then.
 *         OS_EOOM when the nodes below it cannot be visited.
 */
__EXTERN oserr_t
FdtNodeDescriptionRead(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _In_  uint32_t              depth,
    _In_  uint32_t              offset,
    _Out_ uint8_t*              buffer,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             length,
    _Out_ uint32_t*             count);

/**
 * @brief Called for each node of a device's node set (FdtNodeSetVisit).
 *
 * @param node The node. A temporary record: copy what is needed after the
 *             call. Pointers into the tree stay valid while the caller holds
 *             a tree reference.
 * @param level Levels below the device's own node, 0 for the device's node.
 * @param index Position of the node in the set, the node index of a version 2
 *              description (DeviceFirmwareTreeNodeAt) of the same depth.
 * @param parent Index of the parent node, DEVICE_FIRMWARE_NODE_NO_PARENT for
 *               the device's node.
 * @param context Caller data.
 * @return OS_EOK to go on. Any other value ends the walk, and FdtNodeSetVisit
 *         returns it.
 */
typedef oserr_t
(*FdtNodeSetFn)(
    _In_ const struct FdtResources* node,
    _In_ uint32_t                   level,
    _In_ uint32_t                   index,
    _In_ uint32_t                   parent,
    _In_ void*                      context);

/**
 * @brief Visit the node set of a device: its own node and every node below it
 * down to depth levels, disabled ones included, in firmware order, so a
 * parent always comes before its children.
 *
 * This is the one walk behind a version 2 description, the node index of a
 * GPIO line request and the GPIO lines of a dependency plan, so all three
 * count the nodes the same way. Only nodes inside the device's own subtree
 * are visited. None of them is published as a device of its own: the
 * platform bus publishes only the children of a "simple-bus" node, which has
 * no driver, and the RP1 bus only the direct children of the RP1 node.
 *
 * The caller must hold a tree reference during this call.
 *
 * @param tree Parsed firmware tree.
 * @param node Node offset of the device.
 * @param depth Levels below the node to visit, 0 to
 *              DEVICE_FIRMWARE_NODE_MAX_DEPTH.
 * @param visit Called for each node, see FdtNodeSetFn.
 * @param context Passed to visit.
 * @param nodeCount Receives the number of nodes visited on success. May be
 *                  NULL.
 * @return OS_EOK. OS_EINVALPARAMS for a missing visitor, a depth above
 *         DEVICE_FIRMWARE_NODE_MAX_DEPTH, or a malformed node in the set,
 *         which is logged and ends the walk. The result of visit when it
 *         ends the walk. OS_ENOENT or OS_EOOM when the subtree cannot be
 *         walked.
 */
__EXTERN oserr_t
FdtNodeSetVisit(
    _In_      const struct FdtTree* tree,
    _In_      uint32_t              node,
    _In_      uint32_t              depth,
    _In_      FdtNodeSetFn          visit,
    _In_      void*                 context,
    _Out_Opt_ uint32_t*             nodeCount);

#endif //!__FIRMWARE_NODE_H__
