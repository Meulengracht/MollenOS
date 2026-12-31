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
 * MMU-500 stream ID routing and slot management.
 * Devices behind an MMU-500 tag DMA requests with a Stream ID (SID). Each
 * hardware stream slot pairs a match register (SMR) with a routing register
 * (S2CR). Preparation reserves the full SID set in software without touching
 * hardware. Connect and Disconnect allocate no memory and save each completed
 * step so timeouts can resume safely.
 */

#include "private.h"
#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <string.h>

oserr_t
SMMU500SlotSetFault(
    _In_ SMMU500Unit_t* unit,
    _In_ uint32_t       slot)
{
    uint32_t s2crMask;
    uint32_t smrMask;
    oserr_t  status;

    if (unit->StreamIdFormat == SMMU500StreamIdExtended) {
        s2crMask = SMMU500_S2CR_EXID_FAULT_FIELDS;
        smrMask = SMMU500_SMR_EXID_FIELDS;
    } else {
        s2crMask = SMMU500_S2CR_FAULT_FIELDS;
        smrMask = SMMU500_SMR_FIELDS;
    }

    // Switch S2CR to fault mode (and clear EXIDVALID in extended mode) before
    // clearing SMR, so an active stream cannot match a later slot or stale
    // route while closing.
    status = SMMU500WriteChecked(
        unit,
        SMMU500_S2CR(slot),
        SMMU500_S2CR_FAULT,
        s2crMask
    );
    if (status != OS_EOK) {
        return status;
    }
    return SMMU500WriteChecked(
        unit,
        SMMU500_SMR(slot),
        0,
        smrMask
    );
}

// Checks whether a firmware stream slot matches sid using the slot's saved ID
// and ignored-bits mask.
static bool
__FirmwareSlotMatches(
    _In_ const SMMU500Unit_t*       unit,
    _In_ const SMMU500StreamSlot_t* slot,
    _In_ uint32_t                   sid)
{
    return ((sid ^ slot->FirmwareSID) & ~slot->FirmwareMask & unit->SIDMask) == 0;
}

