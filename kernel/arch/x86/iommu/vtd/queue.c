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
 * Intel VT-d invalidation queue (docs/iommu-patch-5b.md, D6).
 * A VT-d unit caches what it read from the kernel's tables: the context cache
 * holds the table entry of each device, and the IOTLB holds translations.
 * After the kernel changes a table, it tells the unit to drop those cached
 * entries by writing invalidation entries into the invalidation queue. The
 * queue is one page of 256 entries of 16 bytes in RAM, used as a ring. The
 * backend writes entries at the tail and moves VTD_QUEUE_TAIL on. The unit
 * reads them in order from the head.
 *
 * Every batch ends with a wait entry. The unit handles it only after every
 * earlier entry is done, and then writes a status word in memory. When the
 * backend reads that word, it knows the whole batch is done.
 */

#define __MODULE "VTD"

#include <debug.h>
#include <string.h>

#include "private.h"

// Reads the status word of one queue index. The unit writes it with DMA, so
// the read must not be cached by the compiler.
static uint32_t
__ReadStatusWord(
    _In_ VTDUnit_t* unit,
    _In_ uint32_t   index)
{
    volatile uint32_t* words = unit->QueueStatus.VirtualAddress;
    return words[index];
}

// Moves QueueCompleted on over every wait entry whose status word reads done.
// The unit handles the queue in order, so a done wait entry also means every
// entry before it is done. The walk stops at the first wait entry that is not
// done. It looks at most at the VTD_QUEUE_CAPACITY entries that can be in the
// queue at once.
static oserr_t
__UpdateCompleted(
    _In_ VTDUnit_t* unit)
{
    VTDDescriptor_t* ring = unit->Queue.VirtualAddress;
    uint64_t         position;
    uint32_t         index;
    uint32_t         value;

    if (unit->QueueCompleted > unit->QueueSubmitted ||
        unit->QueueSubmitted - unit->QueueCompleted > VTD_QUEUE_CAPACITY) {
        ERROR("__UpdateCompleted: queue counts at %llx are broken, submitted %llu, completed %llu",
              unit->Description.RegisterBase, unit->QueueSubmitted, unit->QueueCompleted);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);
        return OS_ECANCELLED;
    }

    for (position = unit->QueueCompleted; position < unit->QueueSubmitted; position++) {
        index = (uint32_t)(position % VTD_QUEUE_LENGTH);
        if ((ring[index].Words[0] & VTD_DESC_TYPE_MASK) != VTD_DESC_WAIT) {
            continue;
        }

        value = __ReadStatusWord(unit, index);
        if (value == VTD_QUEUE_STATUS_WAITING) {
            break;
        }

        // Only the wait entry of this index writes this word, and always with
        // VTD_QUEUE_STATUS_DONE. Anything else means the unit wrote memory the
        // backend did not ask for.
        if (value != VTD_QUEUE_STATUS_DONE) {
            ERROR("__UpdateCompleted: status word %u at %llx holds %x",
                  index, unit->Description.RegisterBase, value);
            DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
            return OS_ECANCELLED;
        }
        unit->QueueCompleted = position + 1;
    }
    return OS_EOK;
}

