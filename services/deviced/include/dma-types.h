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
 *
 * Shared DMA range, cache policy, and device description types used inside deviced.
 */

#ifndef __DEVICED_DMA_TYPES_H__
#define __DEVICED_DMA_TYPES_H__

#include <os/osdefs.h>
#include <os/types/pci_window.h>

#include <fdt/dma.h>

// Deviced uses this map type for every bus, including buses with no device tree.
typedef FdtDmaMap_t DmDmaMap_t;

#define DM_DMA_MAX_RANGES FDT_DMA_MAX_RANGES

// Most memory windows of one PCI root that a translated route carries. A PCI
// root normally has two to four memory windows. A root with more gets no
// translated DMA, because a shorter list would leave ranges in use.
#define DM_DMA_MAX_ROOT_WINDOWS 16U

enum DmDmaCachePolicy {
    // Cached RAM cannot be used for DMA yet because the bus does not know
    // whether the device sees data still sitting in CPU caches.
    DmDmaCacheUnknown,
    // The device reads main RAM directly and skips CPU caches. Software has to
    // flush CPU caches before the device reads a buffer, and invalidate CPU
    // caches before the CPU reads what the device wrote.
    DmDmaCacheNonCoherent,
    // Hardware keeps CPU caches in sync with device DMA, so software skips
    // manual cache flushes. Bus code should pick this only after checking every
    // bridge and bus hop between the device and memory.
    DmDmaCacheCoherent
};

/**
 * @brief How the DMA of a device reaches memory.
 * The zero value is direct, so a bus that never sets the kind describes a
 * direct route.
 */
enum DmDmaRouteKind {
    // Device addresses go to memory without an IOMMU. The ranges in Map list
    // which device addresses reach which CPU physical addresses.
    DmDmaRouteKindDirect,
    // Device addresses pass an IOMMU unit, which translates them through a DMA
    // domain. The kernel chooses the addresses, so the description has no
    // ranges. RequesterKind, Segment and RequesterId name the device to the IOMMU.
    DmDmaRouteKindTranslated
};

/**
 * @brief Identifies what kind of firmware requester ID a translated route carries.
 */
enum DmDmaRequesterKind {
    // PCI requester identified by Segment and BDF RequesterId.
    DmDmaRequesterPci,
    // Device Tree platform requester identified by its node phandle (Segment 0).
    DmDmaRequesterDeviceTree
};

/**
 * @brief Complete DMA setup for one device.
 *
 * Identifies the device (DeviceId), its parent DMA host or IOMMU controller
 * (HostId), how its DMA reaches memory (RouteKind), the highest address the
 * device can target (AddressLimit), cache synchronization rules (CachePolicy),
 * and the reachable RAM ranges (Map).
 *
 * A direct route has at least one range in Map and leaves Segment,
 * RequesterId and RootWindowCount at 0. A translated PCI route has no ranges,
 * sets RequesterKind to DmDmaRequesterPci, places the PCI segment group in
 * Segment and the BDF requester ID in RequesterId, and copies the memory
 * windows of its PCI root into RootWindows. A translated Device Tree route
 * has no ranges or root windows, sets RequesterKind to
 * DmDmaRequesterDeviceTree, leaves Segment at 0, and places the node phandle
 * in RequesterId.
 */
typedef struct DmDmaDescription {
    uuid_t                  DeviceId;
    uuid_t                  HostId;
    enum DmDmaRouteKind     RouteKind;
    enum DmDmaRequesterKind RequesterKind;
    uint32_t                Segment;
    uint32_t                RequesterId;
    uint64_t                AddressLimit;
    enum DmDmaCachePolicy   CachePolicy;
    DmDmaMap_t              Map;
    uint32_t                RootWindowCount;
    struct PciAddressWindow RootWindows[DM_DMA_MAX_ROOT_WINDOWS];
} DmDmaDescription_t;

#endif //!__DEVICED_DMA_TYPES_H__
