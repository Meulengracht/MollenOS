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
 * IOMMU units. An IOMMU sits between devices and RAM, translating the device
 * addresses (IOVAs) used in DMA into physical memory addresses and checking
 * permissions. An IOMMU unit is the kernel's record of one IOMMU hardware block.
 * It stores the hardware limits and the backend callbacks that program it.
 * Several address spaces can share one unit, and a failed unit refuses all new
 * work.
 */

#include <assert.h>
#include <debug.h>
#include <dma/iommu/backend.h>
#include <dma/iommu/unit.h>
#include <heap.h>
#include <limits.h>
#include <utils/align.h>

#include "unit_internal.h"

// Smallest memory block (granule) the IOMMU can map: 4 KiB.
#define __DMA_IOMMU_MIN_GRANULE 4096ULL

// Increments by 1 each time any IOMMU unit records its first failure so DMA
// managers can skip full domain scans when nothing changed. Once it reaches
// UINT_MAX it stays pinned there instead of wrapping around, forcing managers to
// scan on every check. IRQ fault handlers can read and update this too.
static atomic_uint g_failureSequence;

_Static_assert(
    ATOMIC_INT_LOCK_FREE == 2,
    "DMA failure reporting requires lock-free integers"
);

unsigned int
DMAIOMMUGetFailureSequence(void)
{
    return atomic_load(&g_failureSequence);
}

// Returns why the reserved range at index is refused, or NULL if it is valid.
// Entries from ReservedRangeCount on are unused and must be zero, so a range
// that the count leaves out by mistake is found. The granule must have been
// checked already.
static const char*
__ValidateReservedRange(
    _In_ const DMAIOMMUUnitConfig_t* config,
    _In_ uint32_t                    index)
{
    const DMAIOMMUReservedRange_t* range = &config->ReservedRanges[index];
    const uint64_t                 mask = config->Granularity - 1;

    if (index >= config->ReservedRangeCount) {
        if (range->First != 0 || range->Last != 0) {
            return "an unused entry is not zero";
        }
        return NULL;
    }

    if (range->First > range->Last) {
        return "it ends before it starts";
    }

    if ((range->First & mask) != 0) {
        return "it does not start on a granule";
    }

    // The last byte of a granule has all low bits set. Testing Last + 1
    // instead would wrap to zero for a range that ends at UINT64_MAX.
    if ((range->Last & mask) != mask) {
        return "it does not end on a granule";
    }

    for (uint32_t i = 0; i < index; i++) {
        const DMAIOMMUReservedRange_t* other = &config->ReservedRanges[i];

        if (range->First <= other->Last && other->First <= range->Last) {
            return "it overlaps an earlier entry";
        }
    }
    return NULL;
}