// Checks that the queue exists and that the batch holds 1 to
// VTD_BATCH_MAX_DESCRIPTORS entries.
static oserr_t
__ValidateBatch(
    _In_ VTDUnit_t*        unit,
    _In_ const VTDBatch_t* batch)
{
    if (unit->Queue.VirtualAddress == NULL || unit->QueueStatus.VirtualAddress == NULL) {
        ERROR("__ValidateBatch: the queue at %llx is not allocated", unit->Description.RegisterBase);
        return OS_EINVALPARAMS;
    }

    if (batch->Count == 0 || batch->Count > VTD_BATCH_MAX_DESCRIPTORS) {
        ERROR("__ValidateBatch: invalid batch at %llx, count %u",
              unit->Description.RegisterBase, batch->Count);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Returns true if the queue has room for count more entries.
static bool
__HasQueueSpace(
    _In_ VTDUnit_t* unit,
    _In_ uint32_t   count)
{
    return VTD_QUEUE_CAPACITY - (unit->QueueSubmitted - unit->QueueCompleted) >= count;
}

// Writes the entries of the batch and its wait entry into the queue, then
// moves the tail so the unit reads them. The wait entry writes
// VTD_QUEUE_STATUS_DONE to the status word of its own queue index. That word
// is set to waiting first. The entry that used the index before is done,
// because the queue never holds more than VTD_QUEUE_CAPACITY entries, so no
// older wait entry can still write the word. The barrier puts the entries and
// the status word in memory before the tail moves. Marking the batch
// submitted before the tail moves keeps a retry from submitting it twice.
static oserr_t
__SubmitBatch(
    _In_    VTDUnit_t*  unit,
    _InOut_ VTDBatch_t* batch)
{
    VTDDescriptor_t*   ring = unit->Queue.VirtualAddress;
    volatile uint32_t* words = unit->QueueStatus.VirtualAddress;
    uint32_t           waitIndex;
    uint32_t           tail;

    if (unit->QueueSubmitted > UINT64_MAX - (batch->Count + 1U)) {
        ERROR("__SubmitBatch: queue position overflow at %llx", unit->Description.RegisterBase);
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EOVERFLOW);
        return OS_ECANCELLED;
    }

    for (uint32_t i = 0; i < batch->Count; i++) {
        ring[(unit->QueueSubmitted + i) % VTD_QUEUE_LENGTH] = batch->Descriptors[i];
    }

    waitIndex = (uint32_t)((unit->QueueSubmitted + batch->Count) % VTD_QUEUE_LENGTH);
    words[waitIndex] = VTD_QUEUE_STATUS_WAITING;
    ring[waitIndex].Words[0] = VTD_DESC_WAIT | VTD_DESC_WAIT_STATUS_WRITE |
        ((uint64_t)VTD_QUEUE_STATUS_DONE << VTD_DESC_WAIT_DATA_SHIFT);
    ring[waitIndex].Words[1] = unit->QueueStatus.PhysicalAddress + (uint64_t)waitIndex * sizeof(uint32_t);

    __VTDBarrier();
    unit->QueueSubmitted += batch->Count + 1U;
    batch->EndPosition = unit->QueueSubmitted;
    batch->State = VTDBatchSubmitted;

    tail = (uint32_t)(unit->QueueSubmitted % VTD_QUEUE_LENGTH);
    __VTDWrite32(unit->Base.Registers, VTD_QUEUE_TAIL, tail << VTD_QUEUE_INDEX_SHIFT);
    return OS_EOK;
}

// Returns the drain bits of an IOTLB invalidation entry. Linux sets them on
// every IOTLB invalidation where the unit supports them (qi_desc_iotlb).
static uint64_t
__DrainBits(
    _In_ VTDUnit_t* unit)
{
    uint64_t bits = 0;

    if (unit->DrainReads) {
        bits |= VTD_DESC_IOTLB_DRAIN_READ;
    }

    if (unit->DrainWrites) {
        bits |= VTD_DESC_IOTLB_DRAIN_WRITE;
    }
    return bits;
}

oserr_t
VTDQueueCheck(
    _In_ VTDUnit_t* unit)
{
    uint32_t faultStatus;

    if (DMAIOMMUUnitBaseIsUnreliable(&unit->Base)) {
        return OS_ECANCELLED;
    }

    faultStatus = __VTDRead32(unit->Base.Registers, VTD_FAULT_STATUS);
    if ((faultStatus & VTD_FAULT_STATUS_QUEUE_ERRORS) != 0) {
        ERROR("VTDQueueCheck: queue error at %llx, fault status %x, queue head %x",
              unit->Description.RegisterBase, faultStatus,
              __VTDRead32(unit->Base.Registers, VTD_QUEUE_HEAD));
        DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);
        return OS_ECANCELLED;
    }
    return OS_EOK;
}

