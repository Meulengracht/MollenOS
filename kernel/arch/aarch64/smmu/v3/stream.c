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
 * SMMUv3 Stream ID reservations and stream-table updates.
 * Each DMA-capable device sends a numeric Stream ID (SID) with its memory
 * requests. The SMMU looks up that SID in a two-level stream table to find out
 * whether to block the request or translate it through a space's page table.
 *
 * A connection reserves a full set of SIDs up front and keeps them reserved
 * until the connection is destroyed.
 */

#include <debug.h>
#include <heap.h>
#include <string.h>

#include "private.h"

// The records of the Level-1 slots live in unit->StreamTables, a sparse
// array with one SMMUv3StreamTable_t per slot. A leaf of records is allocated
// the first time one of its slots is reserved and kept until the unit is
// destroyed, so a record address never changes once it exists.
// Access rules:
// - Only SMMUv3HardwareIDsPrepare creates records, through
//   __ReserveStreamTables. It runs under the unit mutex (a mutex, so it may
//   allocate), after the SIDs are validated and before any record is written.
// - SID validation reads records with __FindStreamTable. A missing record
//   reads as a zeroed one: no Level-2 page, no reserved IDs.
// - Every later step for the SIDs of a prepared connection (page allocation
//   and rollback, marking, Connect, Disconnect, Destroy) uses
//   __GetReservedStreamTable. Prepare reserved those records, so a missing
//   record means the driver state is broken. That is logged, the unit is
//   failed, and the caller stops with an error.
// - Unit teardown in unit.c walks only the leaves that exist.

// Returns the record of slot, or NULL when its leaf does not exist yet. Never
// allocates. NULL means the slot has no Level-2 page and no reserved IDs.
static SMMUv3StreamTable_t*
__FindStreamTable(
    _In_ SMMUv3Unit_t* unit,
    _In_ uint32_t      slot)
{
    return sparse_array_lookup(&unit->StreamTables, slot);
}

// Returns the record of a slot that Prepare has reserved. Never allocates.
// A missing record means the driver state is broken, so it is logged and the
// unit is failed instead of handing out a NULL record.
static oserr_t
__GetReservedStreamTable(
    _In_  SMMUv3Unit_t*         unit,
    _In_  uint32_t              slot,
    _Out_ SMMUv3StreamTable_t** tableOut)
{
    SMMUv3StreamTable_t* table = __FindStreamTable(unit, slot);

    if (table == NULL) {
        ERROR("__GetReservedStreamTable: reserved slot %u at %llx has no record",
              slot, unit->Description.RegisterBase);
        return DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
    }
    *tableOut = table;
    return OS_EOK;
}

// Create the record of every slot that hardwareIDs use, allocating the leaf
// of a record when it is missing. The records stay zero here. A leaf
// allocated here is kept even if Prepare fails later, as leaves are only
// freed when the unit is destroyed.
static oserr_t
__ReserveStreamTables(
    _In_ SMMUv3Unit_t*   unit,
    _In_ const uint32_t* hardwareIDs,
    _In_ uint32_t        hardwareIDCount)
{
    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t slot = hardwareIDs[index] >> SMMUV3_STREAM_SPLIT;
        void*    record;

        // Validation keeps slot below StreamTableCount, the capacity of the
        // array, so the only way the reserve can fail is a failed leaf
        // allocation.
        if (sparse_array_reserve(&unit->StreamTables, slot, &record) != 0) {
            ERROR("__ReserveStreamTables: allocating the record of slot %u at %llx failed",
                  slot, unit->Description.RegisterBase);
            return OS_EOOM;
        }
    }
    return OS_EOK;
}

// Locate the 64-byte Stream Table Entry (STE) for sid inside the L2 page of
// its slot record.
static volatile uint64_t*
__GetStreamEntry(
    _In_ SMMUv3StreamTable_t* table,
    _In_ uint32_t             sid)
{
    return (volatile uint64_t*)table->Block.VirtualAddress +
           (sid % SMMUV3_STREAM_ENTRIES) * SMMUV3_STREAM_WORDS;
}

