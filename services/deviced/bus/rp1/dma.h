/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

#ifndef __DEVICED_RP1_DMA_H__
#define __DEVICED_RP1_DMA_H__

#include <bus/pci/dma.h>

struct FdtPciHost;
struct PciDevice;
struct Rp1Child;

/**
 * @brief Describe a child DMA path through its existing RP1 PCI attachment.
 *
 * The child must belong to the parent's RP1 inventory so that its firmware
 * mappings are combined with the correct PCI host's configured address ranges.
 * The call reads the existing objects without extending their lifetime or
 * creating DMA access permissions.
 *
 * @param parent Live PCI device with an RP1 attachment. Its owner must exclude
 *               reset, removal and host destruction while using the description.
 * @param childNode Firmware node offset from this attachment's child inventory.
 * @param description Copied ranges using RP1 device addresses and the PCI host
 *                    identity. Unchanged on failure. The cache policy requires
 *                    software cache maintenance, or remains unknown if the host
 *                    cannot report its cache requirements.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL parent or output,
 *         OS_ENOENT for a child outside this inventory,
 *         OS_ENOTSUPPORTED for a missing attachment or unsupported DMA path,
 *         or a host-query/firmware error. Success does not clear DMA pending,
 *         allocate buffers, establish installed RAM size or enable the device.
 */
__EXTERN oserr_t
Rp1GetDmaDescription(
    _In_  const struct PciDevice*   parent,
    _In_  uint32_t                  childNode,
    _Out_ struct PciDmaDescription* description);

/**
 * @brief Query whether an RP1 child node uses a valid translated IOMMU route.
 *
 * Returns OS_EOK only when both FdtPlatformTranslatedDma and
 * FdtPlatformIommuGroup succeed on @p childNode, meaning it references an
 * enabled "#iommu-cells = <0>" IOMMU such as BCM2712 iommu5.
 *
 * @param host      Firmware PCI host record owning the RP1 device tree.
 * @param childNode Structure offset of the RP1 child node.
 * @return OS_EOK for a valid translated RP1 child, OS_ENOENT when it has no
 *         IOMMU property, or an error for malformed/unsupported properties.
 */
__EXTERN oserr_t
Rp1ChildHasTranslatedDma(
    _In_ const struct FdtPciHost* host,
    _In_ uint32_t                 childNode);

/**
 * @brief Describe translated DMA for an RP1 child behind a shared IOMMU.
 *
 * Collects all sibling children on the same RP1 bus referencing the same
 * "#iommu-cells = <0>" IOMMU phandle so they share one DMA domain.
 *
 * @param child       RP1 child device to describe.
 * @param description Receives the translated DMA description on success.
 * @return OS_EOK on success, OS_ENOENT when the child has no IOMMU route,
 *         OS_EBUSY when the parent or a sibling lacks a registry ID, or an
 *         error for malformed/unsupported group properties.
 */
__EXTERN oserr_t
Rp1DescribeTranslatedDma(
    _In_  const struct Rp1Child* child,
    _Out_ DmDmaDescription_t*    description);

#endif
