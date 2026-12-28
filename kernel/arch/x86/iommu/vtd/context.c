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
 * Intel VT-d root and context tables, and the requester IDs of devices
 * (docs/iommu-patch-5b.md, D8).
 *
 * A PCI device sends its requester ID (bus, device and function number) with
 * every DMA access. The unit takes the root entry of the bus, which points to
 * the context table of the bus, and in it the context entry of the device and
 * function. A present context entry names the domain ID and the page table
 * the access is translated with. A requester whose root entry or context
 * entry is not present is blocked, and its accesses are recorded as faults.
 *
 * A connection reserves its requester IDs at prepare and keeps them until it
 * is destroyed, so two address spaces never hold the same requester. Context
 * table pages are taken at prepare, linked at connect and kept until the unit
 * is destroyed.
 *
 * A function that firmware still uses can be passed through from the start of the
 * unit until its first connect (docs/iommu-passthrough-until-connect.md). Its
 * context entry then lets every access through untranslated. The start writes
 * these entries, and the connect removes the entry of a function before it writes
 * the one of the space.
 */

#define __MODULE "VTD"

#include <debug.h>
#include <heap.h>
#include <string.h>

#include "private.h"

// The bus of a requester ID (bits 15:8), the index of its root entry.
static uint32_t
__RequesterBus(
    _In_ uint16_t requesterID)
{
    return (uint32_t)requesterID >> 8;
}

// The device and function of a requester ID (bits 7:0), the index of its
// context entry.
static uint32_t
__RequesterFunction(
    _In_ uint16_t requesterID)
{
    return (uint32_t)requesterID & 0xFFU;
}

static bool
__IsReserved(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    VTDContextTable_t* table = &unit->ContextTables[__RequesterBus(requesterID)];
    uint32_t           function = __RequesterFunction(requesterID);

    return (table->Reserved[function / 64U] & (1ULL << (function % 64U))) != 0;
}

static void
__Reserve(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    VTDContextTable_t* table = &unit->ContextTables[__RequesterBus(requesterID)];
    uint32_t           function = __RequesterFunction(requesterID);

    table->Reserved[function / 64U] |= 1ULL << (function % 64U);
}

static void
__Release(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    VTDContextTable_t* table = &unit->ContextTables[__RequesterBus(requesterID)];
    uint32_t           function = __RequesterFunction(requesterID);

    table->Reserved[function / 64U] &= ~(1ULL << (function % 64U));
}

// The 16-byte context entry of a requester, in the context table of its bus.
// The table must be allocated.
static volatile uint64_t*
__ContextEntry(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    VTDContextTable_t* table = &unit->ContextTables[__RequesterBus(requesterID)];

    return (volatile uint64_t*)table->Block.VirtualAddress + __RequesterFunction(requesterID) * VTD_CONTEXT_WORDS;
}

// Checks the whole list before anything is allocated or reserved. The count is
// at most VTD_MAX_HARDWARE_IDS, so the pairwise duplicate check stays short.
static oserr_t
__ValidateHardwareIDs(
    _In_ VTDUnit_t*      unit,
    _In_ const uint32_t* hardwareIDs,
    _In_ uint32_t        hardwareIDCount)
{
    if (hardwareIDs == NULL || hardwareIDCount == 0 || hardwareIDCount > VTD_MAX_HARDWARE_IDS) {
        ERROR("__ValidateHardwareIDs: missing requester list or invalid count %u at %llx",
              hardwareIDCount, unit->Description.RegisterBase);
        return OS_EINVALPARAMS;
    }

    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t requesterID = hardwareIDs[index];

        if (requesterID > VTD_MAX_REQUESTER_ID) {
            WARNING("__ValidateHardwareIDs: hardware ID %x at %llx is not a PCI requester ID",
                    requesterID, unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }

        if (__IsReserved(unit, (uint16_t)requesterID)) {
            WARNING("__ValidateHardwareIDs: requester %x is already in use at %llx",
                    requesterID, unit->Description.RegisterBase);
            return OS_EEXISTS;
        }

        for (uint32_t previous = 0; previous < index; previous++) {
            if (hardwareIDs[previous] == requesterID) {
                ERROR("__ValidateHardwareIDs: requester %x is listed twice at %llx",
                      requesterID, unit->Description.RegisterBase);
                return OS_EINVALPARAMS;
            }
        }
    }
    return OS_EOK;
}