static bool
__IsHardwareIDReserved(
    _In_ SMMUv3Unit_t* unit,
    _In_ uint32_t      sid)
{
    SMMUv3StreamTable_t* table = __FindStreamTable(unit, sid >> SMMUV3_STREAM_SPLIT);

    if (table == NULL) {
        return false;
    }
    return (table->ReservedIDs & (1ULL << (sid % SMMUV3_STREAM_ENTRIES))) != 0;
}

// Set or clear the reserved bit of every SID. Every record was reserved by
// Prepare. Stops at the first missing record, which has failed the unit.
static oserr_t
__MarkHardwareIDs(
    _In_ SMMUv3Unit_t*   unit,
    _In_ const uint32_t* hardwareIDs,
    _In_ uint32_t        hardwareIDCount,
    _In_ bool            reserved)
{
    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        SMMUv3StreamTable_t* table;
        uint64_t             bit = 1ULL << (hardwareIDs[index] % SMMUV3_STREAM_ENTRIES);
        oserr_t              status;

        status = __GetReservedStreamTable(unit, hardwareIDs[index] >> SMMUV3_STREAM_SPLIT, &table);
        if (status != OS_EOK) {
            return status;
        }

        if (reserved) {
            table->ReservedIDs |= bit;
        } else {
            table->ReservedIDs &= ~bit;
        }
    }
    return OS_EOK;
}

// Check the entire SID array before allocating tables or reserving anything.
// Because hardwareIDCount is capped at 256, checking duplicates pairwise stays
// fast without needing a scratch sort or hash table.
static oserr_t
__ValidateHardwareIDs(
    _In_ SMMUv3Unit_t*   unit,
    _In_ const uint32_t* hardwareIDs,
    _In_ uint32_t        hardwareIDCount)
{
    if (hardwareIDs == NULL || hardwareIDCount == 0 || hardwareIDCount > SMMUV3_MAX_HARDWARE_IDS) {
        ERROR("__ValidateHardwareIDs: missing SID array or invalid count %u at %llx",
              hardwareIDCount, unit->Description.RegisterBase);
        return OS_EINVALPARAMS;
    }

    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t sid = hardwareIDs[index];

        // StreamTableCount is the same bound STRTAB_BASE_CFG.LOG2SIZE gives
        // hardware. It is also the capacity of StreamTables, so the slot
        // stays a valid index of the record array.
        if ((sid >> SMMUV3_STREAM_SPLIT) >= unit->StreamTableCount) {
            WARNING("__ValidateHardwareIDs: SID %u exceeds the %u supported bits at %llx",
                    sid, unit->SIDBits, unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }

        if (__IsHardwareIDReserved(unit, sid)) {
            WARNING("__ValidateHardwareIDs: SID %u is already in use at %llx",
                    sid, unit->Description.RegisterBase);
            return OS_EEXISTS;
        }

        for (uint32_t previous = 0; previous < index; previous++) {
            if (hardwareIDs[previous] == sid) {
                ERROR("__ValidateHardwareIDs: duplicate SID %u at %llx",
                      sid, unit->Description.RegisterBase);
                return OS_EINVALPARAMS;
            }
        }
    }
    return OS_EOK;
}

