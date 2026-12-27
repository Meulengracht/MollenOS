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
 * Internal DMA address-space and mapping structures private to
 * kernel/memory/dma/space/. Callers in kernel/memory/dma/ include
 * space/translated.h instead.
 */

#ifndef __DMA_SPACE_PRIVATE_H__
#define __DMA_SPACE_PRIVATE_H__

#include <stdatomic.h>

#include "translated.h"

enum DMAAddressSpaceMode {
    DMAAddressSpaceDirect,
    DMAAddressSpaceTranslated
};

/**
 * @brief The rules for turning buffer memory into device addresses.
 *
 * One device context and all of its mappings share a space. Each live mapping
 * holds its own reference. The mode and its data never change after creation.
 * For a direct space, the ranges are stored at the end of this same heap
 * allocation. For a translated space, Granularity and PhysicalLimit cache the
 * immutable unit limits at creation so getters never fall back to error
 * sentinels. The per-device address limit is kept by the caller, not here.
 */
struct DMAAddressSpace {
    // The ranges are stored right after this struct, so the struct itself must
    // be aligned for them. On i386 pointer alignment alone could leave that
    // array misaligned.
    _Alignas(struct SHMDeviceRange)
    _Atomic(unsigned int)    References;
    enum DMAAddressSpaceMode Mode;
    union {
        struct {
            uint32_t               Count;
            struct SHMDeviceRange* Ranges;
        } Direct;
        struct {
            DMAIOMMUUnit_t*     Unit;
            DMAIOVAAllocator_t* Allocator;
            void*               BackendSpace;
            uint64_t            Granularity;
            uint64_t            PhysicalLimit;
        } Translated;
    };
};

enum DMAAddressMappingState {
    DMAAddressMappingPrepared,
    DMAAddressMappingInstallStarted,
    DMAAddressMappingInstalled,
    DMAAddressMappingRemoving,
    DMAAddressMappingRemoved
};

typedef struct DMATranslatedMapping DMATranslatedMapping_t;

/**
 * @brief Device segments and a reference to the address space they were built from.
 *
 * The Segments array does not change after preparation. State records how far
 * installation or removal has got. Direction records whether the device may
 * read, write or both. Direct DMA cannot enforce this in hardware. Translated
 * is NULL for direct mappings. Otherwise it holds the IOVA range, if the
 * mapping took one from the allocator, and the backend data. The caller keeps
 * the physical pages allocated until release succeeds. The caller must not make
 * calls on the same mapping at the same time from different threads.
 */
struct DMAAddressMapping {
    DMAAddressSpace_t*          Space;
    enum DMAAddressMappingState State;
    enum DMADirection           Direction;
    uint32_t                    SegmentCount;
    DMATranslatedMapping_t*     Translated;
    struct DMASegment           Segments[];
};

/**
 * @brief Build the segments for a direct space, once the common code has checked the arguments.
 *
 * The common code adds the mapping's space reference before calling this and
 * drops it if this fails. This function never changes the reference count. The
 * output pointer must be NULL on entry and is unchanged on error.
 */
KERNELAPI oserr_t KERNELABI
DMADirectMappingPrepare(
    _In_    DMAAddressSpace_t*               space,
    _In_    const SHMSG_t*                   extents,
    _In_    int                              extentCount,
    _In_    uint64_t                         addressLimit,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _InOut_ DMAAddressMapping_t**            mappingOut);

/**
 * @brief Reserves one range of device addresses and prepares the backend mapping.
 *
 * Follows the same reference and output rules as DMADirectMappingPrepare, and
 * copies the extents. kind is what every page of the extents holds.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedMappingPrepare(
    _In_    DMAAddressSpace_t*               space,
    _In_    const SHMSG_t*                   extents,
    _In_    int                              extentCount,
    _In_    uint64_t                         addressLimit,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _In_    enum DMAIOMMUPageKind            kind,
    _InOut_ DMAAddressMapping_t**            mappingOut);

/**
 * @brief Prepares a mapping whose device address equals the physical address of its one extent.
 *
 * The address allocator of the space is only asked whether it could hand the
 * range out, and nothing is taken from it. The device may read and write.
 * Called by DMAAddressMappingPrepareFixed only.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedMappingPrepareFixed(
    _In_    DMAAddressSpace_t*    space,
    _In_    const SHMSG_t*        extent,
    _In_    enum DMAIOMMUPageKind kind,
    _InOut_ DMAAddressMapping_t** mappingOut);

/**
 * @brief Installs the mapping once. Checks the unit's health while holding its mutex and updates State.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedMappingInstall(
    _In_ DMAAddressMapping_t* mapping);

/**
 * @brief Finish removing the mapping and free its translated data on success.
 *
 * The common code then frees the mapping itself and drops its space reference.
 * On error, all unfinished work and the reserved IOVA range stay in place so
 * the caller can retry. A fixed mapping has no IOVA range to give back.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedMappingRelease(
    _In_ DMAAddressMapping_t* mapping);

/**
 * @brief Count device segments or write them into a caller-supplied array.
 *
 * A device segment is a run of bytes with consecutive device addresses, so the
 * device can transfer it as one block. This splits the physical ranges where
 * the device address jumps, and merges pieces that line up.
 *
 * Call it twice. First pass NULL for segmentsOut to get the count, then call
 * again with an array that has room for that many entries. Both calls must get
 * the same inputs. Callers use this when creating direct mappings and when
 * checking segment alignment. The caller must check the pointers and
 * extentCount, and check that each nonzero alignment requirement is a power
 * of two. This function does not.
 *
 * @param space        Address space. Hold a reference throughout both calls.
 * @param addressLimit Highest device address allowed, inclusive.
 * @param extents      Allocated physical byte ranges in buffer order.
 * @param extentCount  Number of entries in extents, at least one.
 * @param requirements Optional alignment requirements, checked by the caller.
 * @param segmentsOut  NULL to count only, otherwise receives the device segments.
 * @param countOut     Receives the number of segments on success.
 * @return OS_EOK on success. OS_EINVALPARAMS for an invalid physical range.
 *         OS_ENOENT if a byte has no device address. OS_ENOTSUPPORTED for unmet
 *         alignment, a non-direct space, or a segment count that does not fit in uint32_t.
 *         Discard partial output on failure. Neither call allocates memory or
 *         changes hardware address mappings.
 */
KERNELAPI oserr_t KERNELABI
DMADirectWalkSegments(
    _In_  const DMAAddressSpace_t*         space,
    _In_  uint64_t                         addressLimit,
    _In_  const SHMSG_t*                   extents,
    _In_  int                              extentCount,
    _In_  const struct DMAMapRequirements* requirements,
    _Out_ struct DMASegment*               segmentsOut,
    _Out_ uint32_t*                        countOut);

#endif //!__DMA_SPACE_PRIVATE_H__