// Frees the context table pages that a failed prepare allocated. None of them
// was linked, so the unit never read them.
static oserr_t
__FreeNewContextTables(
    _In_ VTDUnit_t*     unit,
    _In_ const uint8_t* newBuses,
    _In_ uint32_t       newBusCount)
{
    for (uint32_t index = 0; index < newBusCount; index++) {
        VTDContextTable_t* table = &unit->ContextTables[newBuses[index]];
        oserr_t            status;

        status = DMAIOMMUMemoryFree(&unit->Base.Memory, &table->Block);
        if (status != OS_EOK) {
            ERROR("__FreeNewContextTables: freeing the context table of bus %u at %llx failed: %u",
                  (uint32_t)newBuses[index], unit->Description.RegisterBase, status);
            return DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
        table->State = VTDContextTableMissing;
    }
    return OS_EOK;
}

// Allocates the context table page of a bus that has none. The pool hands out
// zeroed pages, so every entry of a new table is not present.
static oserr_t
__AllocateContextTable(
    _In_ VTDUnit_t* unit,
    _In_ uint32_t   bus)
{
    VTDContextTable_t* table = &unit->ContextTables[bus];
    oserr_t            status;

    status = DMAIOMMUMemoryAllocate(
        &unit->Base.Memory,
        DMA_IOMMU_MEMORY_PAGE_SIZE,
        DMA_IOMMU_MEMORY_PAGE_SIZE,
        &table->Block
    );
    if (status != OS_EOK) {
        ERROR("__AllocateContextTable: allocating the context table of bus %u at %llx failed: %u",
              bus, unit->Description.RegisterBase, status);
        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
        return status;
    }
    table->State = VTDContextTableAllocated;
    return OS_EOK;
}

// Allocates the context table page of every bus in the list that has none. Each
// bus that gets a page here is added to newBuses, so a failed prepare can free
// exactly those. One requester adds at most one bus, so newBuses needs
// hardwareIDCount entries.
static oserr_t
__AllocateContextTables(
    _In_    VTDUnit_t*      unit,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _Out_   uint8_t*        newBuses,
    _InOut_ uint32_t*       newBusCount)
{
    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t bus = __RequesterBus((uint16_t)hardwareIDs[index]);
        oserr_t  status;

        if (unit->ContextTables[bus].State != VTDContextTableMissing) {
            continue;
        }

        status = __AllocateContextTable(unit, bus);
        if (status != OS_EOK) {
            return status;
        }
        newBuses[*newBusCount] = (uint8_t)bus;
        (*newBusCount)++;
    }
    return OS_EOK;
}