// Free only the L2 pages allocated during a failed Prepare call. Because they
// were never linked into the L1 root table, hardware could never read them.
static oserr_t
__FreeNewStreamTables(
    _In_ SMMUv3Unit_t*   unit,
    _In_ const uint32_t* newSlots,
    _In_ uint32_t        newSlotCount)
{
    for (uint32_t index = 0; index < newSlotCount; index++) {
        SMMUv3StreamTable_t* table;
        oserr_t              status;

        status = __GetReservedStreamTable(unit, newSlots[index], &table);
        if (status != OS_EOK) {
            return status;
        }

        status = DMAIOMMUMemoryFree(&unit->Base.Memory, &table->Block);
        if (status != OS_EOK) {
            ERROR("__FreeNewStreamTables: freeing L2 table %u at %llx failed: %u",
                  newSlots[index], unit->Description.RegisterBase, status);
            return DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
    }
    return OS_EOK;
}

// Allocate one 4 KiB L2 stream table page for the record of slot and set all
// 64 entries to abort before linking it into L1, so any unconfigured SID in
// this block is blocked.
static oserr_t
__AllocateStreamTable(
    _In_ SMMUv3Unit_t*        unit,
    _In_ SMMUv3StreamTable_t* table,
    _In_ uint32_t             slot)
{
    uint64_t* entries;
    oserr_t   status;

    status = DMAIOMMUMemoryAllocate(
        &unit->Base.Memory,
        DMA_IOMMU_MEMORY_PAGE_SIZE,
        DMA_IOMMU_MEMORY_PAGE_SIZE,
        &table->Block
    );
    if (status != OS_EOK) {
        ERROR("__AllocateStreamTable: allocating L2 table %u at %llx failed: %u",
              slot, unit->Description.RegisterBase, status);
        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {
            DMAIOMMUUnitBaseFail(&unit->Base, status);
        }
        return status;
    }

    entries = table->Block.VirtualAddress;
    for (uint32_t entry = 0; entry < SMMUV3_STREAM_ENTRIES; entry++) {
        entries[entry * SMMUV3_STREAM_WORDS] = SMMUV3_STE_ABORT;
    }
    return OS_EOK;
}

// Allocate L2 pages for any SIDs whose L1 slot has no page yet. Each slot
// allocated here is appended to newSlots, so a failed Prepare can roll back
// cleanly without touching L2 pages already shared with other connections.
// One SID adds at most one slot, so newSlots needs hardwareIDCount entries.
static oserr_t
__AllocateStreamTables(
    _In_    SMMUv3Unit_t*   unit,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _Out_   uint32_t*       newSlots,
    _InOut_ uint32_t*       newSlotCount)
{
    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t             slot = hardwareIDs[index] >> SMMUV3_STREAM_SPLIT;
        SMMUv3StreamTable_t* table;
        oserr_t              status;

        status = __GetReservedStreamTable(unit, slot, &table);
        if (status != OS_EOK) {
            return status;
        }

        if (table->Block.Length != 0) {
            continue;
        }

        status = __AllocateStreamTable(unit, table, slot);
        if (status != OS_EOK) {
            return status;
        }
        newSlots[*newSlotCount] = slot;
        (*newSlotCount)++;
    }
    return OS_EOK;
}

// Undo a Prepare call that failed after the connection was allocated: free
// the L2 pages this call allocated and the connection. Returns status, or the
// cleanup error if freeing a page failed.
// The record leaves that __ReserveStreamTables allocated stay, as leaves are
// only freed when the unit is destroyed. Their records end up zero again
// (freeing a page clears its Block), so they read as unused slots.
static oserr_t
__RollbackPrepare(
    _In_ SMMUv3Unit_t*       unit,
    _In_ SMMUv3Connection_t* connection,
    _In_ const uint32_t*     newSlots,
    _In_ uint32_t            newSlotCount,
    _In_ oserr_t             status)
{
    oserr_t cleanupStatus;

    cleanupStatus = __FreeNewStreamTables(unit, newSlots, newSlotCount);
    kfree(connection);
    if (cleanupStatus != OS_EOK) {
        return cleanupStatus;
    }
    return status;
}

