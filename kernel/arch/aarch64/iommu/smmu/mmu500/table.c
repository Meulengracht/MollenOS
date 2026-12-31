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
 * MMU-500 stage-2 address spaces and DMA mappings.
 * The shared page table builder, with the Arm stage 2 format, allocates,
 * writes, and frees the 4 KiB page-table tree. This module ties each space to
 * a hardware context bank. The shared mapping steps (dma/iommu/mapping.c)
 * install and remove mappings, and this module gives them the MMU-500 parts:
 * the wait for an earlier global TLB sync, the global fault check and the
 * VMID TLB invalidation.
 */

#include "private.h"
#include <debug.h>
#include <heap.h>
#include <string.h>

// Record a permanent unit failure when space or mapping accounting breaks.
static oserr_t
__TableFailure(
    _In_ SMMU500Unit_t* unit,
    _In_ const char*    function,
    _In_ const char*    operation,
    _In_ oserr_t        status)
{
    ERROR("__TableFailure: %s failed during %s at %llx: %u",
          function, operation, unit->Description.RegisterBase, status);
    DMAIOMMUUnitBaseFail(&unit->Base, status);
    return status;
}

static void
__Stage2Barrier(void)
{
    __SMMU500Barrier();
}

void
SMMU500Stage2Initialize(
    _In_ SMMU500Unit_t* unit)
{
    unit->Stage2.Context = &unit->Base;
    unit->Stage2.UnitAddress = unit->Description.RegisterBase;
    unit->Stage2.Memory = &unit->Base.Memory;
    unit->Stage2.Barrier = __Stage2Barrier;
    unit->Stage2.Fail = DMAIOMMUUnitBasePageTableFail;

    // A unit is only created when firmware reports coherent table walks
    // (see __IsSupportedDescription), so the page tables need no flush.
    unit->Stage2.Flush = NULL;
}