oserr_t
VTDHardwareIDsPrepare(
    _In_    void*           spaceContext,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut)
{
    VTDSpace_t*      space = spaceContext;
    VTDUnit_t*       unit = space->Unit;
    VTDConnection_t* connection;
    uint8_t          newBuses[VTD_MAX_HARDWARE_IDS];
    uint32_t         newBusCount = 0;
    oserr_t          status;
    oserr_t          cleanupStatus;

    // Prepare runs in this order, and writes nothing the unit reads:
    // 1. Refuse a space that already has its connection. The generic DMA
    //    layer prepares one connection with every requester of the space.
    // 2. Check every requester ID. This only reads the reservations.
    // 3. Allocate the connection record.
    // 4. Allocate the missing context table pages. They stay unlinked until
    //    connect.
    // 5. Mark the requester IDs reserved. Nothing can fail after step 4, so a
    //    failed prepare never leaves a reservation behind.
    if (space->Connection != NULL) {
        WARNING("VTDHardwareIDsPrepare: domain %u at %llx already has a connection",
                (uint32_t)space->DomainID, unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    status = __ValidateHardwareIDs(unit, hardwareIDs, hardwareIDCount);
    if (status != OS_EOK) {
        return status;
    }

    connection = kmalloc(sizeof(VTDConnection_t) + hardwareIDCount * sizeof(uint16_t));
    if (connection == NULL) {
        ERROR("VTDHardwareIDsPrepare: allocating a connection of domain %u at %llx failed",
              (uint32_t)space->DomainID, unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(connection, 0, sizeof(VTDConnection_t));
    connection->Space = space;
    connection->Count = hardwareIDCount;
    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        connection->RequesterIDs[index] = (uint16_t)hardwareIDs[index];
    }

    status = __AllocateContextTables(unit, hardwareIDs, hardwareIDCount, newBuses, &newBusCount);
    if (status != OS_EOK) {
        cleanupStatus = __FreeNewContextTables(unit, newBuses, newBusCount);
        kfree(connection);
        return cleanupStatus != OS_EOK ? cleanupStatus : status;
    }

    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        __Reserve(unit, connection->RequesterIDs[index]);
    }

    space->Connection = connection;
    *connectionOut = connection;
    TRACE("VTDHardwareIDsPrepare: reserved %u requesters for domain %u at %llx",
          hardwareIDCount, (uint32_t)space->DomainID, unit->Description.RegisterBase);
    return OS_EOK;
}

// Links the context table of a bus into the root table, unless an earlier
// connect or the start did. The page must be allocated. For a unit without
// coherent walks the zeroed page is flushed first, so the unit never reads old
// memory through the new root entry. The root entry is one 64-bit store
// (address and present bit), and word 1 of the entry stays zero.
static oserr_t
__LinkContextTable(
    _In_ VTDUnit_t* unit,
    _In_ uint32_t   bus)
{
    VTDContextTable_t* table = &unit->ContextTables[bus];
    volatile uint64_t* root;

    if (table->State == VTDContextTableLinked) {
        return OS_EOK;
    }

    if (table->State != VTDContextTableAllocated) {
        ERROR("__LinkContextTable: bus %u at %llx has no context table to link",
              bus, unit->Description.RegisterBase);
        return DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
    }

    VTDTableFlush(unit, table->Block.VirtualAddress, table->Block.Length);
    __VTDBarrier();

    root = (volatile uint64_t*)unit->RootTable.VirtualAddress + bus * VTD_ROOT_ENTRY_WORDS;
    root[0] = table->Block.PhysicalAddress | VTD_ROOT_ENTRY_PRESENT;
    VTDTableFlush(unit, (const void*)root, VTD_ROOT_ENTRY_WORDS * sizeof(uint64_t));
    table->State = VTDContextTableLinked;
    return OS_EOK;
}

// Writes the context entry of one requester. target is word 0 without the
// present bit: the translation type and, for type 0, the page table root.
// Word 1 (address width and domain ID) is written first, then a barrier, then
// word 0 with the present bit. x86 keeps the two stores in this order and the
// barrier stops the compiler from swapping them, so a unit whose walks are
// coherent never sees the present bit together with an old word 1. Both words
// lie in one cache line, so the flush for a unit without coherent walks writes
// them to memory together. Fault processing disable stays 0 (faults are
// recorded). Linux writes the same fields in the same order
// (domain_context_mapping_one, context_setup_pass_through, context_set_present).
static void
__WriteContextEntry(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID,
    _In_ uint64_t   target,
    _In_ uint32_t   tableLevels,
    _In_ uint16_t   domainID)
{
    volatile uint64_t* entry = __ContextEntry(unit, requesterID);

    entry[1] = VTD_CONTEXT_WIDTH(tableLevels) | ((uint64_t)domainID << VTD_CONTEXT_DOMAIN_SHIFT);
    __VTDBarrier();
    entry[0] = target | VTD_CONTEXT_PRESENT;
    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));
}

// Clears the present bit of a requester's context entry and leaves the other
// fields. From here on the unit blocks the requester, apart from what it still
// has cached. Linux clears the present bit alone too, and the rest only after
// the invalidation (domain_context_clear_one).
static void
__ClearPresentBit(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    volatile uint64_t* entry = __ContextEntry(unit, requesterID);

    entry[0] = entry[0] & ~VTD_CONTEXT_PRESENT;
    __VTDBarrier();
    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));
}

// Clears what is left of a context entry once the unit has dropped its cached
// copy, so a later connect starts from an empty entry.
static void
__ClearContextEntry(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    volatile uint64_t* entry = __ContextEntry(unit, requesterID);

    entry[0] = 0;
    entry[1] = 0;
    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));
}

