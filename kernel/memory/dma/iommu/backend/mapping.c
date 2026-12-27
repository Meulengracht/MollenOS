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
 * IOMMU Mapping Steps
 * Install, remove and destroy steps of one DMA mapping. The page table
 * builder writes and clears the leaf entries, and the backend calls in
 * DMAIOMMUTableMappingOps_t check the unit and invalidate its TLB.
 */

#include <debug.h>

#include <dma/iommu/mapping.h>

// Context of the poll callback that the page table builder runs before each
// leaf entry is written or cleared.
typedef struct __LeafPoll {
    const DMAIOMMUTableMappingOps_t* Ops;
    void*                            Space;
    const DMAIOMMUDeadline_t*        Deadline;
} __LeafPoll_t;

// Logs a step of install or remove that stopped, and passes its status on.
static oserr_t
__StepStopped(
    _In_ const char*                   function,
    _In_ const char*                   step,
    _In_ const DMAIOMMUPageTable_t*    table,
    _In_ const DMAIOMMUTableMapping_t* mapping,
    _In_ oserr_t                       status)
{
    WARNING("__StepStopped: %s stopped while %s for device address %llx at %llx: %u",
            function, step, (unsigned long long)mapping->Table.Config->DeviceAddress,
            (unsigned long long)table->Unit->UnitAddress, status);
    return status;
}

// Runs before each leaf entry is written. Stops the write when the deadline
// has passed or when the unit reports an error. The caller logs the stop
// through __StepStopped.
static oserr_t
__PollLeafWrite(
    _In_ void* context)
{
    const __LeafPoll_t* poll = context;

    if (DMAIOMMUDeadlineExpired(poll->Deadline)) {
        return OS_ETIMEOUT;
    }
    return poll->Ops->Check(poll->Space);
}

// Runs before each leaf entry is cleared. Only the deadline can stop the
// clear. Unit errors are ignored on purpose, so a mapping can still be
// removed after the unit reported a fault. The caller logs the stop through
// __StepStopped.
static oserr_t
__PollLeafClear(
    _In_ void* context)
{
    const __LeafPoll_t* poll = context;

    if (DMAIOMMUDeadlineExpired(poll->Deadline)) {
        return OS_ETIMEOUT;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUTableMappingInstall(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ DMAIOMMUTableMapping_t*          mapping,
    _In_ const DMAIOMMUTableMappingOps_t* ops,
    _In_ void*                            space,
    _In_ void*                            invalidation,
    _In_ uint64_t                         timeoutNs)
{
    DMAIOMMUDeadline_t deadline;
    __LeafPoll_t       poll;
    oserr_t            status;

    if (mapping->Phase != DMAIOMMUTableMappingPrepared) {
        WARNING("DMAIOMMUTableMappingInstall: mapping for device address %llx at %llx cannot install from phase %u",
                (unsigned long long)mapping->Table.Config->DeviceAddress,
                (unsigned long long)table->Unit->UnitAddress, (uint32_t)mapping->Phase);
        return OS_EBUSY;
    }

    // From here on the mapping counts as installing, also when a step below
    // fails. Leaves may then be written, so only remove can move it on.
    mapping->Phase = DMAIOMMUTableMappingInstalling;

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return __StepStopped("DMAIOMMUTableMappingInstall", "starting the deadline", table, mapping, status);
    }

    if (ops->WaitReady != NULL) {
        status = ops->WaitReady(space, &deadline);
        if (status != OS_EOK) {
            return __StepStopped("DMAIOMMUTableMappingInstall", "waiting for the unit", table, mapping, status);
        }
    }

    poll.Ops = ops;
    poll.Space = space;
    poll.Deadline = &deadline;

    status = DMAIOMMUPageTableWriteLeaves(table, &mapping->Table, __PollLeafWrite, &poll);
    if (status != OS_EOK) {
        return __StepStopped("DMAIOMMUTableMappingInstall", "writing leaves", table, mapping, status);
    }

    // The barrier makes the written leaves visible to the unit. The
    // invalidation after it drops TLB entries the unit may hold for this
    // range, such as an earlier "not mapped" answer.
    table->Unit->Barrier();
    status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);
    if (status != OS_EOK) {
        return __StepStopped("DMAIOMMUTableMappingInstall", "invalidating", table, mapping, status);
    }

    mapping->Phase = DMAIOMMUTableMappingInstalled;
    return OS_EOK;
}