// Checks the reserved ranges of a unit config. A refused list is logged here,
// with one line that names the count or the entry.
static oserr_t
__CheckReservedRanges(
    _In_ const DMAIOMMUUnitConfig_t* config)
{
    if (config->ReservedRangeCount > DMA_IOMMU_MAX_RESERVED_RANGES) {
        ERROR("__CheckReservedRanges: the config lists %u reserved ranges, at most %u are allowed",
              config->ReservedRangeCount, DMA_IOMMU_MAX_RESERVED_RANGES);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < DMA_IOMMU_MAX_RESERVED_RANGES; i++) {
        const DMAIOMMUReservedRange_t* range = &config->ReservedRanges[i];
        const char*                    issue = __ValidateReservedRange(config, i);

        if (issue != NULL) {
            ERROR("__CheckReservedRanges: reserved range %u is refused, %s: 0x%llx-0x%llx, granule 0x%llx",
                  i, issue, (unsigned long long)range->First, (unsigned long long)range->Last,
                  (unsigned long long)config->Granularity);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitCreate(
    _In_    const DMAIOMMUUnitConfig_t* config,
    _In_    const DMAIOMMUBackendOps_t* ops,
    _In_    void*                      unitContext,
    _InOut_ DMAIOMMUUnit_t**            unitOut)
{
    DMAIOMMUUnit_t* unit;
    oserr_t         status;

    if (unitOut == NULL) {
        ERROR("DMAIOMMUUnitCreate: unit create called without an output pointer");
        return OS_EINVALPARAMS;
    }

    if (*unitOut != NULL) {
        ERROR("DMAIOMMUUnitCreate: unit create called with an existing unit %p", (void*)*unitOut);
        return OS_EBUSY;
    }

    // Granularity must be a power of two and at least 4 KiB. AddressLimit and
    // PhysicalLimit are inclusive max addresses, so each must reach at least
    // Granularity - 1 (room for one whole granule starting at zero).
    if (config == NULL || ops == NULL ||
        config->Granularity < __DMA_IOMMU_MIN_GRANULE ||
        !IsPowerOfTwo64(config->Granularity) ||
        config->AddressLimit < config->Granularity - 1 ||
        config->PhysicalLimit < config->Granularity - 1 ||
        config->CompletionTimeoutNs == 0 ||
        ops->CreateSpace == NULL || ops->DestroySpace == NULL ||
        ops->PrepareMapping == NULL || ops->InstallMapping == NULL ||
        ops->RemoveMapping == NULL || ops->DestroyMapping == NULL ||
        ops->PrepareHardwareIDs == NULL || ops->ConnectHardwareIDs == NULL ||
        ops->DisconnectHardwareIDs == NULL || ops->DestroyHardwareIDs == NULL) {
        ERROR("DMAIOMMUUnitCreate: invalid unit config %p or backend ops %p", (void*)config, (void*)ops);
        return OS_EINVALPARAMS;
    }

    // __CheckReservedRanges logs the count or the entry that it refuses.
    status = __CheckReservedRanges(config);
    if (status != OS_EOK) {
        return status;
    }

    unit = kmalloc(sizeof(DMAIOMMUUnit_t));
    if (unit == NULL) {
        ERROR("DMAIOMMUUnitCreate: failed to allocate a unit");
        return OS_EOOM;
    }

    // Copy config and ops so the caller can free its own copies right away.
    MutexConstruct(&unit->Lock, MUTEX_FLAG_PLAIN);
    atomic_init(&unit->Failure, OS_EOK);
    unit->Spaces = 0;
    unit->Config = *config;
    unit->Ops = *ops;
    unit->Context = unitContext;

    *unitOut = unit;
    return OS_EOK;
}

void
DMAIOMMUUnitFail(
    _In_ DMAIOMMUUnit_t* unit,
    _In_ oserr_t         reason)
{
    oserr_t      expected = OS_EOK;
    unsigned int sequence;

    if (unit == NULL || reason == OS_EOK) {
        ERROR("DMAIOMMUUnitFail: invalid unit failure report %p: %u", (void*)unit, reason);
        return;
    }

    // A backend callback may already hold Lock, and a fault handler on
    // another thread can report a failure too. Store the first failure reason
    // with an atomic compare-and-swap without taking Lock. All new work checks
    // this value and stops once a failure is recorded.
    if (atomic_compare_exchange_strong(&unit->Failure, &expected, reason)) {
        sequence = atomic_load(&g_failureSequence);
        while (sequence != UINT_MAX &&
               !atomic_compare_exchange_weak(&g_failureSequence, &sequence, sequence + 1)) {
        }
        ERROR("DMAIOMMUUnitFail: unit %p failed: %u", (void*)unit, reason);
    }
}

// Exposed for backend driver paths that run outside DMAIOMMUBackendOps_t
// callbacks and still need to serialize against them.
void
DMAIOMMUUnitLock(
    _In_ DMAIOMMUUnit_t* unit)
{
    assert(unit != NULL);
    MutexLock(&unit->Lock);
}

void
DMAIOMMUUnitUnlock(
    _In_ DMAIOMMUUnit_t* unit)
{
    assert(unit != NULL);
    MutexUnlock(&unit->Lock);
}

// Reads Failure atomically without taking unit->Lock so callers holding an IRQ
// spinlock (such as fast DMA start/commit paths) can still check unit health.
oserr_t
DMAIOMMUUnitCheck(
    _In_ DMAIOMMUUnit_t* unit)
{
    if (unit == NULL) {
        ERROR("DMAIOMMUUnitCheck: missing unit");
        return OS_EINVALPARAMS;
    }
    return atomic_load(&unit->Failure) == OS_EOK ? OS_EOK : OS_ECANCELLED;
}

oserr_t
DMAIOMMUUnitGetGranularity(
    _In_  DMAIOMMUUnit_t* unit,
    _Out_ uint64_t*       granularityOut)
{
    if (unit == NULL || granularityOut == NULL) {
        ERROR("DMAIOMMUUnitGetGranularity: missing unit %p or output %p", (void*)unit, (void*)granularityOut);
        return OS_EINVALPARAMS;
    }

    *granularityOut = unit->Config.Granularity;
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitGetAddressLimit(
    _In_  DMAIOMMUUnit_t* unit,
    _Out_ uint64_t*       limitOut)
{
    if (unit == NULL || limitOut == NULL) {
        ERROR("DMAIOMMUUnitGetAddressLimit: missing unit %p or output %p", (void*)unit, (void*)limitOut);
        return OS_EINVALPARAMS;
    }

    *limitOut = unit->Config.AddressLimit;
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitGetPhysicalLimit(
    _In_  DMAIOMMUUnit_t* unit,
    _Out_ uint64_t*       limitOut)
{
    if (unit == NULL || limitOut == NULL) {
        ERROR("DMAIOMMUUnitGetPhysicalLimit: missing unit %p or output %p", (void*)unit, (void*)limitOut);
        return OS_EINVALPARAMS;
    }

    *limitOut = unit->Config.PhysicalLimit;
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitGetReservedRanges(
    _In_  DMAIOMMUUnit_t*                 unit,
    _Out_ const DMAIOMMUReservedRange_t** rangesOut,
    _Out_ uint32_t*                       countOut)
{
    if (unit == NULL || rangesOut == NULL || countOut == NULL) {
        ERROR("DMAIOMMUUnitGetReservedRanges: missing unit %p or output %p, %p",
              (void*)unit, (void*)rangesOut, (void*)countOut);
        return OS_EINVALPARAMS;
    }

    *rangesOut = &unit->Config.ReservedRanges[0];
    *countOut = unit->Config.ReservedRangeCount;
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitDestroy(
    _InOut_ DMAIOMMUUnit_t** unit)
{
    DMAIOMMUUnit_t* released;

    if (unit == NULL || *unit == NULL) {
        return OS_EOK;
    }

    released = *unit;

    MutexLock(&released->Lock);
    if (released->Spaces != 0) {
        WARNING("DMAIOMMUUnitDestroy: unit %p still has %u address spaces",
                (void*)released, released->Spaces);
        MutexUnlock(&released->Lock);
        return OS_EBUSY;
    }
    MutexUnlock(&released->Lock);

    // The caller must already have stopped everything that can still use the
    // unit. The space count only catches spaces that still exist. It cannot
    // tell whether another thread is still inside a call on this unit.
    MutexDestruct(&released->Lock);
    kfree(released);
    *unit = NULL;
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitReserveSpaceSlot(
    _In_ DMAIOMMUUnit_t* unit)
{
    oserr_t status;

    if (unit == NULL) {
        ERROR("DMAIOMMUUnitReserveSpaceSlot: missing unit");
        return OS_EINVALPARAMS;
    }

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitReserveSpaceSlot: unit %p has failed, a new space cannot be counted: %u",
                (void*)unit, status);
        return status;
    }

    if (unit->Spaces == UINT_MAX) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitReserveSpaceSlot: unit %p cannot count any more address spaces", (void*)unit);
        return OS_EOVERFLOW;
    }

    unit->Spaces++;
    MutexUnlock(&unit->Lock);
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitCreateSpace(
    _In_    DMAIOMMUUnit_t* unit,
    _InOut_ void**          backendSpaceOut)
{
    oserr_t status;

    if (unit == NULL || backendSpaceOut == NULL) {
        ERROR("DMAIOMMUUnitCreateSpace: missing unit %p or output %p", (void*)unit, (void*)backendSpaceOut);
        return OS_EINVALPARAMS;
    }

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitCreateSpace: unit %p has failed, a new space cannot be created: %u",
                (void*)unit, status);
        return status;
    }

    status = unit->Ops.CreateSpace(unit->Context, backendSpaceOut);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitCreateSpace: backend CreateSpace on unit %p failed: %u", (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitCheck(unit);
    MutexUnlock(&unit->Lock);
    if (status != OS_EOK) {
        WARNING("DMAIOMMUUnitCreateSpace: unit %p failed while creating a space: %u", (void*)unit, status);
    }
    return status;
}

void
DMAIOMMUUnitDestroySpace(
    _In_    DMAIOMMUUnit_t* unit,
    _InOut_ void**          backendSpace)
{
    assert(unit != NULL);
    assert(backendSpace != NULL);

    MutexLock(&unit->Lock);
    if (*backendSpace != NULL) {
        unit->Ops.DestroySpace(unit->Context, *backendSpace);
        *backendSpace = NULL;
    }
    assert(unit->Spaces != 0);
    unit->Spaces--;
    MutexUnlock(&unit->Lock);
}

oserr_t
DMAIOMMUUnitPrepareMapping(
    _In_    DMAIOMMUUnit_t*                unit,
    _In_    void*                          backendSpace,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         backendMappingOut)
{
    oserr_t status;

    if (unit == NULL || config == NULL || backendMappingOut == NULL) {
        ERROR("DMAIOMMUUnitPrepareMapping: missing unit %p, config %p or output %p",
              (void*)unit, (const void*)config, (void*)backendMappingOut);
        return OS_EINVALPARAMS;
    }

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitPrepareMapping: unit %p has failed, a mapping cannot be prepared: %u",
                (void*)unit, status);
        return status;
    }

    status = unit->Ops.PrepareMapping(backendSpace, config, backendMappingOut);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitPrepareMapping: backend PrepareMapping at 0x%llx on unit %p failed: %u",
              (unsigned long long)config->DeviceAddress, (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitCheck(unit);
    MutexUnlock(&unit->Lock);
    if (status != OS_EOK) {
        WARNING("DMAIOMMUUnitPrepareMapping: unit %p failed while preparing a mapping: %u",
                (void*)unit, status);
    }
    return status;
}

oserr_t
DMAIOMMUUnitInstallMapping(
    _In_  DMAIOMMUUnit_t*                unit,
    _In_  void*                          backendSpace,
    _In_  void*                          backendMapping,
    _Out_ enum DMAIOMMUOperationOutcome* outcomeOut)
{
    oserr_t status;

    if (unit == NULL || outcomeOut == NULL) {
        ERROR("DMAIOMMUUnitInstallMapping: missing unit %p or outcome %p", (void*)unit, (void*)outcomeOut);
        return OS_EINVALPARAMS;
    }

    *outcomeOut = DMAIOMMUOperationNotStarted;

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        // The backend was not called, so the mapping stays in its pre-install
        // state and can be discarded without touching hardware.
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitInstallMapping: unit %p has failed, mapping not installed: %u",
                (void*)unit, status);
        return status;
    }

    *outcomeOut = DMAIOMMUOperationAttempted;
    status = unit->Ops.InstallMapping(backendSpace, backendMapping, unit->Config.CompletionTimeoutNs);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitInstallMapping: backend InstallMapping on unit %p failed: %u",
              (void*)unit, status);
        return status;
    }

    // A unit failure is logged once, when it is reported, so a failed check
    // below returns without a second message.
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        return status;
    }

    *outcomeOut = DMAIOMMUOperationCompleted;
    MutexUnlock(&unit->Lock);
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitRemoveMapping(
    _In_  DMAIOMMUUnit_t*                unit,
    _In_  void*                          backendSpace,
    _In_  void*                          backendMapping,
    _Out_ enum DMAIOMMUOperationOutcome* outcomeOut)
{
    oserr_t status;

    if (unit == NULL || outcomeOut == NULL) {
        ERROR("DMAIOMMUUnitRemoveMapping: missing unit %p or outcome %p", (void*)unit, (void*)outcomeOut);
        return OS_EINVALPARAMS;
    }

    *outcomeOut = DMAIOMMUOperationNotStarted;

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitRemoveMapping: unit %p has failed, mapping not removed: %u",
                (void*)unit, status);
        return status;
    }

    *outcomeOut = DMAIOMMUOperationAttempted;
    status = unit->Ops.RemoveMapping(backendSpace, backendMapping, unit->Config.CompletionTimeoutNs);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitRemoveMapping: backend RemoveMapping on unit %p failed: %u",
              (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitRemoveMapping: unit %p failed while removing mapping: %u",
              (void*)unit, status);
        return status;
    }

    *outcomeOut = DMAIOMMUOperationCompleted;
    MutexUnlock(&unit->Lock);
    return OS_EOK;
}

