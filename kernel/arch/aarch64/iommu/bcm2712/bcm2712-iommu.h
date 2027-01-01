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
 * Broadcom BCM2712 IOMMU public internal interfaces.
 */

#ifndef __BCM2712_IOMMU_H__
#define __BCM2712_IOMMU_H__

#include <dma/iommu/backend.h>
#include <dma/iommu/deadline.h>
#include <firmware/dt/devicetree.h>
#include <os/types/dma.h>
#include <spinlock.h>

DECL_STRUCT(BCM2712IommuUnit);

#define BCM2712_IOMMU_MAX_UNITS    8U
#define BCM2712_IOMMU_MAX_CACHES   4U
#define BCM2712_IOMMU_MAX_DEVICES  64U
#define BCM2712_IOMMU_MAX_SIBLINGS 8U

// Initialization state of one shared iommuc cache record.
enum BCM2712IommuCacheState {
    BCM2712IommuCacheEmpty = 0,
    BCM2712IommuCacheReady,
    BCM2712IommuCacheFailed
};

/**
 * @brief Shared BCM2712 IOMMU cache controller (iommuc).
 *
 * Multiple BCM2712 IOMMU units can point to one cache node. Accesses serialize
 * through Lock because flushing writes ENABLE | FLUSH to the shared register.
 */
typedef struct BCM2712IommuCache {
    enum BCM2712IommuCacheState State;
    uint64_t                    RegisterBase;
    uint64_t                    RegisterLength;
    uintptr_t                   Registers;
    Spinlock_t                  Lock;
} BCM2712IommuCache_t;

/**
 * @brief Register window of a sibling unit sharing the same iommuc cache.
 */
typedef struct BCM2712IommuSibling {
    uint64_t RegisterBase;
    uint64_t RegisterLength;
} BCM2712IommuSibling_t;

/**
 * @brief Firmware parameters for one BCM2712 IOMMU unit.
 *
 * IovaOffset is the base device address (aligned to 4 GiB) that inbound bus
 * translation subtracts before addresses reach this unit (for example 64 GiB
 * on iommu5 behind PCIe2). It is zero when consumer addresses reach the unit
 * untranslated.
 */
typedef struct BCM2712IommuDescription {
    uint64_t              RegisterBase;
    uint64_t              RegisterLength;
    uint64_t              IovaOffset;
    BCM2712IommuCache_t*  Cache;
    uint32_t              SiblingCount;
    BCM2712IommuSibling_t Siblings[BCM2712_IOMMU_MAX_SIBLINGS];
} BCM2712IommuDescription_t;

// Discovery status for one DT unit node. Only an Eligible unit is started.
enum BCM2712IommuNodeStatus {
    BCM2712IommuNodeEligible,    // Between 1 and DMA_DOMAIN_MAX_MEMBERS devices share the unit.
    BCM2712IommuNodeSkipped,     // No enabled device uses the unit.
    BCM2712IommuNodeUnsupported, // The unit node, dma-iova-offset, or its bus cannot be used.
    BCM2712IommuNodeManyUsers    // More than DMA_DOMAIN_MAX_MEMBERS enabled devices use the unit,
                                 // which exceeds one kernel DMA domain.
};

/**
 * @brief Discovered unit description paired with its cache index, offset and status.
 */
typedef struct BCM2712IommuDiscoveredUnit {
    enum BCM2712IommuNodeStatus Status;
    uint64_t                    RegisterBase;
    uint64_t                    RegisterLength;
    uint64_t                    IovaOffset;
    uint32_t                    CacheIndex;
    uint32_t                    SiblingCount;
    BCM2712IommuSibling_t       Siblings[BCM2712_IOMMU_MAX_SIBLINGS];
} BCM2712IommuDiscoveredUnit_t;

/**
 * @brief Discovered iommuc cache node from Device Tree.
 */
typedef struct BCM2712IommuDiscoveredCache {
    uint64_t RegisterBase;
    uint64_t RegisterLength;
} BCM2712IommuDiscoveredCache_t;

/**
 * @brief Discovered DMA route for one Device Tree consumer phandle.
 */
typedef struct BCM2712IommuDeviceRoute {
    uint32_t                  Phandle;
    uint32_t                  UnitIndex;
    enum SHMDeviceCachePolicy CachePolicy;
    oserr_t                   Status;
} BCM2712IommuDeviceRoute_t;

/**
 * @brief Complete Device Tree inventory for BCM2712 IOMMUs, caches and routes.
 */
typedef struct BCM2712IommuDiscovery {
    uint32_t                      CacheCount;
    BCM2712IommuDiscoveredCache_t Caches[BCM2712_IOMMU_MAX_CACHES];
    uint32_t                      UnitCount;
    BCM2712IommuDiscoveredUnit_t  Units[BCM2712_IOMMU_MAX_UNITS];
    uint32_t                      DeviceCount;
    BCM2712IommuDeviceRoute_t     Devices[BCM2712_IOMMU_MAX_DEVICES];
} BCM2712IommuDiscovery_t;

/**
 * @brief Maps registers and prepares a shared iommuc cache controller record.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuCacheInitialize(
    _In_ BCM2712IommuCache_t* cache,
    _In_ uint64_t             registerBase,
    _In_ uint64_t             registerLength);

/**
 * @brief Reads the control word of a cache controller without writing it.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuCacheReadCtrl(
    _In_  BCM2712IommuCache_t* cache,
    _Out_ uint32_t*            valueOut);

/**
 * @brief Flushes the shared iommuc cache and waits until FLUSHING clears.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuCacheFlush(
    _In_ BCM2712IommuCache_t*      cache,
    _In_ const DMAIOMMUDeadline_t* deadline);

/**
 * @brief Parses BCM2712 IOMMU units, caches and consumer routes from a tree.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuDiscoverTree(
    _In_  const DeviceTree_t*      tree,
    _Out_ BCM2712IommuDiscovery_t* discoveryOut);

/**
 * @brief Looks up a Device Tree consumer route in a discovery snapshot.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuLookupDevice(
    _In_  const BCM2712IommuDiscovery_t* discovery,
    _In_  uint32_t                       phandle,
    _Out_ uint32_t*                      unitIndexOut,
    _Out_ enum SHMDeviceCachePolicy*     cachePolicyOut);

/**
 * @brief Creates a BCM2712 IOMMU unit and registers its generic DMA backend.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuUnitCreate(
    _In_    const BCM2712IommuDescription_t* description,
    _InOut_ BCM2712IommuUnit_t**             unitOut);

/**
 * @brief Reads hardware ID registers and allocates tables and blocking memory.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuUnitStart(
    _In_ BCM2712IommuUnit_t* unit);

/**
 * @brief Polls CTRL for sticky fault flags and hardware health.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuUnitPoll(
    _In_  BCM2712IommuUnit_t* unit,
    _Out_ DMAIOMMUFault_t*    faults,
    _In_  uint32_t            capacity,
    _Out_ uint32_t*           countOut);

/**
 * @brief Returns the generic DMA backend handle for a BCM2712 IOMMU unit.
 */
KERNELAPI DMAIOMMUUnit_t* KERNELABI
BCM2712IommuUnitGetBackend(
    _In_ BCM2712IommuUnit_t* unit);

/**
 * @brief Releases software resources and table memory for a test unit.
 */
KERNELAPI oserr_t KERNELABI
BCM2712IommuUnitDestroy(
    _InOut_ BCM2712IommuUnit_t** unit);

#endif //!__BCM2712_IOMMU_H__
