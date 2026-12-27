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
 * Internal declarations for DMA/SHM device contexts, mappings, cache
 * maintenance, and operation tokens shared across kernel/memory/dma_shm/.
 */

#ifndef __DMA_SHM_PRIVATE_H__
#define __DMA_SHM_PRIVATE_H__

#include <dma/address.h>
#include <dma/binding.h>
#include <handles/global.h>
#include <mutex.h>
#include <shm/access.h>
#include <shm/buffer.h>
#include <shm/device.h>
#include <stdatomic.h>
#include <utils/range.h>

#include "bounce.h"

struct SHMDeviceRegions;

// Tracks what an active device operation is currently doing.
// Running:        allocating, copying, or syncing caches. Process exit cannot
//                 safely undo partial work in this phase.
// RangeAdmission: waiting for a conflicting CPU or device lock on the byte
//                 range to clear. Process exit can safely cancel this wait.
enum SHMDeviceOperationPhase {
    SHMDeviceOperationRunning,
    SHMDeviceOperationRangeAdmission
};

/**
 * @brief Tracks how far operation setup got, so a failed start can be undone.
 *
 * Setup takes a context reference, then a mapping reference, then registers
 * the operation with the binding's recovery group (the set of devices on a
 * shared bus or reset line that must stop together). Each value means all
 * earlier steps are done. Operations on a context alone skip the mapping step.
 * Once fully set up (Counted), the operation is part of the recovery group's
 * count of running operations. The group waits for that count to reach zero
 * before it frees anything.
 */
enum SHMDeviceOperationSetup {
    SHMDeviceOperationSetupEmpty,
    SHMDeviceOperationSetupContext,
    SHMDeviceOperationSetupMapping,
    SHMDeviceOperationSetupCounted
};

/**
 * @brief Token that marks one system call as using a context or mapping.
 *
 * The token lives inside the context or mapping struct, so starting an
 * operation never allocates. Its SHMRecord (the kernel handle wrapper) guards
 * it, and only one system call can use a record at a time. The record's
 * PendingOperation field is set before the recovery group's counter goes up.
 * When a process exits, cleanup reads these fields only after every thread in
 * the process has stopped, and uses them to tell an interrupted call from an
 * idle handle. The references taken here keep the struct and context in memory
 * even if unmap drops the mapping's initial reference. Only changing the
 * recovery group's counter needs the group's access spinlock.
 */
struct SHMDeviceOperation {
    SHMRecord_t*                 Record;
    SHMDeviceContext_t*          Context;
    SHMDeviceMapping_t*          Mapping;
    enum SHMDeviceOperationKind  Kind;
    enum SHMDeviceOperationPhase Phase;
    enum SHMDeviceOperationSetup Setup;
    // Set to DMABindingStopConfirmed when this release started after the
    // recovery group had already confirmed that the hardware stopped. Unmap
    // then frees the mapping the same way stop cleanup does.
    enum DMABindingStopState     StopState;
};

/**
 * @brief How much translated bounce storage one context uses.
 *
 * HeldBytes is the bounce storage the context's mappings hold right now,
 * counted per pool unit. It includes units that failed to go back to the pool
 * and are kept out of it for good. PeakBytes is the highest HeldBytes so far.
 * Mappings counts the translated bounce mappings ever prepared, including any
 * that later failed installation.
 *
 * LimitRefusals counts requests refused with OS_EBUFFER because their mapped
 * length is above SHM_DEVICE_TRANSLATED_BOUNCE_LIMIT. PoolShortages counts
 * requests that failed with OS_EOOM because the device pool had no free unit.
 * Both are normal results for the caller, so only the first of each is logged
 * as a warning, and the totals are logged when the context is freed.
 *
 * All fields are guarded by the context's MappingLock.
 */
struct SHMDeviceBounceUse {
    size_t   HeldBytes;
    size_t   PeakBytes;
    uint64_t Mappings;
    uint64_t LimitRefusals;
    uint64_t PoolShortages;
};