void
DMAIOMMUUnitDestroyMapping(
    _In_        DMAIOMMUUnit_t* unit,
    _In_        void*           backendSpace,
    _InOut_Opt_ void**          backendMapping)
{
    if (backendMapping == NULL || *backendMapping == NULL) {
        return;
    }

    assert(unit != NULL);
    MutexLock(&unit->Lock);
    unit->Ops.DestroyMapping(backendSpace, *backendMapping);
    *backendMapping = NULL;
    MutexUnlock(&unit->Lock);
}

oserr_t
DMAIOMMUUnitPrepareHardwareIDs(
    _In_    DMAIOMMUUnit_t* unit,
    _In_    void*           backendSpace,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut)
{
    oserr_t status;

    if (unit == NULL || connectionOut == NULL) {
        ERROR("DMAIOMMUUnitPrepareHardwareIDs: missing unit %p or output %p",
              (void*)unit, (void*)connectionOut);
        return OS_EINVALPARAMS;
    }

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitPrepareHardwareIDs: unit %p has failed: %u", (void*)unit, status);
        return status;
    }

    status = unit->Ops.PrepareHardwareIDs(backendSpace, hardwareIDs, hardwareIDCount, connectionOut);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitPrepareHardwareIDs: backend PrepareHardwareIDs on unit %p failed: %u",
              (void*)unit, status);
        return status;
    }
    assert(*connectionOut != NULL);

    // If the unit failed right after PrepareHardwareIDs returned a record,
    // leave *connectionOut non-NULL so the caller cleans it up with
    // DMAIOMMUUnitDestroyHardwareIDs.
    status = DMAIOMMUUnitCheck(unit);
    MutexUnlock(&unit->Lock);
    if (status != OS_EOK) {
        WARNING("DMAIOMMUUnitPrepareHardwareIDs: unit %p failed during preparation: %u",
                (void*)unit, status);
    }
    return status;
}