void
VTDQueueBatchPrepareGlobal(
    _In_  VTDUnit_t*  unit,
    _Out_ VTDBatch_t* batch)
{
    memset(batch, 0, sizeof(*batch));
    batch->Count = 2;
    batch->Descriptors[0].Words[0] = VTD_DESC_CONTEXT | VTD_DESC_CONTEXT_GLOBAL;
    batch->Descriptors[1].Words[0] = VTD_DESC_IOTLB | VTD_DESC_IOTLB_GLOBAL | __DrainBits(unit);
}

void
VTDQueueBatchPrepareDomain(
    _In_  VTDUnit_t*  unit,
    _Out_ VTDBatch_t* batch,
    _In_  uint16_t    domainID)
{
    memset(batch, 0, sizeof(*batch));
    batch->Count = 1;
    batch->Descriptors[0].Words[0] = VTD_DESC_IOTLB | VTD_DESC_IOTLB_DOMAIN | __DrainBits(unit) |
        ((uint64_t)domainID << VTD_DESC_DOMAIN_SHIFT);
}

void
VTDQueueBatchPrepareDevice(
    _In_  VTDUnit_t*  unit,
    _Out_ VTDBatch_t* batch,
    _In_  uint16_t    requesterID,
    _In_  uint16_t    contextDomainID,
    _In_  uint16_t    domainID)
{
    memset(batch, 0, sizeof(*batch));
    batch->Count = 2;

    // The function mask (bits 49:48) stays 0, so only this one requester ID
    // is dropped from the context cache.
    batch->Descriptors[0].Words[0] = VTD_DESC_CONTEXT | VTD_DESC_CONTEXT_DEVICE |
        ((uint64_t)contextDomainID << VTD_DESC_DOMAIN_SHIFT) |
        ((uint64_t)requesterID << VTD_DESC_SOURCE_SHIFT);
    batch->Descriptors[1].Words[0] = VTD_DESC_IOTLB | VTD_DESC_IOTLB_DOMAIN | __DrainBits(unit) |
        ((uint64_t)domainID << VTD_DESC_DOMAIN_SHIFT);
}

oserr_t
VTDQueueBatchRun(
    _In_    VTDUnit_t*                unit,
    _InOut_ VTDBatch_t*               batch,
    _In_    const DMAIOMMUDeadline_t* deadline)
{
    oserr_t status;

    status = __ValidateBatch(unit, batch);
    if (status != OS_EOK) {
        return status;
    }

    // Poll until the wait entry of this batch is done or the deadline
    // expires: check for queue errors, move QueueCompleted on from the status
    // words, test for completion or timeout, and submit the batch once there
    // is room for it.
    for (;;) {
        status = VTDQueueCheck(unit);
        if (status != OS_EOK) {
            return status;
        }

        status = __UpdateCompleted(unit);
        if (status != OS_EOK) {
            return status;
        }

        if (batch->State != VTDBatchPrepared && unit->QueueCompleted >= batch->EndPosition) {
            // The caller may now reuse what the batch invalidated. Its reads
            // must not see memory from before the unit wrote the status word.
            __VTDBarrier();
            batch->State = VTDBatchComplete;
            return OS_EOK;
        }

        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("VTDQueueBatchRun: timeout at %llx, batch state %u, end %llu, submitted %llu, completed %llu",
                    unit->Description.RegisterBase, (uint32_t)batch->State,
                    batch->EndPosition, unit->QueueSubmitted, unit->QueueCompleted);
            return OS_ETIMEOUT;
        }

        if (batch->State == VTDBatchPrepared && __HasQueueSpace(unit, batch->Count + 1U)) {
            status = __SubmitBatch(unit, batch);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
}