/**
 * @brief One driver's DMA access to one device, with the mappings made through it.
 *
 * Binding links the context to the device and to its recovery group, which is
 * the set of devices that must be stopped together. CachePolicy says whether
 * the device sees the same data as the CPU caches. A coherent device does. A
 * non-coherent device reads and writes RAM directly, so the CPU must write
 * back or discard cached copies around each transfer.
 *
 * CachePolicy, AddressLimit, and AddressSpace never change after creation.
 * Mappings holds live mappings and abandoned ones. A mapping is abandoned
 * when its handle went away while the device might still be using it. It
 * waits on this list until the hardware stop is confirmed.
 * MappingLock guards the list links, HandleState, and CleanupState that keeps
 * two cleanups from running on one mapping. It also guards TranslatedBounce,
 * which records how much the context copies through translated bounce storage,
 * so that use is never silent.
 * DirectBounceMappings counts the bounce mappings prepared in a direct
 * context (one without an IOMMU). It is only used to log the first one, and
 * MappingLock guards it too.
 */
struct SHMDeviceContext {
    _Atomic(unsigned int)     References;
    DMABinding_t*             Binding;
    SHMDeviceOperation_t      Operation;
    Mutex_t                   MappingLock;
    SHMDeviceMapping_t*       Mappings;
    enum SHMDeviceCachePolicy CachePolicy;
    uint64_t                  AddressLimit;
    struct DMAAddressSpace*   AddressSpace;
    struct SHMDeviceBounceUse TranslatedBounce;
    uint64_t                  DirectBounceMappings;
};

/**
 * @brief State of a streaming mapping.
 *
 * Offset and Length hold the range of the transfer that is in progress.
 * PayloadSegment is valid only when Bounce.Mode == SHMDeviceBounceTranslated.
 * It is the one device segment the driver gets for a translated bounce mapping:
 * the device address of the first requested byte and the requested length. The
 * address mapping itself covers whole granules, including the padding after the
 * request, and the driver never sees that longer segment.
 */
typedef struct SHMDeviceStream {
    size_t            Offset;
    size_t            Length;
    SHMDeviceBounce_t Bounce;
    struct DMASegment PayloadSegment;
} SHMDeviceStream_t;

enum SHMDeviceMappingState {
    // The layout and the backing storage are done, but the device addresses
    // are not installed yet or the final check that the binding is still open
    // has not passed.
    // Once linked, cancellation can already lock the range of a Preparing mapping.
    SHMDeviceMappingPreparing,
    // The mapping can be used.
    SHMDeviceMappingReady,
    // Release has started and the device resources are being freed.
    SHMDeviceMappingReleasing,
    // Same as above, but the hardware stop is confirmed and the caches for the
    // full range are already synced.
    SHMDeviceMappingReleasingAfterStop,
    // All device resources are freed. Only the struct itself is left.
    SHMDeviceMappingStopped
};

/**
 * @brief Tracks where the mapping's initial handle reference lives.
 *
 * Starts as SHMDeviceMappingHandleActive while a user handle points to the
 * mapping. Moves to SHMDeviceMappingHandleAbandoned when process exit hands
 * that reference to the context list, and to SHMDeviceMappingHandleReleased
 * once stop cleanup takes and drops it.
 */
enum SHMDeviceMappingHandleState {
    SHMDeviceMappingHandleActive = 0,
    SHMDeviceMappingHandleAbandoned,
    SHMDeviceMappingHandleReleased
};

/**
 * @brief Tracks whether a cleanup pass currently holds exclusive access to free
 *        this mapping's device resources.
 */
enum SHMDeviceMappingCleanupState {
    SHMDeviceMappingCleanupIdle = 0,
    SHMDeviceMappingCleanupActive
};

/**
 * @brief Reference count and context list links for a mapping.
 *
 * The context's MappingLock guards the links, HandleState, and CleanupState.
 * References is updated atomically. Holding a reference only keeps the struct
 * in memory. To touch the device addresses or pages, hold an active operation
 * token or be the stop-cleanup pass that has exclusive access.
 *
 * HandleState moves to SHMDeviceMappingHandleAbandoned when the handle went
 * away before the hardware stopped, so the context list now holds the handle's
 * reference. CleanupState moves to SHMDeviceMappingCleanupActive while one
 * thread frees the device resources, so no other thread starts the same work.
 */
