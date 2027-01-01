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
 * Device Tree DMA helpers for deviced firmware parsing
 * Connects deviced's parsed FdtResources and FdtPciHost records to the shared
 * DMA decoder and composer in librt/libfdt.
 */

#ifndef __FIRMWARE_DMA_H__
#define __FIRMWARE_DMA_H__

#include <dma-types.h>

struct FdtPciHost;
struct FdtResources;
struct FdtTree;

/**
 * @brief Read and decode one bus's dma-ranges property from its parsed record.
 *
 * Wraps FdtDmaDecode with logging: passes the bus's raw dma-ranges bytes and
 * cell sizes, then prints the exact node offset and fault reason if decoding
 * fails. Keeps missing and empty properties distinct so callers can tell
 * "no route" apart from "1:1 pass-through".
 *
 * @param bus          Parsed bus record with raw dma-ranges bytes and cell sizes.
 * @param childFormat  Address encoding used by devices below this bus.
 * @param parentFormat Address encoding used on this bus's parent.
 * @param windows      Receives the decoded windows on success. Unchanged on error.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL arguments or invalid
 *         windows, or OS_ENOTSUPPORTED for unsupported formats or counts.
 */
oserr_t
FdtDecodeDmaRanges(
    _In_  const struct FdtResources* bus,
    _In_  enum FdtDmaAddressFormat   childFormat,
    _In_  enum FdtDmaAddressFormat   parentFormat,
    _Out_ FdtDmaBusWindows_t*        windows);

/**
 * @brief Copy a node's DMA-relevant facts into the shared FdtDmaNode_t struct.
 *
 * The Compatible pointer still refers to bytes inside the caller's parsed
 * tree, so keep that tree alive while reading @p description.
 *
 * @param node        Parsed node to inspect.
 * @param parent      Parsed parent of @p node, or NULL if @p node is the root.
 * @param description Receives the filled node summary.
 */
void
FdtDescribeDmaNode(
    _In_  const struct FdtResources* node,
    _In_  const struct FdtResources* parent,
    _Out_ FdtDmaNode_t*              description);

/**
 * @brief Extract sorted RAM DMA ranges from a parsed PCI host description.
 *
 * PCI hosts can have windows to RAM, windows to other PCI devices (peer), and
 * windows to interrupt write targets (MSI). This validates every window first
 * so overlaps between RAM and peer or MSI addresses are caught early. After
 * validation, only RAM windows are kept and sorted by device address. Exact
 * byte lengths are preserved instead of rounding up to hardware alignments, so
 * adjacent unmapped memory is never treated as usable.
 *
 * @param host Decoded PCI host record. Hardware setup is not required or checked.
 * @param map  Receives sorted RAM ranges on success. Unchanged on error.
 * @return OS_EOK on success, OS_ENOENT when no RAM window exists,
 *         OS_EINVALPARAMS for NULL arguments or overlapping/invalid windows,
 *         or OS_ENOTSUPPORTED for unsupported flags or too many windows.
 */
oserr_t
FdtPciDmaMap(
    _In_  const struct FdtPciHost* host,
    _Out_ FdtDmaMap_t*             map);

/**
 * @brief Find all RAM ranges a platform device can reach over direct DMA.
 *
 * The caller must hold a tree reference during this call. Starts from enabled
 * physical RAM nodes in the Device Tree, then applies every parent bus's
 * dma-ranges from the root down toward the device. Every bus below the root
 * needs a dma-ranges property (an empty property passes addresses through
 * unchanged). A missing property means the bus gives no DMA route, as the
 * Device Tree specification says for "ranges". Board rules in libfdt
 * (FdtDmaBoardRoute) are the only exception. Today one exists: the BCM2712
 * peripheral bus (/soc@107c000000) omits dma-ranges and its devices get a
 * pass-through route below 4 GiB (below 1 GiB for the VideoCore mailbox). Other missing routes, PCI buses, and
 * IOMMU-translated devices are unsupported.
 *
 * Returns address intervals only. Buffer allocation, enabling device DMA,
 * and CPU cache flushes are handled separately by the caller.
 *
 * @param tree Parsed firmware tree with a reference held by the caller.
 * @param node Structure offset of the DMA-capable device.
 * @param map  Receives reachable RAM ranges on success. Unchanged on failure.
 * @return OS_EOK on success, OS_ENOENT if disabled or no RAM is reachable,
 *         or an error if the path is malformed or unsupported.
 */
oserr_t
FdtPlatformDma(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _Out_ FdtDmaMap_t*          map);

/**
 * @brief Query whether a platform node uses an IOMMU translation path.
 *
 * Checks only @p node itself for "iommus" or "iommu-map". Nodes without either
 * property return OS_ENOENT so callers fall through to FdtPlatformDma for
 * direct DMA path validation and range collection.
 *
 * @param tree           Parsed firmware tree with a reference held by the caller.
 * @param node           Structure offset of the platform device node.
 * @param phandleOut     Receives the node's phandle on success.
 * @param cachePolicyOut Receives coherent or non-coherent policy on success.
 * @return OS_EOK if @p node uses an IOMMU route, OS_ENOENT if @p node has no
 *         IOMMU property or is disabled, OS_EINVALPARAMS for invalid input or a
 *         malformed node, or OS_ENOTSUPPORTED if the translated route cannot be used.
 */
oserr_t
FdtPlatformTranslatedDma(
    _In_  const struct FdtTree*  tree,
    _In_  uint32_t               node,
    _Out_ uint32_t*              phandleOut,
    _Out_ enum DmDmaCachePolicy* cachePolicyOut);

/**
 * @brief Return the phandle of the single-domain IOMMU serving a platform node.
 *
 * Checks that @p node carries a single-cell "iommus" property referencing an
 * enabled, well-formed Device Tree node with "#iommu-cells = <0>". Devices
 * that share such an IOMMU cannot be isolated from one another and must be
 * placed in one DMA domain.
 *
 * @param tree            Parsed firmware tree with a reference held by the caller.
 * @param node            Structure offset of the platform device node.
 * @param iommuPhandleOut Receives the target IOMMU phandle on OS_EOK, or 0 otherwise.
 * @return OS_EOK when @p node belongs to an "#iommu-cells = <0>" IOMMU group,
 *         OS_ENOENT when "iommus" is absent, multi-cell, or refers to a node
 *         without "#iommu-cells = <0>", OS_EINVALPARAMS for NULL inputs, or
 *         OS_ENOTSUPPORTED when the phandle or target IOMMU node is invalid or disabled.
 */
oserr_t
FdtPlatformIommuGroup(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _Out_ uint32_t*             iommuPhandleOut);

/**
 * @brief Insert another device into a DMA description's sorted OtherMembers list.
 *
 * Keeps OtherMembers ordered by ascending RequesterId and rejects duplicates
 * (by DeviceId or RequesterId), self entries, invalid IDs, or overflow beyond
 * DM_DMA_MAX_OTHER_MEMBERS.
 *
 * @param description Description whose OtherMembers list is updated.
 * @param selfDevice  Registry ID of the described device itself.
 * @param peerDevice  Registry ID of the sibling sharing the same IOMMU unit.
 * @param peerPhandle Device Tree phandle of the sibling node.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL or duplicate/invalid IDs,
 *         or OS_ENOTSUPPORTED when the group exceeds DM_DMA_MAX_OTHER_MEMBERS.
 */
oserr_t
FdtPlatformAddGroupMember(
    _InOut_ DmDmaDescription_t* description,
    _In_    uuid_t              selfDevice,
    _In_    uuid_t              peerDevice,
    _In_    uint32_t            peerPhandle);

#endif
