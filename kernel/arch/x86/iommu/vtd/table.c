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
 * Intel VT-d address spaces and DMA mappings (docs/iommu-patch-5b.md, D7).
 *
 * An address space of a VT-d unit is a domain. Its second-level page table
 * translates device addresses to physical addresses, and its domain ID tags
 * the translations the unit caches in its IOTLB. The shared page table builder
 * writes the tables in the VT-d format of this file. The shared mapping steps
 * (dma/iommu/mapping.c) install and remove mappings, and this file gives them
 * the VT-d parts: the queue error check and an IOTLB invalidation of the whole
 * domain after the leaves are written or cleared.
 */

#define __MODULE "VTD"

#include <arch/x86/device.h>
#include <debug.h>
#include <heap.h>
#include <string.h>

#include "private.h"

// Entry that links the next 4 KiB table. VT-d uses the same entry at every
// level above the leaf: both permissions and the table address. The unit
// checks read and write permission at every level of the walk, so a table
// entry allows both and the leaf decides what the device may do. Linux writes
// the same entry (vtdss_pt_install_table).
static uint64_t
__EncodeTable(
    _In_ uint64_t     tableAddress,
    _In_ unsigned int level)
{
    (void)level;
    return tableAddress | VTD_PAGE_READ | VTD_PAGE_WRITE;
}

// Leaf entry for one 4 KiB page. Read and write permission follow direction
// exactly, as described at EncodeLeaf in page-table.h, so a write-only
// mapping stays write-only (D7). kind is ignored: VT-d second-level entries
// have no memory type, so a page of device registers gets the same entry as a
// page of RAM. The snoop bit stays clear, and VT-d has no execute bit here.
static uint64_t
__EncodeLeaf(
    _In_ uint64_t              pageAddress,
    _In_ enum DMADirection     direction,
    _In_ enum DMAIOMMUPageKind kind)
{
    uint64_t permissions = 0;

    (void)kind;
    if (direction != DMAFromDevice) {
        permissions |= VTD_PAGE_READ;
    }
    if (direction != DMAToDevice) {
        permissions |= VTD_PAGE_WRITE;
    }
    return pageAddress | permissions;
}

// An entry above the leaf table links a table when it holds both permissions
// and no large page bit, which is the entry __EncodeTable writes. Any other
// entry that is not empty means the table is damaged.
static bool
__IsTable(
    _In_ uint64_t     entry,
    _In_ unsigned int level)
{
    (void)level;
    return (entry & (VTD_PAGE_READ | VTD_PAGE_WRITE)) == (VTD_PAGE_READ | VTD_PAGE_WRITE) &&
           (entry & VTD_PAGE_LARGE) == 0;
}

// Physical address of the next table, held in bits 51:12.
static uint64_t
__GetAddress(
    _In_ uint64_t entry)
{
    return entry & VTD_PAGE_ADDRESS_MASK;
}

// 4 levels translate 48 address bits (address width 2 in the context entry).
static const DMAIOMMUPageTableFormat_t g_format4Levels = {
    .Levels      = 4U,
    .EncodeTable = __EncodeTable,
    .EncodeLeaf  = __EncodeLeaf,
    .IsTable     = __IsTable,
    .GetAddress  = __GetAddress
};

// 3 levels translate 39 address bits (address width 1 in the context entry).
static const DMAIOMMUPageTableFormat_t g_format3Levels = {
    .Levels      = 3U,
    .EncodeTable = __EncodeTable,
    .EncodeLeaf  = __EncodeLeaf,
    .IsTable     = __IsTable,
    .GetAddress  = __GetAddress
};

static void
__TableBarrier(void)
{
    __VTDBarrier();
}

// Flush hook of the page table builder for units whose table walks are not
// coherent. context is the unit base and is not needed.
static void
__FlushTables(
    _In_ void*       context,
    _In_ const void* entries,
    _In_ size_t      length)
{
    (void)context;
    X86CacheFlushRange(entries, length);
}

void
VTDTableInitialize(
    _In_ VTDUnit_t* unit)
{
    unit->Tables.Context = &unit->Base;
    unit->Tables.UnitAddress = unit->Description.RegisterBase;
    unit->Tables.Format = unit->TableLevels == 4U ? &g_format4Levels : &g_format3Levels;
    unit->Tables.Memory = &unit->Base.Memory;
    unit->Tables.AddressLimit = unit->AddressLimit;
    unit->Tables.PhysicalLimit = unit->PhysicalLimit;
    unit->Tables.Barrier = __TableBarrier;
    unit->Tables.Fail = DMAIOMMUUnitBasePageTableFail;

    // __CheckHardwareSupport in unit.c refused a unit that needs the flush on
    // a CPU without clflush and mfence (D5).
    unit->Tables.Flush = unit->CoherentWalks ? NULL : __FlushTables;
}

