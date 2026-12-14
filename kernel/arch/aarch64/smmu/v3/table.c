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
 * SMMUv3 stage-2 address spaces and DMA mappings.
 * Each space represents one isolated DMA address translation context tagged by
 * a hardware Virtual Machine ID (VMID). The shared page table builder, with
 * the Arm stage 2 format, allocates and writes the 4 KiB page-table tree.
 * This file assigns VMIDs. The shared mapping steps (dma/iommu/mapping.c)
 * install and remove mappings, and this file gives them the SMMUv3 parts:
 * the global error check and the VMID TLB invalidation on the command queue.
 */

#include <debug.h>
#include <heap.h>
#include <string.h>

#include "private.h"

// Scan the unit's VMID bitmap for a free identifier. VMID 0 is marked used at
// unit creation and is never handed out, so zeroed or unconfigured hardware
// entries cannot collide with an active DMA space.
static oserr_t
__FindFreeVMID(
    _In_  SMMUv3Unit_t* unit,
    _Out_ uint32_t*     vmidOut)
{
    uint32_t vmid;

    for (vmid = 1; vmid < unit->VMIDCount; vmid++) {
        if ((unit->VMIDs[vmid / 64U] & (1ULL << (vmid % 64U))) == 0) {
            *vmidOut = vmid;
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

static void
__Stage2Barrier(void)
{
    __SMMUv3Barrier();
}

void
SMMUv3Stage2Initialize(
    _In_ SMMUv3Unit_t* unit)
{
    unit->Stage2.Context = &unit->Base;
    unit->Stage2.UnitAddress = unit->Description.RegisterBase;
    unit->Stage2.Memory = &unit->Base.Memory;
    unit->Stage2.Barrier = __Stage2Barrier;
    unit->Stage2.Fail = DMAIOMMUUnitBasePageTableFail;

    // The unit is only started when its table walks are coherent (see
    // __CheckHardwareSupport), so the page tables need no flush.
    unit->Stage2.Flush = NULL;
}

oserr_t
SMMUv3SpaceCreate(
    _In_    void*  unitContext,
    _InOut_ void** spaceOut)
{
    SMMUv3Unit_t*  unit = unitContext;
    SMMUv3Space_t* space;
    uint32_t       vmid;
    oserr_t        status;

    if (!DMAIOMMUUnitBaseIsReady(&unit->Base)) {
        WARNING("SMMUv3SpaceCreate: unit at %llx is not ready", unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    status = __FindFreeVMID(unit, &vmid);
    if (status != OS_EOK) {
        WARNING("SMMUv3SpaceCreate: all %u VMIDs are in use at %llx",
                unit->VMIDCount, unit->Description.RegisterBase);
        return status;
    }

    space = kmalloc(sizeof(SMMUv3Space_t));
    if (space == NULL) {
        ERROR("SMMUv3SpaceCreate: allocating space at %llx failed", unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(space, 0, sizeof(SMMUv3Space_t));
    space->Unit = unit;
    space->VMID = vmid;
    ELEMENT_INIT(&space->Link, 0, space);

    status = DMAIOMMUPageTableCreate(&space->Table, &unit->Stage2);
    if (status != OS_EOK) {
        ERROR("SMMUv3SpaceCreate: creating page table for VMID %u at %llx failed: %u",
              vmid, unit->Description.RegisterBase, status);
        kfree(space);
        return status;
    }

    if (list_append(&unit->Base.Spaces, &space->Link) != 0) {
        // List insertion cannot fail for these valid bounded records. If it
        // ever does, keep the root page table allocated so the pool stays sane.
        ERROR("SMMUv3SpaceCreate: space insertion at %llx failed", unit->Description.RegisterBase);
        return DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
    }

    unit->VMIDs[vmid / 64U] |= 1ULL << (vmid % 64U);
    *spaceOut = space;
    TRACE("SMMUv3SpaceCreate: created VMID %u at %llx", vmid, unit->Description.RegisterBase);
    return OS_EOK;
}

void
SMMUv3SpaceDestroy(
    _In_ void* unitContext,
    _In_ void* spaceContext)
{
    SMMUv3Unit_t*  unit = unitContext;
    SMMUv3Space_t* space = spaceContext;
    oserr_t        status;

    // Require all device connections and mapping reservations to be gone first
    // so hardware is never left walking a freed page-table tree.
    if (space->HasConnection || space->Table.MappingCount != 0) {
        ERROR("SMMUv3SpaceDestroy: VMID %u at %llx is still in use, %u mappings, connection %u",
              space->VMID, unit->Description.RegisterBase, space->Table.MappingCount,
              (uint32_t)space->HasConnection);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    status = DMAIOMMUPageTableDestroy(&space->Table);
    if (status != OS_EOK) {
        ERROR("SMMUv3SpaceDestroy: freeing page tables for VMID %u at %llx failed: %u",
              space->VMID, unit->Description.RegisterBase, status);
        return;
    }

    if (list_remove(&unit->Base.Spaces, &space->Link) != 0) {
        ERROR("SMMUv3SpaceDestroy: unlinking VMID %u failed", space->VMID);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
        return;
    }

    unit->VMIDs[space->VMID / 64U] &= ~(1ULL << (space->VMID % 64U));
    TRACE("SMMUv3SpaceDestroy: released VMID %u at %llx",
          space->VMID, unit->Description.RegisterBase);
    kfree(space);
}

// Checks the global error registers before each leaf entry is written.
static oserr_t
__MappingCheck(
    _In_ void* spaceContext)
{
    SMMUv3Space_t* space = spaceContext;

    return SMMUv3FaultCheck(space->Unit);
}

// Runs the VMID TLB invalidation of the space. For a new invalidation the
// batch is filled first. SMMUv3CommandBatchRun then submits the batch once and
// waits for its CMD_SYNC, or only waits when an earlier call submitted it.
static oserr_t
__MappingInvalidate(
    _In_ void*                                 spaceContext,
    _In_ void*                                 invalidation,
    _In_ enum DMAIOMMUTableMappingInvalidation start,
    _In_ const DMAIOMMUDeadline_t*             deadline)
{
    SMMUv3Space_t*        space = spaceContext;
    SMMUv3CommandBatch_t* batch = invalidation;

    if (start == DMAIOMMUTableMappingInvalidationNew) {
        SMMUv3CommandBatchPrepareTLBInvalidation(batch, space->VMID);
    }
    return SMMUv3CommandBatchRun(space->Unit, batch, deadline);
}

// A batch is waiting from its submission until SMMUv3CommandBatchRun sees its
// CMD_SYNC finish.
static bool
__MappingIsWaiting(
    _In_ const void* invalidation)
{
    const SMMUv3CommandBatch_t* batch = invalidation;

    return batch->State == SMMUv3BatchSubmitted;
}

// The SMMUv3 parts of the shared mapping steps. Table entries may change at
// any time, so there is no WaitReady.
static const DMAIOMMUTableMappingOps_t g_mappingOps = {
    .WaitReady = NULL,
    .Check = __MappingCheck,
    .Invalidate = __MappingInvalidate,
    .IsWaiting = __MappingIsWaiting
};

oserr_t
SMMUv3MappingPrepare(
    _In_    void*                          spaceContext,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         mappingOut)
{
    SMMUv3Space_t*   space = spaceContext;
    SMMUv3Mapping_t* mapping;
    oserr_t          status;

    mapping = kmalloc(sizeof(SMMUv3Mapping_t));
    if (mapping == NULL) {
        ERROR("SMMUv3MappingPrepare: allocating mapping for VMID %u at %llx failed",
              space->VMID, space->Unit->Description.RegisterBase);
        return OS_EOOM;
    }
    
    memset(mapping, 0, sizeof(SMMUv3Mapping_t));
    
    // Pre-allocate all worst-case intermediate directory pages now so later
    // Install calls write entries directly without risking out-of-memory errors.
    status = DMAIOMMUPageTableMappingReserve(&space->Table, config, &mapping->Base.Table);
    if (status != OS_EOK) {
        ERROR("SMMUv3MappingPrepare: reserving page tables for VMID %u at %llx failed: %u",
              space->VMID, space->Unit->Description.RegisterBase, status);
        
        // If freeing leftover spare pages failed, keep mapping allocated so
        // those pool entries are not leaked before unit teardown.
        if (!DMAIOMMUPageTableMappingHoldsPages(&mapping->Base.Table)) {
            kfree(mapping);
        }
        return status;
    }

    *mappingOut = mapping;
    return OS_EOK;
}

oserr_t
SMMUv3MappingInstall(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    SMMUv3Space_t*   space = spaceContext;
    SMMUv3Mapping_t* mapping = mappingContext;
    oserr_t          status;

    status = DMAIOMMUTableMappingInstall(
        &space->Table,
        &mapping->Base,
        &g_mappingOps,
        space,
        &mapping->Batch,
        timeoutNs
    );
    if (status != OS_EOK) {
        return status;
    }

    TRACE("SMMUv3MappingInstall: VMID %u at %llx mapped %llx bytes at device address %llx",
          space->VMID, space->Unit->Description.RegisterBase,
          mapping->Base.Table.Config->Length, mapping->Base.Table.Config->DeviceAddress);
    return OS_EOK;
}

oserr_t
SMMUv3MappingRemove(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    SMMUv3Space_t*   space = spaceContext;
    SMMUv3Mapping_t* mapping = mappingContext;
    oserr_t          status;

    status = DMAIOMMUTableMappingRemove(
        &space->Table,
        &mapping->Base,
        &g_mappingOps,
        space,
        &mapping->Batch,
        timeoutNs
    );
    if (status != OS_EOK) {
        return status;
    }

    TRACE("SMMUv3MappingRemove: VMID %u at %llx unmapped %llx bytes at device address %llx",
          space->VMID, space->Unit->Description.RegisterBase,
          mapping->Base.Table.Config->Length, mapping->Base.Table.Config->DeviceAddress);
    return OS_EOK;
}

void
SMMUv3MappingDestroy(
    _In_ void* spaceContext,
    _In_ void* mappingContext)
{
    SMMUv3Space_t*   space = spaceContext;
    SMMUv3Mapping_t* mapping = mappingContext;
    oserr_t          status;

    // The shared step refuses a mapping that is not prepared or removed and
    // fails the unit. In both error cases the record must stay allocated.
    status = DMAIOMMUTableMappingDestroy(&space->Table, &mapping->Base);
    if (status != OS_EOK) {
        ERROR("SMMUv3MappingDestroy: keeping the mapping record of VMID %u at %llx: %u",
              space->VMID, space->Unit->Description.RegisterBase, status);
        return;
    }
    kfree(mapping);
}
