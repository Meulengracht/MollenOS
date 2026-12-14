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
 * Intel VT-d fault records (docs/iommu-patch-5b.md, D9).
 *
 * When the unit refuses a device access, it writes a fault record into one of
 * its fault recording registers and sets PPF in the fault status register.
 * When every record is in use, it drops the fault and sets PFO instead. The
 * fault interrupt stays masked (VTDUnitStart masks it), and the fault worker
 * of the DMA layer polls each started unit. This file reads the records,
 * turns each one into a DMAIOMMUFault_t, and frees it.
 *
 * Reasons 5 and 6 do not say whether the page had no mapping or a mapping
 * without the needed permission. The backend tells the two apart by reading
 * the leaf entry of the device's address space at the time of the poll.
 */

#define __MODULE "VTD"

#include <debug.h>

#include "private.h"

// Arguments of one VTDUnitPoll call, passed through DMAIOMMUUnitBasePoll to
// __PollLocked. Count receives the number of records written to Faults.
typedef struct __VTDPollRequest {
    VTDUnit_t*       Unit;
    DMAIOMMUFault_t* Faults;
    uint32_t         Capacity;
    uint32_t         Count;
} __VTDPollRequest_t;

// One fault record as read from its register, before it is freed.
typedef struct __VTDFaultRecord {
    uint64_t Address;
    uint32_t Source;
    uint32_t Flags;
} __VTDFaultRecord_t;

// Returns the address space whose connection holds requesterID, or NULL when
// no space of the unit holds it. A connection holds its requester IDs from
// VTDHardwareIDsPrepare until VTDHardwareIDsDestroy, so this also finds a
// space whose connection is disconnecting. Faults are rare, so a walk over
// every space and its one connection is enough. Hold the unit mutex.
static VTDSpace_t*
__FindSpace(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID)
{
    for (element_t* element = unit->Base.Spaces.head; element != NULL; element = element->next) {
        VTDSpace_t*      space = element->value;
        VTDConnection_t* connection = space->Connection;

        if (connection == NULL) {
            continue;
        }

        for (uint32_t index = 0; index < connection->Count; index++) {
            if (connection->RequesterIDs[index] == requesterID) {
                return space;
            }
        }
    }
    return NULL;
}

// Tells a missing mapping from a missing permission for reasons 5 and 6, by
// the leaf entry of the requester's address space at the time of the poll.
// An empty leaf means NoMapping and a present leaf means Permission. A mapping
// that changed between the fault and the poll can give the other kind, but
// the record still names the right device and page.
//
// A requester that no space holds any more had a present context entry when
// the fault happened (or the reason would be 1 or 2), so it was disconnected
// since. Its old address space is gone, and no mapping of it exists now: the
// record says NoMapping. A lookup that fails means a damaged table: the
// record says Other, and the error is logged.
static enum DMAIOMMUFaultKind
__RefusedAccessKind(
    _In_ VTDUnit_t* unit,
    _In_ uint16_t   requesterID,
    _In_ uint64_t   page,
    _In_ uint32_t   reason)
{
    VTDSpace_t* space;
    uint64_t    entry;
    oserr_t     status;

    space = __FindSpace(unit, requesterID);
    if (space == NULL) {
        return DMAIOMMUFaultNoMapping;
    }

    status = DMAIOMMUPageTableReadLeaf(&space->Table, page, &entry);
    if (status != OS_EOK) {
        ERROR("__RefusedAccessKind: looking up page %llx of domain %u at %llx failed for reason %x: %u",
              page, (uint32_t)space->DomainID, unit->Description.RegisterBase, reason, status);
        return DMAIOMMUFaultOther;
    }
    return entry == DMA_IOMMU_PAGE_TABLE_EMPTY ? DMAIOMMUFaultNoMapping : DMAIOMMUFaultPermission;
}