// Returns the most table levels that the capability register lists. The probe
// refused a unit that lists neither 3 nor 4 levels.
static uint32_t
__MostTableLevels(
    _In_ VTDUnit_t* unit)
{
    if ((unit->Capability & VTD_CAP_TABLE_57BIT) != 0) {
        return 5;
    }
    return (unit->Capability & VTD_CAP_TABLE_48BIT) != 0 ? 4 : 3;
}

// The start calls this before it writes any register, so the unit can't read
// the tables yet and the order of the writes does not matter.
// The entries need no invalidation of their own. The start gives the unit the
// address of the root table later, then drops everything in both caches, and
// only then turns translation on. Nothing from an older table is left when the
// first access is looked up.
// The address width of a pass through entry is the most table levels of the
// unit, and not the depth of Vali's domains. Linux writes the same
// (context_setup_pass_through), and its comment says that the hardware needs it.
oserr_t
VTDPassThroughWriteEntries(
    _In_ VTDUnit_t* unit)
{
    VTDPassThrough_t* list = &unit->PassThrough;
    oserr_t           status;

    for (uint32_t index = 0; index < list->Count; index++) {
        uint32_t bus = __RequesterBus(list->RequesterIDs[index]);

        // Several functions can be on one bus. Both calls log why they fail.
        if (unit->ContextTables[bus].State == VTDContextTableMissing) {
            status = __AllocateContextTable(unit, bus);
            if (status != OS_EOK) {
                return status;
            }
        }

        status = __LinkContextTable(unit, bus);
        if (status != OS_EOK) {
            return status;
        }

        __WriteContextEntry(
            unit,
            list->RequesterIDs[index],
            VTD_CONTEXT_PASS_THROUGH,
            __MostTableLevels(unit),
            VTD_PASS_THROUGH_DOMAIN_ID
        );
        list->States[index] = VTDPassThroughPresent;
    }
    return OS_EOK;
}

// Returns the pass through state of a requester, or NULL when it is not in the
// list of the unit.
static enum VTDPassThroughState*
__FindPassThroughState(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    for (uint32_t index = 0; index < unit->PassThrough.Count; index++) {
        if (unit->PassThrough.RequesterIDs[index] == requesterID) {
            return &unit->PassThrough.States[index];
        }
    }
    return NULL;
}

// Runs one batch for the requester at connection->Index: a context cache
// invalidation that names contextDomainID, and an IOTLB invalidation of
// domainID. Waits until it is done. A batch that an earlier call of the same
// step left submitted is only waited for, never submitted again.
static oserr_t
__InvalidateRequester(
    _In_ VTDUnit_t*                unit,
    _In_ VTDConnection_t*          connection,
    _In_ uint16_t                  contextDomainID,
    _In_ uint16_t                  domainID,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    if (connection->Batch.State != VTDBatchSubmitted) {
        VTDQueueBatchPrepareDevice(
            unit,
            &connection->Batch,
            connection->RequesterIDs[connection->Index],
            contextDomainID,
            domainID
        );
    }

    status = VTDQueueBatchRun(unit, &connection->Batch, deadline);
    if (status != OS_EOK) {
        WARNING("__InvalidateRequester: invalidation for requester %x at %llx stopped: %u",
                (uint32_t)connection->RequesterIDs[connection->Index],
                unit->Description.RegisterBase, status);
    }
    return status;
}