oserr_t
SMMUv3HardwareIDsPrepare(
    _In_    void*           spaceContext,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut)
{
    SMMUv3Space_t*      space = spaceContext;
    SMMUv3Unit_t*       unit = space->Unit;
    SMMUv3Connection_t* connection;
    uint32_t            newSlots[SMMUV3_MAX_HARDWARE_IDS];
    uint32_t            newSlotCount = 0;
    oserr_t             status;

    // Prepare runs in this order:
    // 1. Validate every SID. This only reads records and allocates nothing.
    // 2. Reserve the record of every slot. This is the only step that creates
    //    records, and nothing has been allocated yet that would need undoing.
    // 3. Allocate the connection and the missing L2 pages.
    // 4. Mark the SIDs reserved in their records.
    if (space->Connection != NULL) {
        WARNING("SMMUv3HardwareIDsPrepare: VMID %u at %llx already has a connection",
                space->VMID, unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    status = __ValidateHardwareIDs(unit, hardwareIDs, hardwareIDCount);
    if (status != OS_EOK) {
        return status;
    }

    status = __ReserveStreamTables(unit, hardwareIDs, hardwareIDCount);
    if (status != OS_EOK) {
        return status;
    }

    connection = kmalloc(sizeof(SMMUv3Connection_t) + hardwareIDCount * sizeof(uint32_t));
    if (connection == NULL) {
        ERROR("SMMUv3HardwareIDsPrepare: allocating connection for VMID %u at %llx failed",
              space->VMID, unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(connection, 0, sizeof(SMMUv3Connection_t));
    connection->Space = space;
    connection->Count = hardwareIDCount;
    memcpy(connection->HardwareIDs, hardwareIDs, hardwareIDCount * sizeof(uint32_t));

    // Allocate missing L2 pages now so Connect never runs out of memory while
    // updating live hardware stream entries. newSlots lists the slots that got
    // a page in this call (1 KiB of stack at most, since validation limits the
    // count to SMMUV3_MAX_HARDWARE_IDS).
    status = __AllocateStreamTables(
        unit,
        hardwareIDs,
        hardwareIDCount,
        newSlots,
        &newSlotCount
    );
    if (status != OS_EOK) {
        return __RollbackPrepare(unit, connection, newSlots, newSlotCount, status);
    }

    // Marking only fails on a missing record, which has already failed the
    // unit. Bits marked before that stay set, as the failed unit takes no new
    // connections.
    status = __MarkHardwareIDs(unit, hardwareIDs, hardwareIDCount, true);
    if (status != OS_EOK) {
        return __RollbackPrepare(unit, connection, newSlots, newSlotCount, status);
    }

    space->Connection = connection;
    *connectionOut = connection;
    TRACE("SMMUv3HardwareIDsPrepare: reserved %u SIDs for VMID %u at %llx",
          hardwareIDCount, space->VMID, unit->Description.RegisterBase);
    return OS_EOK;
}

static void
__PrepareEntryInvalidation(
    _In_ SMMUv3CommandBatch_t* batch,
    _In_ uint32_t              sid,
    _In_ bool                  leaf)
{
    memset(batch, 0, sizeof(*batch));
    batch->Count = 2;
    batch->Commands[0].Words[0] = SMMUV3_CMD_CFGI_STE | ((uint64_t)sid << SMMUV3_CMD_ID_SHIFT);
    batch->Commands[0].Words[1] = leaf ? SMMUV3_CMD_CFGI_LEAF : 0;
    batch->Commands[1].Words[0] = SMMUV3_CMD_SYNC;
}

// Drop cached stream configuration for sid and wait for completion.
// When leaf is true, only the 64-byte L2 entry for sid is flushed. When leaf
// is false, hardware also flushes any cached Level-1 pointer to its L2 page.
static oserr_t
__InvalidateEntry(
    _In_ SMMUv3Unit_t*             unit,
    _In_ SMMUv3CommandBatch_t*     batch,
    _In_ uint32_t                  sid,
    _In_ bool                      leaf,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    __PrepareEntryInvalidation(batch, sid, leaf);
    return SMMUv3CommandBatchRun(unit, batch, deadline);
}

static void
__WriteTranslationFields(
    _In_ SMMUv3Space_t*     space,
    _In_ volatile uint64_t* entry)
{
    SMMUv3Unit_t* unit = space->Unit;
    uint32_t      control;

    // The STE was already cleared (V=0) and invalidated, so hardware will not
    // read it until V is turned back on later. Keep V clear while writing the
    // translation settings: S2S=0 disables transaction stalling, S2R=1 logs
    // faults to the event ring, and ATS/hardware dirty-access flags stay off.
    // S2T0SZ gives the device address width and S2SL0 the start level of the
    // walk. Together they tell the hardware the size of the root: a level 1
    // start at 40 bits (S2T0SZ 24, S2SL0 1) reads a root of 2 joined pages,
    // and at 42 bits a root of 8 pages. S2TTB holds the physical address of
    // the root, which the page table builder aligned to the root's size.
    // S2PS is the output size of the unit, so S2TTB and every page address
    // the tables hold are inside it.
    control = (64U - unit->AddressBits) |
              ((2U - ArmSMMUStage2RootLevel(unit->Stage2.Format)) << SMMUV3_VTCR_SL0_SHIFT) |
              SMMUV3_VTCR_OUTER_SHARED | (unit->AddressEncoding << SMMUV3_VTCR_PS_SHIFT);
    if (unit->Base.Memory.Allocation.Cached) {
        control |= SMMUV3_VTCR_CACHE_WB;
    }

    for (uint32_t index = 1; index < SMMUV3_STREAM_WORDS; index++) {
        entry[index] = 0;
    }

    entry[2] = space->VMID | ((uint64_t)control << SMMUV3_STE_VTCR_SHIFT) |
               SMMUV3_STE_AARCH64 | SMMUV3_STE_RECORD_FAULT;
    entry[3] = space->Table.Root.PhysicalAddress;
    entry[0] = SMMUV3_STE_STAGE2 & ~1ULL;
}

// Publish the L2 page into its L1 root slot on first use. A non-zero root
// entry means the slot is already published. Barriers make sure the pre-filled
// abort entries inside the L2 page are visible in RAM before the SMMU can
// follow the L1 pointer, and flush the L1 entry out afterward.
static void
__LinkStreamTable(
    _In_ SMMUv3Unit_t*        unit,
    _In_ SMMUv3StreamTable_t* table,
    _In_ uint32_t             slot)
{
    volatile uint64_t* root = unit->StreamRoot.VirtualAddress;

    if (root[slot] != 0) {
        return;
    }

    __SMMUv3Barrier();
    root[slot] = table->Block.PhysicalAddress | SMMUV3_L1_SPAN;
    __SMMUv3Barrier();
}

// Wire up one SID following ARM's required multi-step STE update sequence.
// Because a 64-byte STE spans eight 64-bit words, writing all fields and V=1
// together would let hardware observe a half-written entry. Instead, each step
// writes part of the state and waits for a stream-table invalidation:
// 1. Link the L2 page into L1 and flush L1+L2 caches.
// 2. Clear V=0 (invalid) and flush so hardware drops any old ABORT entry.
// 3. Populate translation fields with V still 0 and flush again.
// 4. Set V=1 to enable stage-2 translation and flush so hardware reloads it.
static oserr_t
__ConnectStream(
    _In_ SMMUv3Space_t*            space,
    _In_ SMMUv3Connection_t*       connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    SMMUv3Unit_t*        unit = space->Unit;
    uint32_t             sid = connection->HardwareIDs[connection->Index];
    SMMUv3StreamTable_t* table;
    volatile uint64_t*   entry;
    oserr_t              status;

    status = __GetReservedStreamTable(unit, sid >> SMMUV3_STREAM_SPLIT, &table);
    if (status != OS_EOK) {
        return status;
    }
    entry = __GetStreamEntry(table, sid);

    if (connection->Phase == SMMUv3ConnectionLinkTable) {
        __LinkStreamTable(unit, table, sid >> SMMUV3_STREAM_SPLIT);

        // Always run a non-leaf invalidation here, even if the slot was
        // already published, in case an earlier Connect linked this slot and timed
        // out before its SYNC finished.
        status = __InvalidateEntry(unit, &connection->Batch, sid, false, deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = SMMUv3ConnectionDisableEntry;
    }

    if (connection->Phase == SMMUv3ConnectionDisableEntry) {
        entry[0] = 0;
        __SMMUv3Barrier();

        status = __InvalidateEntry(unit, &connection->Batch, sid, true, deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = SMMUv3ConnectionWriteEntry;
    }

    if (connection->Phase == SMMUv3ConnectionWriteEntry) {
        __WriteTranslationFields(space, entry);
        __SMMUv3Barrier();
        
        status = __InvalidateEntry(unit, &connection->Batch, sid, true, deadline);
        if (status != OS_EOK) {
            return status;
        }
        connection->Phase = SMMUv3ConnectionEnableEntry;
    }

    if (connection->Phase == SMMUv3ConnectionEnableEntry) {
        // Turning V from 0 to 1 requires a final invalidation before Connect
        // can report success, so any cached invalid state is cleared.
        entry[0] = SMMUV3_STE_STAGE2;
        __SMMUv3Barrier();

        status = __InvalidateEntry(unit, &connection->Batch, sid, true, deadline);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
SMMUv3HardwareIDsConnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    SMMUv3Space_t*      space = spaceContext;
    SMMUv3Connection_t* connection = connectionContext;
    DMAIOMMUDeadline_t  deadline;
    oserr_t             status;

    if (connection->Phase != SMMUv3ConnectionPrepared) {
        WARNING("SMMUv3HardwareIDsConnect: VMID %u at %llx cannot connect from phase %u",
                space->VMID, space->Unit->Description.RegisterBase, (uint32_t)connection->Phase);
        return OS_EBUSY;
    }

    connection->Phase = SMMUv3ConnectionLinkTable;
    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // Step through each Stream ID in order. If a step times out, Index and
    // Phase keep the exact spot where setup paused so Disconnect can clean up.
    while (connection->Index < connection->Count) {
        if (DMAIOMMUDeadlineExpired(&deadline)) {
            WARNING("SMMUv3HardwareIDsConnect: timeout at %llx before SID %u, %u of %u connected",
                    space->Unit->Description.RegisterBase, connection->HardwareIDs[connection->Index],
                    connection->Index, connection->Count);
            return OS_ETIMEOUT;
        }

        status = __ConnectStream(space, connection, &deadline);
        if (status != OS_EOK) {
            WARNING("SMMUv3HardwareIDsConnect: SID %u at %llx stopped in phase %u: %u",
                    connection->HardwareIDs[connection->Index], space->Unit->Description.RegisterBase,
                    (uint32_t)connection->Phase, status);
            return status;
        }
        connection->Index++;
        connection->Phase = SMMUv3ConnectionLinkTable;
    }

    connection->Phase = SMMUv3ConnectionConnected;
    TRACE("SMMUv3HardwareIDsConnect: %u SIDs use VMID %u at %llx",
          connection->Count, space->VMID, space->Unit->Description.RegisterBase);
    return OS_EOK;
}

// Switch every SID's STE back to abort, starting at connection->Index.
// When Batch.Count is zero, the current SID has not been updated yet, so we
// write the abort entry and prepare its invalidation. On retry after a timeout,
// a populated Batch keeps its submitted command state and simply finishes waiting.
static oserr_t
__AbortStreams(
    _In_ SMMUv3Unit_t*             unit,
    _In_ SMMUv3Connection_t*       connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    SMMUv3StreamTable_t* table;
    volatile uint64_t*   entry;
    uint32_t             sid;
    oserr_t              status;

    while (connection->Index < connection->Count) {
        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__AbortStreams: timeout at %llx before SID %u, %u of %u aborted",
                    unit->Description.RegisterBase, connection->HardwareIDs[connection->Index],
                    connection->Index, connection->Count);
            return OS_ETIMEOUT;
        }

        sid = connection->HardwareIDs[connection->Index];
        if (connection->Batch.Count == 0) {
            status = __GetReservedStreamTable(unit, sid >> SMMUV3_STREAM_SPLIT, &table);
            if (status != OS_EOK) {
                return status;
            }

            entry = __GetStreamEntry(table, sid);
            // Writing V=1 and Config=abort is a single 64-bit store to word 0.
            // Hardware ignores the remaining STE words once Config is abort, so
            // they do not need to be cleared.
            entry[0] = SMMUV3_STE_ABORT;
            __SMMUv3Barrier();
            __PrepareEntryInvalidation(&connection->Batch, sid, true);
        }

        status = SMMUv3CommandBatchRun(unit, &connection->Batch, deadline);
        if (status != OS_EOK) {
            WARNING("__AbortStreams: abort invalidation for SID %u at %llx failed: %u",
                    sid, unit->Description.RegisterBase, status);
            return status;
        }

        connection->Index++;
        memset(&connection->Batch, 0, sizeof(connection->Batch));
    }
    return OS_EOK;
}

// Wait for any command batch left in flight by a timed-out Connect call before
// overwriting its STE. Unsubmitted batches never reached hardware and can be
// discarded immediately.
static oserr_t
__FinishPendingConnection(
    _In_ SMMUv3Unit_t*             unit,
    _In_ SMMUv3Connection_t*       connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    if (connection->Batch.State == SMMUv3BatchSubmitted) {
        status = SMMUv3CommandBatchRun(unit, &connection->Batch, deadline);
        if (status != OS_EOK) {
            return status;
        }
    }

    memset(&connection->Batch, 0, sizeof(connection->Batch));
    connection->Index = 0;
    connection->Phase = SMMUv3ConnectionAbortEntries;
    return OS_EOK;
}

oserr_t
SMMUv3HardwareIDsDisconnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    SMMUv3Space_t*      space = spaceContext;
    SMMUv3Unit_t*       unit = space->Unit;
    SMMUv3Connection_t* connection = connectionContext;
    DMAIOMMUDeadline_t  deadline;
    oserr_t             status;

    if (connection->Phase == SMMUv3ConnectionDisconnected) {
        return OS_EOK;
    }

    if (connection->Phase == SMMUv3ConnectionPrepared) {
        connection->Phase = SMMUv3ConnectionDisconnected;
        return OS_EOK;
    }

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // Disconnect runs three resumable steps in order:
    // 1. Wait for any in-flight command batch left over from Connect.
    // 2. Switch every SID's STE back to abort and invalidate each entry.
    // 3. Flush the space's VMID from the TLB so old translations are gone.
    if (connection->Phase < SMMUv3ConnectionWaitPending) {
        connection->Phase = SMMUv3ConnectionWaitPending;
    }

    if (connection->Phase == SMMUv3ConnectionWaitPending) {
        status = __FinishPendingConnection(unit, connection, &deadline);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (connection->Phase == SMMUv3ConnectionAbortEntries) {
        status = __AbortStreams(unit, connection, &deadline);
        if (status != OS_EOK) {
            return status;
        }
        SMMUv3CommandBatchPrepareTLBInvalidation(&connection->Batch, space->VMID);
        connection->Phase = SMMUv3ConnectionFlushTLB;
    }

    status = SMMUv3CommandBatchRun(unit, &connection->Batch, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    connection->Phase = SMMUv3ConnectionDisconnected;
    TRACE("SMMUv3HardwareIDsDisconnect: %u SIDs left VMID %u at %llx",
          connection->Count, space->VMID, unit->Description.RegisterBase);
    return OS_EOK;
}

void
SMMUv3HardwareIDsDestroy(
    _In_ void* spaceContext,
    _In_ void* connectionContext)
{
    SMMUv3Space_t*      space = spaceContext;
    SMMUv3Unit_t*       unit = space->Unit;
    SMMUv3Connection_t* connection = connectionContext;
    oserr_t             status;

    // Only connections that never connected or finished disconnecting may free
    // their SID reservations.
    if ((connection->Phase != SMMUv3ConnectionPrepared && connection->Phase != SMMUv3ConnectionDisconnected) ||
        connection->Space != space || space->Connection != connection) {
        ERROR("SMMUv3HardwareIDsDestroy: connection for VMID %u at %llx is active or belongs to another space, phase %u",
              space->VMID, unit->Description.RegisterBase, (uint32_t)connection->Phase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    // Clearing only fails on a missing record, which has already failed the
    // unit. The connection is no longer used by hardware either way, so it is
    // still freed.
    status = __MarkHardwareIDs(unit, connection->HardwareIDs, connection->Count, false);
    if (status != OS_EOK) {
        ERROR("SMMUv3HardwareIDsDestroy: releasing the SIDs of VMID %u at %llx failed: %u",
              space->VMID, unit->Description.RegisterBase, status);
    }
    space->Connection = NULL;
    kfree(connection);
}