typedef struct SHMDeviceMappingLifetime {
    SHMDeviceMapping_t*               Next;
    SHMDeviceMapping_t*               Previous;
    atomic_uint                       References;
    enum SHMDeviceMappingHandleState  HandleState;
    enum SHMDeviceMappingCleanupState CleanupState;
} SHMDeviceMappingLifetime_t;

/**
 * @brief A buffer range made visible to a device, with its transfer state.
 *
 * Extents lists the physical memory blocks, which cache syncs use to find the
 * addresses to work on. AddressMapping holds the device addresses the driver
 * programs into the hardware. Access reserves the range so the CPU and the
 * device do not use it at the same time. System calls on one mapping run one
 * at a time through its SHMRecord. A recovery group stop can still run
 * alongside them and change Access under Buffer->Mutex. MappingLock guards
 * list walks and keeps two cleanups from running at once.
 */
struct SHMDeviceMapping {
    struct SHMAccess           Access;
    SHMDeviceMappingLifetime_t Lifetime;
    SHMDeviceOperation_t       Operation;
    enum SHMCpuCachePolicy     CpuCache;
    SHMDeviceContext_t*        Context;
    size_t                     Offset;
    size_t                     Length;
    enum DMADirection          Direction;
    enum SHMDeviceMappingKind  Kind;
    enum SHMDeviceMappingState State;

    union {
        SHMDeviceStream_t Stream;
        struct {
            unsigned int Uses;
        } Persistent;
    };

    // Non-NULL only for SHMDeviceMappingRegions mappings. Holds per-region
    // cache and fault state plus the list of open device region sessions.
    // Region mappings track access with per-region usage counters instead of
    // the shared Access range list used by streaming and persistent mappings.
    struct SHMDeviceRegions*  Regions;
    SHMSG_t*                  Extents;
    int                       ExtentCount;
    struct DMAAddressMapping* AddressMapping;
};

/**
 * @brief Set up the reference count and lock of a newly allocated device context.
 * The context starts with one reference. The caller fills in the cache policy
 * and address space fields once their values are known.
 *
 * @param context Uninitialized storage for a device context.
 */
KERNELAPI void KERNELABI
SHMDeviceContextInitialize(
    _Out_ struct SHMDeviceContext* context);

/**
 * @brief Count translated bounce storage that was just taken from the pool.
 */
KERNELAPI void KERNELABI
SHMDeviceContextAddBounceStorage(
    _In_ SHMDeviceContext_t* context,
    _In_ size_t              bytes);

/**
 * @brief Stop counting translated bounce storage that is back in the pool.
 */
KERNELAPI void KERNELABI
SHMDeviceContextRemoveBounceStorage(
    _In_ SHMDeviceContext_t* context,
    _In_ size_t              bytes);

/**
 * @brief Count one more prepared translated bounce mapping of a context.
 * @return true if this is the context's first translated bounce mapping.
 */
KERNELAPI bool KERNELABI
SHMDeviceContextCountBounceMapping(
    _In_ SHMDeviceContext_t* context);

/**
 * @brief Count one more prepared bounce mapping of a direct context.
 * @return true if this is the context's first direct bounce mapping.
 */
KERNELAPI bool KERNELABI
SHMDeviceContextCountDirectBounceMapping(
    _In_ SHMDeviceContext_t* context);

/**
 * @brief Count one more translated bounce request refused above the size limit.
 * @return true if this is the context's first such refusal.
 */
KERNELAPI bool KERNELABI
SHMDeviceContextCountBounceLimitRefusal(
    _In_ SHMDeviceContext_t* context);

/**
 * @brief Count one more translated bounce request that hit a pool shortage (OS_EOOM).
 * @return true if this is the context's first pool shortage.
 */
KERNELAPI bool KERNELABI
SHMDeviceContextCountBouncePoolShortage(
    _In_ SHMDeviceContext_t* context);

/**
 * @brief Check that an operation token belongs to this context, mapping, and kind.
 */
KERNELAPI bool KERNELABI
SHMDeviceOperationIsValid(
    _In_Opt_ const SHMDeviceOperation_t* operation,
    _In_     const SHMDeviceContext_t*   context,
    _In_Opt_ const SHMDeviceMapping_t*   mapping,
    _In_     enum SHMDeviceOperationKind kind);