// Return the lowest hardware context bank index that is free for Vali.
static oserr_t
__FindFreeContextBank(
    _In_  SMMU500Unit_t* unit,
    _Out_ uint32_t*      bankOut)
{
    for (uint32_t bank = 0; bank < unit->ContextCount; bank++) {
        if (unit->Contexts[bank].State == SMMU500ContextBankFree) {
            *bankOut = bank;
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

// Allocate a nonzero 8-bit VMID for bank. Prefers bank + 1 when free, which
// matches reset-all mode; in preserve-firmware mode falls back to the lowest
// unused VMID in [1, 255] so firmware VMIDs are never reused.
static oserr_t
__AllocateVMID(
    _In_  SMMU500Unit_t* unit,
    _In_  uint32_t       bank,
    _Out_ uint32_t*      vmidOut)
{
    uint32_t preferred = bank + 1U;

    if (preferred < SMMU500_VMID_COUNT &&
        (unit->UsedVMIDs[preferred >> 6] & (1ULL << (preferred & 63U))) == 0) {
        unit->UsedVMIDs[preferred >> 6] |= 1ULL << (preferred & 63U);
        *vmidOut = preferred;
        return OS_EOK;
    }

    if (unit->StartMode == SMMU500StartResetAll) {
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t vmid = 1U; vmid < SMMU500_VMID_COUNT; vmid++) {
        if ((unit->UsedVMIDs[vmid >> 6] & (1ULL << (vmid & 63U))) == 0) {
            unit->UsedVMIDs[vmid >> 6] |= 1ULL << (vmid & 63U);
            *vmidOut = vmid;
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

static void
__ReleaseVMID(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       vmid)
{
    if (vmid != 0 && vmid < SMMU500_VMID_COUNT) {
        unit->UsedVMIDs[vmid >> 6] &= ~(1ULL << (vmid & 63U));
    }
}

oserr_t
SMMU500SpaceCreate(
    _In_    void*  unitContext,
    _InOut_ void** spaceOut)
{
    SMMU500Unit_t*  unit = unitContext;
    SMMU500Space_t* space;
    uint32_t        bank;
    uint32_t        vmid;
    oserr_t         status;

    if (!DMAIOMMUUnitBaseIsReady(&unit->Base)) {
        WARNING("SMMU500SpaceCreate: unit %llx is not ready", unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    status = __FindFreeContextBank(unit, &bank);
    if (status != OS_EOK) {
        WARNING("SMMU500SpaceCreate: all %u context banks are in use at %llx",
                unit->ContextCount, unit->Description.RegisterBase);
        return status;
    }

    status = __AllocateVMID(unit, bank, &vmid);
    if (status != OS_EOK) {
        WARNING("SMMU500SpaceCreate: no free VMID for bank %u at %llx",
                bank, unit->Description.RegisterBase);
        return status;
    }

    space = kmalloc(sizeof(SMMU500Space_t));
    if (space == NULL) {
        ERROR("SMMU500SpaceCreate: allocating space for bank %u at %llx failed",
              bank, unit->Description.RegisterBase);
        __ReleaseVMID(unit, vmid);
        return OS_EOOM;
    }

    memset(space, 0, sizeof(SMMU500Space_t));
    space->Unit = unit;
    space->Bank = bank;
    space->VMID = vmid;
    ELEMENT_INIT(&space->Link, 0, space);
    
    // Allocate the top-level stage-2 root page before exposing the space.
    status = DMAIOMMUPageTableCreate(&space->Table, &unit->Stage2);
    if (status != OS_EOK) {
        __ReleaseVMID(unit, vmid);
        kfree(space);
        return status;
    }
    
    if (list_append(&unit->Base.Spaces, &space->Link) != 0) {
        // List insertion on a valid element is expected to succeed. If it
        // fails, keep the root page and unit pinned rather than leaking state.
        return __TableFailure(unit, "SMMU500SpaceCreate", "space insertion", OS_EUNKNOWN);
    }
    
    unit->Contexts[bank].State = SMMU500ContextBankAllocated;
    unit->Contexts[bank].Space = space;
    *spaceOut = space;
    TRACE("SMMU500SpaceCreate: bank %u VMID %u at %llx", bank, vmid, unit->Description.RegisterBase);
    return OS_EOK;
}

void
SMMU500SpaceDestroy(
    _In_ void* unitContext,
    _In_ void* spaceContext)
{
    SMMU500Unit_t*  unit = unitContext;
    SMMU500Space_t* space = spaceContext;
    oserr_t         status;

    // Require every mapping, stream connection, and active context bank to be
    // torn down before freeing shared page-table pages.
    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base) || space->Connection != NULL || space->Table.MappingCount != 0 ||
        (space->ContextProgress != SMMU500ContextUnused && space->ContextProgress != SMMU500ContextDisabled)) {
        ERROR("SMMU500SpaceDestroy: bank %u at %llx is still in use, %u mappings, connection %p, context phase %u",
              space->Bank, unit->Description.RegisterBase, space->Table.MappingCount,
              (void*)space->Connection, (uint32_t)space->ContextProgress);
        __TableFailure(unit, "SMMU500SpaceDestroy", "live space destruction", OS_EBUSY);
        return;
    }

    status = DMAIOMMUPageTableDestroy(&space->Table);
    if (status != OS_EOK) {
        return;
    }

    if (list_remove(&unit->Base.Spaces, &space->Link) != 0) {
        __TableFailure(unit, "SMMU500SpaceDestroy", "space unlink", OS_EUNKNOWN);
        return;
    }

    unit->Contexts[space->Bank].State = SMMU500ContextBankFree;
    unit->Contexts[space->Bank].Space = NULL;
    __ReleaseVMID(unit, space->VMID);
    TRACE("SMMU500SpaceDestroy: bank %u VMID %u at %llx",
          space->Bank, space->VMID, unit->Description.RegisterBase);
    kfree(space);
}

// Waits for an earlier global TLB sync. The unit has one sync for all its
// context banks, so table entries only change once the sync before is done.
static oserr_t
__MappingWaitReady(
    _In_ void*                     spaceContext,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    SMMU500Space_t* space = spaceContext;

    return SMMU500SyncWait(space->Unit, deadline);
}

// Checks the global fault status before each leaf entry is written.
static oserr_t
__MappingCheck(
    _In_ void* spaceContext)
{
    SMMU500Space_t* space = spaceContext;

    return SMMU500FaultCheck(space->Unit);
}

// Runs the VMID TLB invalidation of the space. For a new invalidation the sync
// record is reset to ticket 0 first. SMMU500SyncRun then submits it and waits,
// or only waits when an earlier call gave it a ticket.
static oserr_t
__MappingInvalidate(
    _In_ void*                                 spaceContext,
    _In_ void*                                 invalidation,
    _In_ enum DMAIOMMUTableMappingInvalidation start,
    _In_ const DMAIOMMUDeadline_t*             deadline)
{
    SMMU500Space_t* space = spaceContext;
    SMMU500Sync_t*  sync = invalidation;

    if (start == DMAIOMMUTableMappingInvalidationNew) {
        SMMU500SyncPrepare(sync, SMMU500SyncVMID, __SMMU500SpaceVMID(space));
    }
    return SMMU500SyncRun(space->Unit, sync, deadline);
}

// A sync counts as waiting once it has a ticket. The ticket stays set after
// the sync finished, and SMMU500SyncRun then returns at once for it.
static bool
__MappingIsWaiting(
    _In_ const void* invalidation)
{
    const SMMU500Sync_t* sync = invalidation;

    return sync->Ticket != 0;
}

// The MMU-500 parts of the shared mapping steps.
static const DMAIOMMUTableMappingOps_t g_mappingOps = {
    .WaitReady = __MappingWaitReady,
    .Check = __MappingCheck,
    .Invalidate = __MappingInvalidate,
    .IsWaiting = __MappingIsWaiting
};

oserr_t
SMMU500MappingPrepare(
    _In_    void*                          spaceContext,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         mappingOut)
{
    SMMU500Space_t*   space = spaceContext;
    SMMU500Mapping_t* mapping;
    oserr_t           status;

    mapping = kmalloc(sizeof(*mapping));
    if (mapping == NULL) {
        ERROR("SMMU500MappingPrepare: allocating mapping for bank %u at %llx failed",
              space->Bank, space->Unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(mapping, 0, sizeof(*mapping));
    
    // Pre-allocate all directory pages this mapping might need so Install never
    // allocates memory.
    status = DMAIOMMUPageTableMappingReserve(
        &space->Table,
        config,
        &mapping->Base.Table
    );
    if (status != OS_EOK) {
        // Keep the mapping record alive if spare pages could not be returned to
        // the control pool. That condition fails the unit and keeps RAM pinned.
        if (!DMAIOMMUPageTableMappingHoldsPages(&mapping->Base.Table)) {
            kfree(mapping);
        }
        return status;
    }

    *mappingOut = mapping;
    TRACE("SMMU500MappingPrepare: bank %u, device address %llx, length %llx, %u spare pages",
          space->Bank, config->DeviceAddress, config->Length,
          (uint32_t)mapping->Base.Table.SparePages.count);
    return OS_EOK;
}

oserr_t
SMMU500MappingInstall(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    SMMU500Space_t*   space = spaceContext;
    SMMU500Mapping_t* mapping = mappingContext;
    oserr_t           status;

    status = DMAIOMMUTableMappingInstall(
        &space->Table,
        &mapping->Base,
        &g_mappingOps,
        space,
        &mapping->Sync,
        timeoutNs
    );
    if (status != OS_EOK) {
        return status;
    }

    TRACE("SMMU500MappingInstall: bank %u, device address %llx, %llu bytes",
          space->Bank, mapping->Base.Table.Config->DeviceAddress, mapping->Base.Table.InstalledBytes);
    return OS_EOK;
}

oserr_t
SMMU500MappingRemove(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    SMMU500Space_t*   space = spaceContext;
    SMMU500Mapping_t* mapping = mappingContext;
    oserr_t           status;

    status = DMAIOMMUTableMappingRemove(
        &space->Table,
        &mapping->Base,
        &g_mappingOps,
        space,
        &mapping->Sync,
        timeoutNs
    );
    if (status != OS_EOK) {
        return status;
    }

    TRACE("SMMU500MappingRemove: bank %u, device address %llx", space->Bank, mapping->Base.Table.Config->DeviceAddress);
    return OS_EOK;
}

void
SMMU500MappingDestroy(
    _In_ void* spaceContext,
    _In_ void* mappingContext)
{
    SMMU500Space_t*   space = spaceContext;
    SMMU500Mapping_t* mapping = mappingContext;
    oserr_t           status;

    // Once completion is unreliable the unit may still walk the table pages of
    // this mapping, whatever its phase, so they must never go back to the pool.
    if (DMAIOMMUUnitBaseIsUnreliable(&space->Unit->Base)) {
        ERROR("SMMU500MappingDestroy: mapping of bank %u at %llx is kept, unit completion is unreliable, phase %u",
              space->Bank, space->Unit->Description.RegisterBase, (uint32_t)mapping->Base.Phase);
        __TableFailure(space->Unit, "SMMU500MappingDestroy", "live mapping destruction", OS_EBUSY);
        return;
    }

    // The shared step refuses a mapping that is not prepared or removed and
    // fails the unit. In both error cases the record must stay allocated.
    status = DMAIOMMUTableMappingDestroy(&space->Table, &mapping->Base);
    if (status != OS_EOK) {
        ERROR("SMMU500MappingDestroy: keeping the mapping record of bank %u at %llx: %u",
              space->Bank, space->Unit->Description.RegisterBase, status);
        return;
    }
    kfree(mapping);
}