// Validate every requested Stream ID and resolve the target slot index for
// each ID without modifying any slot state. Rejects bits outside SIDMask,
// duplicates, SIDs already reserved by Vali, masked firmware slots, and
// active firmware-translating slots. An exact match on an untranslated
// firmware slot is reused in place to avoid SMCF stream match conflicts.
static oserr_t
__PlanHardwareIDs(
    _In_  SMMU500Unit_t*  unit,
    _In_  const uint32_t* hardwareIDs,
    _In_  uint32_t        hardwareIDCount,
    _Out_ uint32_t*       plannedSlots)
{
    uint32_t freeCursor = 0;

    for (uint32_t index = 0; index < hardwareIDCount; index++) {
        uint32_t sid = hardwareIDs[index];
        uint32_t matchedFirmware = UINT32_MAX;
        uint32_t firmwareMatches = 0;

        if ((sid & ~unit->SIDMask) != 0) {
            WARNING("__PlanHardwareIDs: SID %x exceeds the SID mask %x at %llx",
                    sid, unit->SIDMask, unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }

        for (uint32_t previous = 0; previous < index; previous++) {
            if (hardwareIDs[previous] == sid) {
                WARNING("__PlanHardwareIDs: SID %x is listed twice", sid);
                return OS_EINVALPARAMS;
            }
        }

        for (uint32_t slot = 0; slot < unit->SlotCount; slot++) {
            const SMMU500StreamSlot_t* record = &unit->Slots[slot];

            if ((record->State == SMMU500SlotAllocated || record->State == SMMU500SlotFirmwareManaged) &&
                record->SID == sid) {
                WARNING("__PlanHardwareIDs: SID %x is already reserved at %llx, slot %u",
                        sid, unit->Description.RegisterBase, slot);
                return OS_EEXISTS;
            }

            if (record->State == SMMU500SlotFirmware && __FirmwareSlotMatches(unit, record, sid)) {
                matchedFirmware = slot;
                firmwareMatches++;
            }
        }

        if (firmwareMatches > 1U) {
            WARNING("__PlanHardwareIDs: SID %x matches %u firmware slots at %llx",
                    sid, firmwareMatches, unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }

        if (firmwareMatches == 1U) {
            const SMMU500StreamSlot_t* record = &unit->Slots[matchedFirmware];

            if (record->FirmwareMask != 0) {
                WARNING("__PlanHardwareIDs: SID %x shares masked firmware slot %u (mask %x) at %llx",
                        sid, matchedFirmware, record->FirmwareMask, unit->Description.RegisterBase);
                return OS_ENOTSUPPORTED;
            }
            if (record->FirmwareKind == SMMU500FirmwareSlotTranslating) {
                WARNING("__PlanHardwareIDs: SID %x is actively translated by firmware in slot %u at %llx",
                        sid, matchedFirmware, unit->Description.RegisterBase);
                return OS_EBUSY;
            }
            plannedSlots[index] = matchedFirmware;
            continue;
        }

        while (freeCursor < unit->SlotCount) {
            if (unit->Slots[freeCursor].State == SMMU500SlotFree) {
                break;
            }
            freeCursor++;
        }
        if (freeCursor >= unit->SlotCount) {
            WARNING("__PlanHardwareIDs: %u SIDs need more than the free stream slots at %llx",
                    hardwareIDCount, unit->Description.RegisterBase);
            return OS_ENOTSUPPORTED;
        }
        plannedSlots[index] = freeCursor++;
    }
    return OS_EOK;
}

// Reserve every planned slot in software. Free slots become Allocated, and
// exact untranslated firmware slots become FirmwareManaged.
static void
__ReservePlannedSlots(
    _In_ SMMU500Unit_t*       unit,
    _In_ SMMU500Connection_t* connection,
    _In_ const uint32_t*      hardwareIDs,
    _In_ const uint32_t*      plannedSlots)
{
    for (uint32_t index = 0; index < connection->RouteCount; index++) {
        uint32_t             slot = plannedSlots[index];
        SMMU500StreamSlot_t* record = &unit->Slots[slot];

        if (record->State == SMMU500SlotFirmware) {
            record->State = SMMU500SlotFirmwareManaged;
        } else {
            record->State = SMMU500SlotAllocated;
        }
        record->SID = hardwareIDs[index];

        connection->Routes[index].SID = hardwareIDs[index];
        connection->Routes[index].Slot = slot;
    }
}

oserr_t
SMMU500HardwareIDsPrepare(
    _In_    void*           spaceContext,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut)
{
    SMMU500Space_t*      space = spaceContext;
    SMMU500Unit_t*       unit = space->Unit;
    SMMU500Connection_t* connection;
    uint32_t             plannedSlots[SMMU500_MAX_RESOURCES];
    size_t               size;
    oserr_t              status;

    if (hardwareIDs == NULL || hardwareIDCount == 0 || connectionOut == NULL) {
        WARNING("SMMU500HardwareIDsPrepare: missing stream IDs or output for bank %u at %llx",
                space->Bank, unit->Description.RegisterBase);
        return OS_EINVALPARAMS;
    }

    if (hardwareIDCount > unit->SlotCount) {
        WARNING("SMMU500HardwareIDsPrepare: %u SIDs exceed the %u stream slots at %llx",
                hardwareIDCount, unit->SlotCount, unit->Description.RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    if (*connectionOut != NULL || space->Connection != NULL) {
        WARNING("SMMU500HardwareIDsPrepare: bank %u at %llx already has a connection",
                space->Bank, unit->Description.RegisterBase);
        return OS_EBUSY;
    }

    status = __PlanHardwareIDs(unit, hardwareIDs, hardwareIDCount, plannedSlots);
    if (status != OS_EOK) {
        return status;
    }

    // Allocate the connection record before marking slots reserved so an out-of-
    // memory failure never leaves partial slot reservations behind.
    size = sizeof(SMMU500Connection_t) + hardwareIDCount * sizeof(connection->Routes[0]);
    connection = kmalloc(size);
    if (connection == NULL) {
        ERROR("SMMU500HardwareIDsPrepare: allocating %u routes for bank %u at %llx failed",
              hardwareIDCount, space->Bank, unit->Description.RegisterBase);
        return OS_EOOM;
    }

    memset(connection, 0, size);
    connection->Space = space;
    connection->RouteCount = hardwareIDCount;
    __ReservePlannedSlots(unit, connection, hardwareIDs, plannedSlots);

    space->Connection = connection;
    *connectionOut = connection;
    TRACE("SMMU500HardwareIDsPrepare: reserved %u SIDs for bank %u", hardwareIDCount, space->Bank);
    return OS_EOK;
}

// Program each reserved slot to match its Stream ID and route DMA traffic to
// the space's context bank. Resumes from NextRoute if an earlier call timed out.
static oserr_t
__ConnectRoutes(
    _In_ SMMU500Space_t*           space,
    _In_ SMMU500Connection_t*      connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    SMMU500Unit_t* unit = space->Unit;
    uint32_t       slot;
    uint32_t       sid;
    uint32_t       smrValue;
    uint32_t       smrMask;
    uint32_t       s2crValue;
    uint32_t       s2crMask;
    oserr_t        status;

    while (connection->NextRoute < connection->RouteCount) {
        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__ConnectRoutes: bank %u at %llx timed out after %u of %u routes",
                    space->Bank, unit->Description.RegisterBase,
                    connection->NextRoute, connection->RouteCount);
            return OS_ETIMEOUT;
        }

        slot = connection->Routes[connection->NextRoute].Slot;
        sid = connection->Routes[connection->NextRoute].SID;

        // When taking over an untranslated firmware slot, transition it to
        // fault mode first so the old firmware entry is cleanly replaced.
        if (unit->Slots[slot].State == SMMU500SlotFirmwareManaged) {
            status = SMMU500SlotSetFault(unit, slot);
            if (status != OS_EOK) {
                return status;
            }
        }

        if (unit->StreamIdFormat == SMMU500StreamIdExtended) {
            smrValue = sid & SMMU500_SMR_EXID_ID_MASK;
            smrMask = SMMU500_SMR_EXID_FIELDS;
            s2crValue = space->Bank | SMMU500_S2CR_EXIDVALID;
            s2crMask = SMMU500_S2CR_EXID_FIELDS;
        } else {
            smrValue = SMMU500_SMR_VALID | sid;
            smrMask = SMMU500_SMR_FIELDS;
            s2crValue = space->Bank;
            s2crMask = SMMU500_S2CR_FIELDS;
        }

        // S2CR already holds the fault policy from startup, an earlier
        // disconnect, or the takeover step above. Write the exact SID match
        // into SMR first, then switch S2CR to the already-enabled context bank.
        status = SMMU500WriteChecked(
            unit,
            SMMU500_SMR(slot),
            smrValue,
            smrMask
        );
        if (status != OS_EOK) {
            return status;
        }

        status = SMMU500WriteChecked(
            unit,
            SMMU500_S2CR(slot),
            s2crValue,
            s2crMask
        );
        if (status != OS_EOK) {
            return status;
        }
        connection->NextRoute++;
    }
    return OS_EOK;
}

oserr_t
SMMU500HardwareIDsConnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    SMMU500Space_t*      space = spaceContext;
    SMMU500Unit_t*       unit = space->Unit;
    SMMU500Connection_t* connection = connectionContext;
    DMAIOMMUDeadline_t   deadline;
    oserr_t              status;

    if (connection->Space != space || connection->Phase != SMMU500ConnectionPrepared) {
        WARNING("SMMU500HardwareIDsConnect: connection of bank %u at %llx is in phase %u",
                space->Bank, unit->Description.RegisterBase, (uint32_t)connection->Phase);
        return OS_EBUSY;
    }

    // Connect runs in one fixed order: enable the context bank, point the
    // stream slots at that bank, and drain a global TLB sync so no old fault
    // caching hides the new routes. Any failure is undone through Disconnect.
    connection->Phase = SMMU500ConnectionContext;
    
    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = SMMU500ContextEnable(space, &deadline);
    if (status != OS_EOK) {
        return status;
    }
    connection->Phase = SMMU500ConnectionRoutes;

    status = __ConnectRoutes(space, connection, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    SMMU500SyncPrepare(&connection->Sync, SMMU500SyncAll, 0);
    connection->Phase = SMMU500ConnectionSync;
    
    status = SMMU500SyncRun(unit, &connection->Sync, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    connection->Phase = SMMU500ConnectionConnected;
    TRACE("SMMU500HardwareIDsConnect: %u SIDs use bank %u", connection->RouteCount, space->Bank);
    return OS_EOK;
}

// Switch each connected slot back to fault mode. Resumes from NextRoute if an
// earlier call timed out.
static oserr_t
__FaultRoutes(
    _In_ SMMU500Unit_t*            unit,
    _In_ SMMU500Connection_t*      connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    while (connection->NextRoute < connection->RouteCount) {
        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("__FaultRoutes: unit %llx timed out after %u of %u routes",
                    unit->Description.RegisterBase, connection->NextRoute, connection->RouteCount);
            return OS_ETIMEOUT;
        }

        status = SMMU500SlotSetFault(
            unit,
            connection->Routes[connection->NextRoute].Slot
        );
        if (status != OS_EOK) {
            return status;
        }
        connection->NextRoute++;
    }
    return OS_EOK;
}

// Fault every route and drain a global TLB sync before disabling the context
// bank, saving both the route index and sync ticket across timeouts.
static oserr_t
__DisconnectRoutes(
    _In_ SMMU500Unit_t*            unit,
    _In_ SMMU500Connection_t*      connection,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    // Reset NextRoute only when first entering the faulting phase, so retries
    // after a timeout continue from the slot that timed out.
    if (connection->Phase < SMMU500ConnectionFaultRoutes) {
        connection->Phase = SMMU500ConnectionFaultRoutes;
        connection->NextRoute = 0;
    }

    if (connection->Phase == SMMU500ConnectionFaultRoutes) {
        status = __FaultRoutes(unit, connection, deadline);
        if (status != OS_EOK) {
            return status;
        }

        SMMU500SyncPrepare(&connection->Sync, SMMU500SyncAll, 0);
        connection->Phase = SMMU500ConnectionDrain;
    }

    if (connection->Phase == SMMU500ConnectionDrain) {
        status = SMMU500SyncRun(unit, &connection->Sync, deadline);
        if (status != OS_EOK) {
            return status;
        }

        connection->Phase = SMMU500ConnectionDisable;
    }
    return OS_EOK;
}

oserr_t
SMMU500HardwareIDsDisconnect(
    _In_ void*    spaceContext,
    _In_ void*    connectionContext,
    _In_ uint64_t timeoutNs)
{
    SMMU500Space_t*      space = spaceContext;
    SMMU500Unit_t*       unit = space->Unit;
    SMMU500Connection_t* connection = connectionContext;
    DMAIOMMUDeadline_t   deadline;
    oserr_t              status;

    if (connection->Space != space) {
        WARNING("SMMU500HardwareIDsDisconnect: connection does not belong to bank %u at %llx",
                space->Bank, unit->Description.RegisterBase);
        return OS_EINVALPARAMS;
    }

    if (connection->Phase == SMMU500ConnectionDisconnected) {
        return OS_EOK;
    }

    // If Connect was never called, no hardware slot or bank was modified.
    if (connection->Phase == SMMU500ConnectionPrepared) {
        connection->Phase = SMMU500ConnectionDisconnected;
        return OS_EOK;
    }

    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // Wait for any earlier sync, fault and drain all routes, then turn off the
    // context bank last so in-flight translations never hit a disabled bank.
    status = SMMU500SyncWait(unit, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = __DisconnectRoutes(unit, connection, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = SMMU500ContextDisable(space, &deadline);
    if (status != OS_EOK) {
        return status;
    }
    
    connection->Phase = SMMU500ConnectionDisconnected;
    TRACE("SMMU500HardwareIDsDisconnect: %u SIDs left bank %u", connection->RouteCount, space->Bank);
    return OS_EOK;
}

// Verify that every slot recorded in connection is still reserved for the same
// Stream ID before releasing those slots back to the unit.
static bool
__ReservationsIntact(
    _In_ SMMU500Unit_t*       unit,
    _In_ SMMU500Connection_t* connection)
{
    for (uint32_t index = 0; index < connection->RouteCount; index++) {
        uint32_t                   slot = connection->Routes[index].Slot;
        const SMMU500StreamSlot_t* record = &unit->Slots[slot];

        if ((record->State != SMMU500SlotAllocated && record->State != SMMU500SlotFirmwareManaged) ||
            record->SID != connection->Routes[index].SID) {
            ERROR("__ReservationsIntact: corrupt stream reservation at %llx, slot %u",
                  unit->Description.RegisterBase, slot);
            return false;
        }
    }
    return true;
}

void
SMMU500HardwareIDsDestroy(
    _In_ void* spaceContext,
    _In_ void* connectionContext)
{
    SMMU500Space_t*      space = spaceContext;
    SMMU500Unit_t*       unit = space->Unit;
    SMMU500Connection_t* connection = connectionContext;

    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base) || connection->Space != space || space->Connection != connection ||
        (connection->Phase != SMMU500ConnectionPrepared && connection->Phase != SMMU500ConnectionDisconnected)) {
        ERROR("SMMU500HardwareIDsDestroy: destroying a live or failed connection at %llx, phase %u",
              unit->Description.RegisterBase, (uint32_t)connection->Phase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EBUSY);
        return;
    }

    if (!__ReservationsIntact(unit, connection)) {
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
        return;
    }

    for (uint32_t index = 0; index < connection->RouteCount; index++) {
        memset(&unit->Slots[connection->Routes[index].Slot], 0, sizeof(*unit->Slots));
    }

    space->Connection = NULL;
    TRACE("SMMU500HardwareIDsDestroy: released %u routes for bank %u at %llx",
          connection->RouteCount, space->Bank, unit->Description.RegisterBase);
    kfree(connection);
}