oserr_t
DMAIOMMUUnitConnectHardwareIDs(
    _In_ DMAIOMMUUnit_t* unit,
    _In_ void*           backendSpace,
    _In_ void*           connection)
{
    oserr_t status;

    if (unit == NULL || connection == NULL) {
        ERROR("DMAIOMMUUnitConnectHardwareIDs: missing unit %p or connection %p",
              (void*)unit, connection);
        return OS_EINVALPARAMS;
    }

    MutexLock(&unit->Lock);
    status = DMAIOMMUUnitCheck(unit);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        WARNING("DMAIOMMUUnitConnectHardwareIDs: unit %p has failed: %u", (void*)unit, status);
        return status;
    }

    status = unit->Ops.ConnectHardwareIDs(backendSpace, connection, unit->Config.CompletionTimeoutNs);
    if (status != OS_EOK) {
        MutexUnlock(&unit->Lock);
        ERROR("DMAIOMMUUnitConnectHardwareIDs: backend ConnectHardwareIDs on unit %p failed: %u",
              (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitCheck(unit);
    MutexUnlock(&unit->Lock);
    if (status != OS_EOK) {
        WARNING("DMAIOMMUUnitConnectHardwareIDs: unit %p failed during connect: %u",
                (void*)unit, status);
    }
    return status;
}

oserr_t
DMAIOMMUUnitDestroyHardwareIDs(
    _In_      DMAIOMMUUnit_t*                unit,
    _In_      void*                          backendSpace,
    _InOut_   void**                         connection,
    _In_      enum DMAIOMMUDisconnectMode    mode,
    _Out_Opt_ enum DMAIOMMUOperationOutcome* outcomeOut)
{
    enum DMAIOMMUOperationOutcome outcome = DMAIOMMUOperationNotStarted;
    oserr_t                       status;

    if (connection == NULL || *connection == NULL) {
        if (outcomeOut != NULL) {
            *outcomeOut = DMAIOMMUOperationCompleted;
        }
        return OS_EOK;
    }

    if (unit == NULL) {
        ERROR("DMAIOMMUUnitDestroyHardwareIDs: missing unit");
        if (outcomeOut != NULL) {
            *outcomeOut = DMAIOMMUOperationNotStarted;
        }
        return OS_EINVALPARAMS;
    }

    MutexLock(&unit->Lock);
    if (mode == DMAIOMMUDisconnectRequired) {
        status = DMAIOMMUUnitCheck(unit);
        if (status != OS_EOK) {
            MutexUnlock(&unit->Lock);
            WARNING("DMAIOMMUUnitDestroyHardwareIDs: failed unit %p preserves hardware ID state: %u",
                    (void*)unit, status);
            if (outcomeOut != NULL) {
                *outcomeOut = DMAIOMMUOperationNotStarted;
            }
            return status;
        }

        outcome = DMAIOMMUOperationAttempted;
        status = unit->Ops.DisconnectHardwareIDs(
            backendSpace,
            *connection,
            unit->Config.CompletionTimeoutNs
        );
        if (status != OS_EOK) {
            MutexUnlock(&unit->Lock);
            ERROR("DMAIOMMUUnitDestroyHardwareIDs: backend DisconnectHardwareIDs on unit %p failed: %u",
                  (void*)unit, status);
            if (outcomeOut != NULL) {
                *outcomeOut = outcome;
            }
            return status;
        }

        status = DMAIOMMUUnitCheck(unit);
        if (status != OS_EOK) {
            MutexUnlock(&unit->Lock);
            WARNING("DMAIOMMUUnitDestroyHardwareIDs: unit %p failed during disconnect: %u",
                    (void*)unit, status);
            if (outcomeOut != NULL) {
                *outcomeOut = outcome;
            }
            return status;
        }
    }

    // Either preparation never touched hardware (safe even on a failed unit),
    // or disconnect just proved every hardware ID is unreachable. Free the
    // backend record and clear *connection under unit->Lock so a later retry
    // cannot repeat cleanup.
    unit->Ops.DestroyHardwareIDs(backendSpace, *connection);
    *connection = NULL;
    MutexUnlock(&unit->Lock);

    if (outcomeOut != NULL) {
        *outcomeOut = DMAIOMMUOperationCompleted;
    }
    return OS_EOK;
}