// Fills one DMAIOMMUFault_t from a fault record (D9). Every record carries
// the requester ID, the page of the device address, the direction and the
// reason as Code. The kind follows the reason:
// - 1 or 2 (root or context entry not present): NoRoute.
// - 4 (address above the width of the walk): AddressRange.
// - 5 or 6 (write or read refused by the page table): NoMapping or
//   Permission, by the lookup of __RefusedAccessKind.
// - Any other reason: Other. Those reasons mean a table the kernel wrote is
//   malformed, so they are logged as errors.
static void
__FillFault(
    _In_  VTDUnit_t*                unit,
    _In_  const __VTDFaultRecord_t* record,
    _Out_ DMAIOMMUFault_t*          fault)
{
    uint32_t reason = record->Flags & VTD_FAULT_RECORD_REASON_MASK;
    uint16_t requesterID = (uint16_t)(record->Source & VTD_FAULT_RECORD_SOURCE_MASK);
    uint64_t page = record->Address & VTD_FAULT_RECORD_PAGE_MASK;

    fault->HardwareID = requesterID;
    fault->Code = reason;
    fault->DeviceAddress = page;
    fault->Flags = DMA_IOMMU_FAULT_ADDRESS;
    fault->Flags |= (record->Flags & VTD_FAULT_RECORD_READ) != 0 ? DMA_IOMMU_FAULT_READ : DMA_IOMMU_FAULT_WRITE;

    switch (reason) {
        case VTD_FAULT_ROOT_NOT_PRESENT:
        case VTD_FAULT_CONTEXT_NOT_PRESENT:
            fault->Kind = DMAIOMMUFaultNoRoute;
            break;
        case VTD_FAULT_ADDRESS_TOO_HIGH:
            fault->Kind = DMAIOMMUFaultAddressRange;
            break;
        case VTD_FAULT_WRITE_REFUSED:
        case VTD_FAULT_READ_REFUSED:
            fault->Kind = __RefusedAccessKind(unit, requesterID, page, reason);
            break;
        default:
            ERROR("__FillFault: unit at %llx reported fault reason %x for requester %x at page %llx, "
                  "a table the kernel wrote may be malformed",
                  unit->Description.RegisterBase, reason, (uint32_t)requesterID, page);
            fault->Kind = DMAIOMMUFaultOther;
            break;
    }
}

// Describes a fault overflow (PFO): the unit dropped faults because every
// record was in use. The lost faults may come from any requester, so the
// record names none. Code holds the fault status register.
static void
__FillLostReports(
    _In_  uint32_t         faultStatus,
    _Out_ DMAIOMMUFault_t* fault)
{
    fault->Kind = DMAIOMMUFaultReportsLost;
    fault->Flags = 0;
    fault->HardwareID = 0;
    fault->Code = faultStatus;
    fault->DeviceAddress = 0;
}

// Reads and frees the fault records that hold a fault, starting at the record
// FRI names and going on with wrap, until every record was looked at or
// capacity records were written. Returns the number of records written to
// faults. A record is freed only after all three of its parts were read, as
// the unit may write a new fault into a freed record at once. Records past
// capacity keep their fault for the next poll.
//
// The walk does not stop at the first empty record, as Linux's dmar_fault
// does. FRI only moves when PPF was clear, so after a poll that freed only
// some records it still names a record that is free now, and the records
// that are left lie behind it. The steps are FaultRecordCount numbers in a
// row taken modulo the count, so the walk looks at every record once, also
// if a unit named a record above its count.
static uint32_t
__ReadRecords(
    _In_  VTDUnit_t*       unit,
    _In_  uint32_t         faultStatus,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity)
{
    uint32_t           first = (faultStatus >> VTD_FAULT_STATUS_INDEX_SHIFT) & VTD_FAULT_STATUS_INDEX_MASK;
    uint32_t           written = 0;
    __VTDFaultRecord_t record;

    for (uint32_t step = 0; step < unit->FaultRecordCount && written < capacity; step++) {
        uint32_t index = (first + step) % unit->FaultRecordCount;
        uint32_t offset = unit->FaultRecordOffset + index * VTD_FAULT_RECORD_SIZE;

        record.Flags = __VTDRead32(unit->Base.Registers, offset + VTD_FAULT_RECORD_FLAGS);
        if ((record.Flags & VTD_FAULT_RECORD_FAULT) == 0) {
            continue;
        }

        record.Source = __VTDRead32(unit->Base.Registers, offset + VTD_FAULT_RECORD_SOURCE);
        record.Address = __VTDRead64(unit->Base.Registers, offset + VTD_FAULT_RECORD_ADDRESS);
        __VTDWrite32(unit->Base.Registers, offset + VTD_FAULT_RECORD_FLAGS, VTD_FAULT_RECORD_FAULT);

        __FillFault(unit, &record, &faults[written]);
        written++;
    }
    return written;
}

