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

// Allocates the context table page of every bus in the list that has none.
// The pool hands out zeroed pages, so every entry of a new table is not
// present. Each bus that gets a page here is added to newBuses, so a failed
// prepare can free exactly those. One requester adds at most one bus, so
// newBuses needs hardwareIDCount entries.
static oserr_t
__AllocateContextTables(
    _In_    VTDUnit_t*      unit,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _Out_   uint8_t*        newBuses,
    _InOut_ uint32_t*       newBusCount)
{
    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t           bus = __RequesterBus((uint16_t)hardwareIDs[index]);
        VTDContextTable_t* table = &unit->ContextTables[bus];
        oserr_t            status;

        if (table->State != VTDContextTableMissing) {
            continue;
        }

        status = DMAIOMMUMemoryAllocate(
            &unit->Base.Memory,
            DMA_IOMMU_MEMORY_PAGE_SIZE,
            DMA_IOMMU_MEMORY_PAGE_SIZE,
            &table->Block
        );
        if (status != OS_EOK) {
            ERROR("__AllocateContextTables: allocating the context table of bus %u at %llx failed: %u",
                  bus, unit->Description.RegisterBase, status);
            if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
                DMAIOMMUUnitBaseFail(&unit->Base, status);
            }
            return status;
        }

        table->State = VTDContextTableAllocated;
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
// connect did. Prepare allocated the page. For a unit without coherent walks
// the zeroed page is flushed first, so the unit never reads old memory through
// the new root entry. The root entry is one 64-bit store (address and present
// bit), and word 1 of the entry stays zero.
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

// Writes the context entry of one requester, so it translates through the
// space. Word 1 (address width and domain ID) is written first, then a
// barrier, then word 0 with the table root and the present bit. x86 keeps the
// two stores in this order and the barrier stops the compiler from swapping
// them, so a unit whose walks are coherent never sees the present bit
// together with an old word 1. Both words lie in one cache line, so the flush
// for a unit without coherent walks writes them to memory together.
// Translation type 0 (through the page table) and fault processing disable 0
// (faults are recorded) are the zero bits of word 0. Linux writes the same
// fields in the same order (domain_context_mapping_one, context_set_present).
static void
__WriteContextEntry(
    _In_ VTDSpace_t* space,
    _In_ uint16_t    requesterID)
{
    VTDUnit_t*         unit = space->Unit;
    volatile uint64_t* entry = __ContextEntry(unit, requesterID);

    entry[1] = VTD_CONTEXT_WIDTH(unit->TableLevels) | ((uint64_t)space->DomainID << VTD_CONTEXT_DOMAIN_SHIFT);
    __VTDBarrier();
    entry[0] = space->Table.Root.PhysicalAddress | VTD_CONTEXT_PRESENT;
    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));
}

// Sends a context cache invalidation for each requester, from connection->Index
// on, each with an IOTLB invalidation of the space's domain, and waits for
// each. A batch that an earlier call of the same step left submitted is only
// waited for, never submitted again. Index moves on after each finished batch,
// so a call that stopped on a timeout goes on with the same requester next
// time.
static oserr_t
__InvalidateRequesters(
    _In_ VTDSpace_t*               space,
    _In_ VTDConnection_t*          connection,
    _In_ uint16_t                  contextDomainID,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    VTDUnit_t* unit = space->Unit;
    oserr_t    status;

    while (connection->Index < connection->Count) {
        if (connection->Batch.State != VTDBatchSubmitted) {
            VTDQueueBatchPrepareDevice(
                unit,
                &connection->Batch,
                connection->RequesterIDs[connection->Index],
                contextDomainID,
                space->DomainID
            );
        }

        status = VTDQueueBatchRun(unit, &connection->Batch, deadline);
        if (status != OS_EOK) {
            WARNING("__InvalidateRequesters: invalidation for requester %x at %llx stopped: %u",
                    (uint32_t)connection->RequesterIDs[connection->Index],
                    unit->Description.RegisterBase, status);
            return status;
        }
        connection->Index++;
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
    // 1. Link the context table of each bus that is not linked yet, then
    //    write the context entry of each requester. Nothing here waits, so
    //    this step never stops halfway.
    // 2. For each requester, drop what the unit cached about it and wait.
    //    The context cache invalidation names domain ID 0: before this
    //    connect the requester had no present entry, and a unit in caching
    //    mode tags the "not present" answers it caches with domain ID 0.
    //    Linux does the same (context_present_cache_flush). A unit without
    //    caching mode cached nothing for the requester, so the invalidation
    //    drops nothing there. The IOTLB invalidation of the domain comes in
    //    the same batch. D8 asks for both on every unit.
    // From step 2 on, the phase records the progress, so a disconnect after
    // a timeout knows that every entry was written.
    for (uint32_t index = 0; index < connection->Count; index++) {
        status = __LinkContextTable(space->Unit, __RequesterBus(connection->RequesterIDs[index]));
        if (status != OS_EOK) {
            return status;
        }
    }

    for (uint32_t index = 0; index < connection->Count; index++) {
        __WriteContextEntry(space, connection->RequesterIDs[index]);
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

// Clears the present bit of each requester's context entry and leaves the
// other fields. From here on the unit blocks the requesters, apart from what
// it still has cached. Linux clears the present bit alone too, and the rest
// only after the invalidation (domain_context_clear_one).
static void
__ClearPresentBits(
    _In_ VTDUnit_t*       unit,
    _In_ VTDConnection_t* connection)
{
    for (uint32_t index = 0; index < connection->Count; index++) {
        volatile uint64_t* entry = __ContextEntry(unit, connection->RequesterIDs[index]);

        entry[0] = entry[0] & ~VTD_CONTEXT_PRESENT;
        __VTDBarrier();
        VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));
    }
}

// Clears what is left of each context entry once the unit has dropped its
// cached copies, so a later connect starts from an empty entry.
static void
__ClearContextEntries(
    _In_ VTDUnit_t*       unit,
    _In_ VTDConnection_t* connection)
{
    for (uint32_t index = 0; index < connection->Count; index++) {
        volatile uint64_t* entry = __ContextEntry(unit, connection->RequesterIDs[index]);

        entry[0] = 0;
        entry[1] = 0;
        VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));
    }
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
        __ClearPresentBits(unit, connection);
        memset(&connection->Batch, 0, sizeof(connection->Batch));
        connection->Phase = VTDConnectionInvalidateOld;
        connection->Index = 0;
    }

    status = __InvalidateRequesters(space, connection, space->DomainID, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    __ClearContextEntries(unit, connection);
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