// Sends a context cache invalidation for each requester, from connection->Index
// on, each with an IOTLB invalidation of the space's domain, and waits for
// each. Index moves on after each finished batch, so a call that stopped on a
// timeout goes on with the same requester next time.
static oserr_t
__InvalidateRequesters(
    _In_ VTDSpace_t*               space,
    _In_ VTDConnection_t*          connection,
    _In_ uint16_t                  contextDomainID,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    while (connection->Index < connection->Count) {
        status = __InvalidateRequester(space->Unit, connection, contextDomainID, space->DomainID, deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Index++;
    }
    return OS_EOK;
}

// Clears the present bit of each requester that is passed through. When there is
// one, the connection moves to the phase that __RemovePassThrough finishes.
// Nothing here waits, so this step never stops halfway.
static void
__BlockPassThrough(
    _In_ VTDUnit_t*       unit,
    _In_ VTDConnection_t* connection)
{
    for (uint32_t index = 0; index < connection->Count; index++) {
        enum VTDPassThroughState* state = __FindPassThroughState(unit, connection->RequesterIDs[index]);

        if (state == NULL || *state != VTDPassThroughPresent) {
            continue;
        }

        __ClearPresentBit(unit, connection->RequesterIDs[index]);
        *state = VTDPassThroughClearing;
        connection->Phase = VTDConnectionInvalidatePassThrough;
        connection->Index = 0;
    }
}

// Removes the pass through entries that __BlockPassThrough started on. For each
// one, from connection->Index on:
// 1. Drop the cached entry and the cached translations, and wait. Both are
//    tagged with the domain ID of the old entry, so both invalidations name
//    VTD_PASS_THROUGH_DOMAIN_ID. Linux takes the ID from the old entry too
//    (domain_context_clear_one).
// 2. Clear the rest of the entry. The unit no longer uses it.
// A call that stopped on a timeout goes on with the same requester next time.
// Requesters of the connection that are not passed through are skipped.
static oserr_t
__RemovePassThrough(
    _In_ VTDUnit_t*                unit,
    _In_ VTDConnection_t*          connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    for (; connection->Index < connection->Count; connection->Index++) {
        uint16_t                  requesterID = connection->RequesterIDs[connection->Index];
        enum VTDPassThroughState* state = __FindPassThroughState(unit, requesterID);

        if (state == NULL || *state != VTDPassThroughClearing) {
            continue;
        }

        status = __InvalidateRequester(
            unit,
            connection,
            VTD_PASS_THROUGH_DOMAIN_ID,
            VTD_PASS_THROUGH_DOMAIN_ID,
            deadline
        );
        if (status != OS_EOK) {
            return status;
        }

        __ClearContextEntry(unit, requesterID);
        *state = VTDPassThroughEnded;
        DEBUG("__RemovePassThrough: VT-d unit at %llx no longer passes %02x:%02x.%x through",
              unit->Description.RegisterBase, __RequesterBus(requesterID),
              __RequesterFunction(requesterID) >> 3, __RequesterFunction(requesterID) & 0x7U);
    }
    return OS_EOK;
}

oserr_t
VTDHardwareIDsConnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    VTDSpace_t*        space = spaceContext;
    VTDConnection_t*   connection = connectionContext;
    DMAIOMMUDeadline_t deadline;
    oserr_t            status;

    if (connection->Phase != VTDConnectionPrepared) {
        WARNING("VTDHardwareIDsConnect: domain %u at %llx cannot connect from phase %u",
                (uint32_t)space->DomainID, space->Unit->Description.RegisterBase, (uint32_t)connection->Phase);
        return OS_EBUSY;
    }

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // Connect runs in this order:
    // 1. Remove the entry of each requester that is passed through, and wait
    //    until the unit has dropped it. Linux never writes a new entry over a
    //    present one either (domain_context_mapping_one). The requester is
    //    blocked until step 2 writes its new entry. Afterwards the connection
    //    is in the phase it started from, as no entry of the space was written.
    //    Without such a requester this step does nothing.
    // 2. Link the context table of each bus that is not linked yet, then
    //    write the context entry of each requester. Nothing here waits, so
    //    this step never stops halfway.
    // 3. For each requester, drop what the unit cached about it and wait.
    //    The context cache invalidation names domain ID 0: before step 2 the
    //    requester had no present entry, and a unit in caching mode tags the
    //    "not present" answers it caches with domain ID 0.
    //    Linux does the same (context_present_cache_flush). A unit without
    //    caching mode cached nothing for the requester, so the invalidation
    //    drops nothing there. The IOTLB invalidation of the domain comes in
    //    the same batch. D8 asks for both on every unit.
    // In steps 1 and 3 the phase records the progress, so a disconnect after a
    // timeout knows which entries were written.
    __BlockPassThrough(space->Unit, connection);
    if (connection->Phase == VTDConnectionInvalidatePassThrough) {
        status = __RemovePassThrough(space->Unit, connection, &deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = VTDConnectionPrepared;
    }

    for (uint32_t index = 0; index < connection->Count; index++) {
        status = __LinkContextTable(space->Unit, __RequesterBus(connection->RequesterIDs[index]));
        if (status != OS_EOK) {
            return status;
        }
    }

    for (uint32_t index = 0; index < connection->Count; index++) {
        __WriteContextEntry(
            space->Unit,
            connection->RequesterIDs[index],
            space->Table.Root.PhysicalAddress,
            space->Unit->TableLevels,
            space->DomainID
        );
    }

    connection->Phase = VTDConnectionInvalidateNew;
    connection->Index = 0;
    status = __InvalidateRequesters(space, connection, 0, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    connection->Phase = VTDConnectionConnected;
    TRACE("VTDHardwareIDsConnect: %u requesters use domain %u at %llx",
          connection->Count, (uint32_t)space->DomainID, space->Unit->Description.RegisterBase);
    return OS_EOK;
}

oserr_t
VTDHardwareIDsDisconnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    VTDSpace_t*        space = spaceContext;
    VTDUnit_t*         unit = space->Unit;
    VTDConnection_t*   connection = connectionContext;
    DMAIOMMUDeadline_t deadline;
    oserr_t            status;

    if (connection->Phase == VTDConnectionDisconnected) {
        return OS_EOK;
    }

    // Nothing was written for a connection that never connected.
    if (connection->Phase == VTDConnectionPrepared) {
        connection->Phase = VTDConnectionDisconnected;
        return OS_EOK;
    }

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // A connect that ran out of time while it removed pass through entries has
    // written no entry of the space. Finish that step. All of its requesters are
    // blocked then, and the space's domain has nothing cached.
    if (connection->Phase == VTDConnectionInvalidatePassThrough) {
        status = __RemovePassThrough(unit, connection, &deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = VTDConnectionDisconnected;
        TRACE("VTDHardwareIDsDisconnect: %u requesters never reached domain %u at %llx",
              connection->Count, (uint32_t)space->DomainID, unit->Description.RegisterBase);
        return OS_EOK;
    }

    // Disconnect runs in this order:
    // 1. Clear the present bit of every entry. A batch that connect left in
    //    the queue needs no wait first: the queue runs its entries in order,
    //    so the first batch of step 2 finishes after it. Its record is reset,
    //    so step 2 prepares its own batches and never waits for connect's
    //    batch in place of one.
    // 2. For each requester, drop its cached context entry, which the unit
    //    tagged with the space's domain ID, and the cached translations of the
    //    domain, and wait. The queue code sets the drain bits of the IOTLB
    //    invalidation where the unit has them.
    // 3. Clear the rest of every entry.
    // Steps 1 and 3 never stop halfway. Step 2 keeps its progress in Index.
    if (connection->Phase == VTDConnectionInvalidateNew || connection->Phase == VTDConnectionConnected) {
        for (uint32_t index = 0; index < connection->Count; index++) {
            __ClearPresentBit(unit, connection->RequesterIDs[index]);
        }
        memset(&connection->Batch, 0, sizeof(connection->Batch));
        connection->Phase = VTDConnectionInvalidateOld;
        connection->Index = 0;
    }

    status = __InvalidateRequesters(space, connection, space->DomainID, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t index = 0; index < connection->Count; index++) {
        __ClearContextEntry(unit, connection->RequesterIDs[index]);
    }
    connection->Phase = VTDConnectionDisconnected;
    TRACE("VTDHardwareIDsDisconnect: %u requesters left domain %u at %llx",
          connection->Count, (uint32_t)space->DomainID, unit->Description.RegisterBase);
    return OS_EOK;
}

void
VTDHardwareIDsDestroy(
    _In_ void* spaceContext,
    _In_ void* connectionContext)
{
    VTDSpace_t*      space = spaceContext;
    VTDUnit_t*       unit = space->Unit;
    VTDConnection_t* connection = connectionContext;

    // Only the connection the space holds, and only once it never connected
    // or finished disconnecting, may release its requesters. Any other may
    // still have entries the unit reads, or belong to another space.
    if ((connection->Phase != VTDConnectionPrepared && connection->Phase != VTDConnectionDisconnected) ||
        space->Connection != connection) {
        ERROR("VTDHardwareIDsDestroy: connection of domain %u at %llx is active or belongs to another space, phase %u",
              (uint32_t)space->DomainID, unit->Description.RegisterBase, (uint32_t)connection->Phase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    for (uint32_t index = 0; index < connection->Count; index++) {
        __Release(unit, connection->RequesterIDs[index]);
    }
    space->Connection = NULL;
    kfree(connection);
}