// Reads the fault status register, reports an overflow first, then the
// records. Entered with the unit mutex held, for a unit whose start masked
// the fault interrupt and cleared the old records.
static oserr_t
__ReadFaults(
    _In_ __VTDPollRequest_t* request)
{
    VTDUnit_t* unit = request->Unit;
    uint32_t   faultStatus;
    oserr_t    status;

    // A queue error fails the unit, as SMMUv3UnitPoll does for a global error.
    // The records are still read after a failure, so they show up in the log.
    status = VTDQueueCheck(unit);
    if (status != OS_EOK) {
        WARNING("__ReadFaults: reading fault records of failed unit at %llx", unit->Description.RegisterBase);
    }

    // The overflow takes the first slot. With capacity 1 it is the only
    // record of this call, and the records wait for the next call. PFO is
    // cleared at once: a fault the unit drops after this sets it again, and
    // a fault it dropped before is covered by this record. Writing only PFO
    // leaves the queue error bits as they are.
    faultStatus = __VTDRead32(unit->Base.Registers, VTD_FAULT_STATUS);
    if ((faultStatus & VTD_FAULT_STATUS_OVERFLOW) != 0) {
        __VTDWrite32(unit->Base.Registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_OVERFLOW);
        __FillLostReports(faultStatus, &request->Faults[0]);
        request->Count = 1;
    }

    // PPF is set while any record holds a fault.
    if ((faultStatus & VTD_FAULT_STATUS_PENDING) != 0) {
        request->Count += __ReadRecords(
            unit,
            faultStatus,
            &request->Faults[request->Count],
            request->Capacity - request->Count
        );
    }
    return DMAIOMMUUnitCheck(unit->Base.Backend);
}

// Reads the faults once the start has cleared the records that firmware left.
// Before that the records are firmware's, and nothing of the unit was
// written, so only the health of the unit is reported. Entered with the unit
// mutex held.
static oserr_t
__PollLocked(
    _In_ void* context)
{
    __VTDPollRequest_t* request = context;
    VTDUnit_t*          unit = request->Unit;

    if (unit->StartProgress < VTDFaultsCleared) {
        return DMAIOMMUUnitCheck(unit->Base.Backend);
    }
    return __ReadFaults(request);
}

oserr_t
VTDUnitPoll(
    _In_  VTDUnit_t*       unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    __VTDPollRequest_t request;
    oserr_t            status;

    if (countOut != NULL) {
        *countOut = 0;
    }

    if (unit == NULL || faults == NULL || countOut == NULL || capacity == 0) {
        ERROR("VTDUnitPoll: invalid arguments, unit %p, faults %p, capacity %u",
              (void*)unit, (void*)faults, capacity);
        return OS_EINVALPARAMS;
    }

    request.Unit = unit;
    request.Faults = faults;
    request.Capacity = capacity;
    request.Count = 0;
    status = DMAIOMMUUnitBasePoll(&unit->Base, __PollLocked, &request);
    *countOut = request.Count;
    return status;
}