/**
 * @brief Reserve a buffer range for the device, waiting if someone else holds it.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceOperationBeginAccess(
    _In_     SHMDeviceOperation_t*       operation,
    _In_     SHMAccess_t*                access,
    _In_     size_t                      offset,
    _In_     size_t                      length,
    _In_     enum SHMAccessMode          mode,
    _In_Opt_ const struct SHMAccessWait* wait);

// Streaming mappings handle one transfer at a time.
static inline bool
__SHMDeviceMappingIsStreaming(
    _In_ const SHMDeviceMapping_t* mapping)
{
    return mapping->Kind == SHMDeviceMappingStreamingBounce ||
        mapping->Kind == SHMDeviceMappingStreamingDirect;
}

// True for a streaming mapping that copies through translated bounce storage.
static inline bool
__SHMDeviceMappingIsTranslatedBounce(
    _In_ const SHMDeviceMapping_t* mapping)
{
    return __SHMDeviceMappingIsStreaming(mapping) &&
        mapping->Stream.Bounce.Mode == SHMDeviceBounceTranslated;
}

static inline bool
__SHMDeviceMappingWrites(
    _In_ const SHMDeviceMapping_t* mapping)
{
    return mapping->Direction != DMAToDevice;
}

/**
 * @brief Runs a cache maintenance callback over a contiguous slice of mapping->Extents.
 *
 * Surrounds the extent walk with dma_mb() so earlier memory writes complete
 * before cache maintenance and cache maintenance finishes before device or CPU
 * reads.
 *
 * @param mapping     Mapping holding the physical extent list.
 * @param firstExtent Starting index in mapping->Extents.
 * @param skip        Byte offset inside mapping->Extents[firstExtent].
 * @param length      Number of bytes to process.
 * @param operation   Cache callback (clean, clean-invalidate, or invalidate).
 */
KERNELAPI void KERNELABI
SHMDeviceCacheMaintainExtents(
    _In_ const SHMDeviceMapping_t* mapping,
    _In_ unsigned int              firstExtent,
    _In_ size_t                    skip,
    _In_ size_t                    length,
    _In_ void                    (*operation)(uintptr_t, size_t));

/**
 * @brief Prepares CPU caches for an outgoing device transfer.
 *
 * Orders earlier CPU writes with dma_mb() and cleans (or cleans and
 * invalidates for device writes) cache lines on non-coherent cached mappings.
 */
KERNELAPI void KERNELABI
SHMDeviceCachePrepareForDevice(
    _In_ SHMDeviceMapping_t* mapping,
    _In_ size_t              offset,
    _In_ size_t              length);

/**
 * @brief Makes data the device wrote visible to the CPU.
 *
 * Discards stale cached lines for non-coherent device writes, widening to the
 * full mapped span for translated bounce storage.
 */
KERNELAPI void KERNELABI
SHMDeviceCompleteForCpu(
    _In_ SHMDeviceMapping_t* mapping,
    _In_ size_t              offset,
    _In_ size_t              length);

/**
 * @brief Prepare a buffer range and its device layout, without installing it.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceMappingPrepare(
    _In_     struct SHMBuffer*             buffer,
    _In_     SHMDeviceContext_t*           context,
    _In_     const SHMDeviceMapRequest_t*  request,
    _In_Opt_ const struct DMARequirements* allocationRequirements,
    _Out_    SHMDeviceMapping_t**          mappingOut);

/**
 * @brief Add a mapping to its context's list before its handle is published.
 */
KERNELAPI void KERNELABI
SHMDeviceMappingLink(
    _In_ SHMDeviceMapping_t* mapping);

/**
 * @brief Add a reference that only keeps the mapping struct in memory.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceMappingAcquire(
    _In_ SHMDeviceMapping_t* mapping);

/**
 * @brief Drop a mapping reference and free the mapping when the count reaches zero.
 */
KERNELAPI void KERNELABI
SHMDeviceMappingRelease(
    _InOut_ SHMDeviceMapping_t** mapping);

/**
 * @brief Free the device resources of a mapping and keep the struct allocated.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceMappingCleanup(
    _In_ SHMDeviceMapping_t* mapping,
    _In_ bool                stopped);

#endif //!__DMA_SHM_PRIVATE_H__