void
VTDTableFlush(
    _In_ VTDUnit_t*  unit,
    _In_ const void* address,
    _In_ size_t      length)
{
    if (!unit->CoherentWalks) {
        X86CacheFlushRange(address, length);
    }
}

// Finds the lowest domain ID that no space uses. Bit 0 of the bitmap is set
// at create, so the search starts at 1 and ID 0 is never given out.
static oserr_t
__FindFreeDomainID(
    _In_  VTDUnit_t* unit,
    _Out_ uint16_t*  domainIDOut)
{
    for (uint32_t id = 1; id < unit->DomainCount; id++) {
        if ((unit->DomainIDs[id / 64U] & (1ULL << (id % 64U))) == 0) {
            *domainIDOut = (uint16_t)id;
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
VTDSpaceCreate(
    _In_    void*  unitContext,
    _InOut_ void** spaceOut)
{
    VTDUnit_t*  unit = unitContext;
    VTDSpace_t* space;
    uint16_t    domainID;
    oserr_t     status;

    if (!DMAIOMMUUnitBaseIsReady(&unit->Base)) {
        WARNING("VTDSpaceCreate: unit at %llx is not ready", unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    status = __FindFreeDomainID(unit, &domainID);
    if (status != OS_EOK) {
        WARNING("VTDSpaceCreate: all %u domain IDs are in use at %llx",
                unit->DomainCount - 1U, unit->Description.RegisterBase);
        return status;
    }

    space = kmalloc(sizeof(VTDSpace_t));
    if (space == NULL) {
        ERROR("VTDSpaceCreate: allocating space at %llx failed", unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(space, 0, sizeof(VTDSpace_t));
    space->Unit = unit;
    space->DomainID = domainID;
    ELEMENT_INIT(&space->Link, 0, space);

    // The root page is zeroed, and flushed for a unit without coherent walks,
    // so the space maps nothing yet. No context entry points to it.
    status = DMAIOMMUPageTableCreate(&space->Table, &unit->Tables);
    if (status != OS_EOK) {
        ERROR("VTDSpaceCreate: creating the page table of domain %u at %llx failed: %u",
              (uint32_t)domainID, unit->Description.RegisterBase, status);
        kfree(space);
        return status;
    }

    if (list_append(&unit->Base.Spaces, &space->Link) != 0) {
        // Appending a valid element cannot fail. If it ever does, keep the
        // root page allocated so the pool stays consistent.
        ERROR("VTDSpaceCreate: adding domain %u to the spaces of %llx failed",
              (uint32_t)domainID, unit->Description.RegisterBase);
        return DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
    }

    unit->DomainIDs[domainID / 64U] |= 1ULL << (domainID % 64U);
    *spaceOut = space;
    TRACE("VTDSpaceCreate: created domain %u at %llx", (uint32_t)domainID, unit->Description.RegisterBase);
    return OS_EOK;
}

void
VTDSpaceDestroy(
    _In_ void* unitContext,
    _In_ void* spaceContext)
{
    VTDUnit_t*  unit = unitContext;
    VTDSpace_t* space = spaceContext;
    oserr_t     status;

    // Every connection and mapping must be gone first, so the unit never
    // walks a freed page table.
    if (space->Connection != NULL || space->Table.MappingCount != 0) {
        ERROR("VTDSpaceDestroy: domain %u at %llx is still in use, %u mappings, connection %p",
              (uint32_t)space->DomainID, unit->Description.RegisterBase, space->Table.MappingCount,
              (void*)space->Connection);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    status = DMAIOMMUPageTableDestroy(&space->Table);
    if (status != OS_EOK) {
        ERROR("VTDSpaceDestroy: freeing the page table of domain %u at %llx failed: %u",
              (uint32_t)space->DomainID, unit->Description.RegisterBase, status);
        return;
    }

    if (list_remove(&unit->Base.Spaces, &space->Link) != 0) {
        ERROR("VTDSpaceDestroy: removing domain %u from the spaces of %llx failed",
              (uint32_t)space->DomainID, unit->Description.RegisterBase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
        return;
    }

    unit->DomainIDs[space->DomainID / 64U] &= ~(1ULL << (space->DomainID % 64U));
    TRACE("VTDSpaceDestroy: released domain %u at %llx",
          (uint32_t)space->DomainID, unit->Description.RegisterBase);
    kfree(space);
}

// Check call of the shared mapping steps: looks for queue errors before each
// leaf is written.
static oserr_t
__MappingCheck(
    _In_ void* spaceContext)
{
    VTDSpace_t* space = spaceContext;

    return VTDQueueCheck(space->Unit);
}

// Invalidate call of the shared mapping steps: drops the cached translations
// of the whole domain (D7). For a new invalidation the batch is filled first.
// VTDQueueBatchRun then submits the batch once and waits for its wait entry,
// or only waits when an earlier call submitted it. The queue code sets the
// drain bits where the unit has them, so a remove also waits for reads and
// writes in flight.
static oserr_t
__MappingInvalidate(
    _In_ void*                                 spaceContext,
    _In_ void*                                 invalidation,
    _In_ enum DMAIOMMUTableMappingInvalidation start,
    _In_ const DMAIOMMUDeadline_t*             deadline)
{
    VTDSpace_t* space = spaceContext;
    VTDBatch_t* batch = invalidation;

    if (start == DMAIOMMUTableMappingInvalidationNew) {
        VTDQueueBatchPrepareDomain(space->Unit, batch, space->DomainID);
    }
    return VTDQueueBatchRun(space->Unit, batch, deadline);
}

// A batch is waiting from its submission until VTDQueueBatchRun sees its wait
// entry done.
static bool
__MappingIsWaiting(
    _In_ const void* invalidation)
{
    const VTDBatch_t* batch = invalidation;

    return batch->State == VTDBatchSubmitted;
}

// The VT-d parts of the shared mapping steps. Table entries may change at any
// time, so there is no WaitReady.
static const DMAIOMMUTableMappingOps_t g_mappingOps = {
    .WaitReady = NULL,
    .Check = __MappingCheck,
    .Invalidate = __MappingInvalidate,
    .IsWaiting = __MappingIsWaiting
};

oserr_t
VTDMappingPrepare(
    _In_    void*                          spaceContext,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         mappingOut)
{
    VTDSpace_t*   space = spaceContext;
    VTDMapping_t* mapping;
    oserr_t       status;

    mapping = kmalloc(sizeof(VTDMapping_t));
    if (mapping == NULL) {
        ERROR("VTDMappingPrepare: allocating a mapping of domain %u at %llx failed",
              (uint32_t)space->DomainID, space->Unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(mapping, 0, sizeof(VTDMapping_t));

    // Reserve every table page the mapping may need now, so install never
    // runs out of memory while it writes entries the unit can see.
    status = DMAIOMMUPageTableMappingReserve(&space->Table, config, &mapping->Base.Table);
    if (status != OS_EOK) {
        ERROR("VTDMappingPrepare: reserving page tables of domain %u at %llx failed: %u",
              (uint32_t)space->DomainID, space->Unit->Description.RegisterBase, status);

        // If returning the spare pages failed, keep the record, so the pages
        // it holds are not lost before the unit is destroyed.
        if (!DMAIOMMUPageTableMappingHoldsPages(&mapping->Base.Table)) {
            kfree(mapping);
        }
        return status;
    }

    *mappingOut = mapping;
    return OS_EOK;
}

oserr_t
VTDMappingInstall(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    VTDSpace_t*   space = spaceContext;
    VTDMapping_t* mapping = mappingContext;
    oserr_t       status;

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

    TRACE("VTDMappingInstall: domain %u at %llx mapped %llx bytes at device address %llx",
          (uint32_t)space->DomainID, space->Unit->Description.RegisterBase,
          mapping->Base.Table.Config->Length, mapping->Base.Table.Config->DeviceAddress);
    return OS_EOK;
}

oserr_t
VTDMappingRemove(
    _In_ void*    spaceContext,
    _In_ void*    mappingContext,
    _In_ uint64_t timeoutNs)
{
    VTDSpace_t*   space = spaceContext;
    VTDMapping_t* mapping = mappingContext;
    oserr_t       status;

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

    TRACE("VTDMappingRemove: domain %u at %llx unmapped %llx bytes at device address %llx",
          (uint32_t)space->DomainID, space->Unit->Description.RegisterBase,
          mapping->Base.Table.Config->Length, mapping->Base.Table.Config->DeviceAddress);
    return OS_EOK;
}

void
VTDMappingDestroy(
    _In_ void* spaceContext,
    _In_ void* mappingContext)
{
    VTDSpace_t*   space = spaceContext;
    VTDMapping_t* mapping = mappingContext;
    oserr_t       status;

    // The shared step refuses a mapping that is not prepared or removed and
    // fails the unit. In every error case the record must stay allocated.
    status = DMAIOMMUTableMappingDestroy(&space->Table, &mapping->Base);
    if (status != OS_EOK) {
        ERROR("VTDMappingDestroy: keeping the mapping record of domain %u at %llx: %u",
              (uint32_t)space->DomainID, space->Unit->Description.RegisterBase, status);
        return;
    }
    kfree(mapping);
}