// Removal step ClearLeaves. Clears the written leaf entries from the end of
// the written range back to the start, then runs the barrier so the unit sees
// the cleared entries before the invalidation. When the deadline stops the
// clear, the page table builder has already lowered InstalledBytes for each
// cleared leaf, so the next remove call goes on from there.
static oserr_t
__ClearLeaves(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ DMAIOMMUTableMapping_t*          mapping,
    _In_ const DMAIOMMUTableMappingOps_t* ops,
    _In_ void*                            space,
    _In_ const DMAIOMMUDeadline_t*        deadline)
{
    __LeafPoll_t poll;
    oserr_t      status;

    poll.Ops = ops;
    poll.Space = space;
    poll.Deadline = deadline;

    status = DMAIOMMUPageTableClearLeaves(table, &mapping->Table, __PollLeafClear, &poll);
    if (status != OS_EOK) {
        return status;
    }

    table->Unit->Barrier();
    return OS_EOK;
}

oserr_t
DMAIOMMUTableMappingRemove(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ DMAIOMMUTableMapping_t*          mapping,
    _In_ const DMAIOMMUTableMappingOps_t* ops,
    _In_ void*                            space,
    _In_ void*                            invalidation,
    _In_ uint64_t                         timeoutNs)
{
    enum DMAIOMMUTableMappingInvalidation start;
    DMAIOMMUDeadline_t                    deadline;
    oserr_t                               status;

    if (mapping->Phase == DMAIOMMUTableMappingRemoved) {
        return OS_EOK;
    }

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return __StepStopped("DMAIOMMUTableMappingRemove", "starting the deadline", table, mapping, status);
    }

    if (ops->WaitReady != NULL) {
        status = ops->WaitReady(space, &deadline);
        if (status != OS_EOK) {
            return __StepStopped("DMAIOMMUTableMappingRemove", "waiting for the unit", table, mapping, status);
        }
    }

    // Removal runs three steps in order, and each one can stop on a timeout:
    // 1. WaitInstall: an invalidation that install sent may still run. Wait
    //    for it, so it cannot finish after the invalidation of step 3 and
    //    leave the unit with entries from before the clear.
    // 2. ClearLeaves: clear the written leaf entries.
    // 3. Invalidate: invalidate the TLB, so the unit stops using the cleared
    //    entries. Only a call that has just cleared the leaves sets up a new
    //    invalidation. A later call goes on with the one already set up.
    if (mapping->Phase < DMAIOMMUTableMappingWaitInstall) {
        mapping->Phase = DMAIOMMUTableMappingWaitInstall;
    }

    if (mapping->Phase == DMAIOMMUTableMappingWaitInstall) {
        if (ops->IsWaiting(invalidation)) {
            status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationContinue, &deadline);
            if (status != OS_EOK) {
                return __StepStopped("DMAIOMMUTableMappingRemove", "waiting for the install invalidation",
                                     table, mapping, status);
            }
        }
        mapping->Phase = DMAIOMMUTableMappingClearLeaves;
    }

    start = DMAIOMMUTableMappingInvalidationContinue;
    if (mapping->Phase == DMAIOMMUTableMappingClearLeaves) {
        status = __ClearLeaves(table, mapping, ops, space, &deadline);
        if (status != OS_EOK) {
            return __StepStopped("DMAIOMMUTableMappingRemove", "clearing leaves", table, mapping, status);
        }
        mapping->Phase = DMAIOMMUTableMappingInvalidate;
        start = DMAIOMMUTableMappingInvalidationNew;
    }

    status = ops->Invalidate(space, invalidation, start, &deadline);
    if (status != OS_EOK) {
        return __StepStopped("DMAIOMMUTableMappingRemove", "invalidating", table, mapping, status);
    }

    mapping->Phase = DMAIOMMUTableMappingRemoved;
    return OS_EOK;
}

oserr_t
DMAIOMMUTableMappingDestroy(
    _In_ DMAIOMMUPageTable_t*    table,
    _In_ DMAIOMMUTableMapping_t* mapping)
{
    uint64_t deviceAddress;
    oserr_t  status;

    // The configuration only has to stay valid until the release returns, so
    // read the address for the log lines first.
    deviceAddress = mapping->Table.Config->DeviceAddress;

    // Only a mapping that was never installed or is fully removed has no leaf
    // entries the unit can walk. Any other phase means the caller lost track
    // of the mapping, so the tables can no longer be trusted.
    if (mapping->Phase != DMAIOMMUTableMappingPrepared && mapping->Phase != DMAIOMMUTableMappingRemoved) {
        ERROR("DMAIOMMUTableMappingDestroy: mapping for device address %llx at %llx is still in phase %u",
              (unsigned long long)deviceAddress, (unsigned long long)table->Unit->UnitAddress,
              (uint32_t)mapping->Phase);
        table->Unit->Fail(table->Unit->Context, OS_EBUSY);
        return OS_EBUSY;
    }

    status = DMAIOMMUPageTableMappingRelease(table, &mapping->Table);
    if (status != OS_EOK) {
        ERROR("DMAIOMMUTableMappingDestroy: releasing the table pages for device address %llx at %llx failed: %u",
              (unsigned long long)deviceAddress, (unsigned long long)table->Unit->UnitAddress, status);
        return status;
    }
    return OS_EOK;
}
