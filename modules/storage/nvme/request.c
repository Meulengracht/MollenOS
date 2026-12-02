/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * NVMe storage requests: command slots, pieces, PRPs and I/O completions.
 * See nvme.h for the interface and docs/nvme-driver-design.md, "Requests".
 *
 * The life of a transfer request, a read or a write:
 * 1. NvmeRequestTransfer checks it, takes a free command slot, attaches to
 *    the client's buffer (StorageAttachTransfer) and starts the first piece.
 *    Only then is the IPC message deferred. Any failure before that is
 *    answered by the caller.
 * 2. A piece (__StartPiece) is mapped with DMAMapSHMChunk, described with
 *    PRPs (prp.c), begun with DMABeginTransfer and submitted as one Read or
 *    Write command. Its CID is the slot index.
 * 3. The interrupt event takes the completion (NvmeRequestHandleCompletions).
 *    The piece is ended with DMAEndTransfer and unmapped (__ReleasePiece).
 *    The next piece starts, or the request is answered once with its result
 *    and the sectors done (__FinishRequest).
 *
 * A flush request (NvmeRequestFlush) takes a command slot too, and sends one
 * Flush command without data. It is answered when that command completes.
 *
 * Every command gets a deadline. The worker checks them (worker.c), sends an
 * Abort for a late command, and resets the controller when it must. While
 * it resets, new requests are answered OS_EBUSY. A reset ends every command
 * in flight with NvmeRequestEndAll, and changes the generation part of the
 * CIDs (NVME_CID), so a completion from before the reset is never taken for
 * a newer command in the same slot.
 */

#define __TRACE
#include <ddk/io.h>
#include <ddk/storage-transfer.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <gracht/server.h>
#include <os/shm.h>
#include <os/types/storage.h>
#include <stdlib.h>
#include <string.h>

#include <ctt_storage_service_server.h>

#include "nvme.h"

// PRP1 must be four byte aligned. prp.c checks the page rules of the other
// segments, which these requirements cannot state.
static const struct DMAMapRequirements g_mapRequirements = {
    .AddressAlignment = 4,
    .LengthAlignment = 0
};

oserr_t
NvmeRequestStatusToError(
    _In_ uint16_t status)
{
    uint32_t type = NVME_STATUS_TYPE(status);
    uint32_t code = NVME_STATUS_CODE(status);

    if (type != NVME_STATUS_TYPE_GENERIC) {
        // Media and data integrity errors (type 2) and every other type.
        return OS_EDEVFAULT;
    }
    if (code == NVME_STATUS_SUCCESS) {
        return OS_EOK;
    }
    if (code == NVME_STATUS_INVALID_FIELD || code == NVME_STATUS_LBA_OUT_OF_RANGE) {
        return OS_EINVALPARAMS;
    }
    if (code == NVME_STATUS_ABORT_REQUESTED) {
        return OS_ECANCELLED;
    }
    if (code == NVME_STATUS_NAMESPACE_NOT_READY) {
        return OS_EBUSY;
    }
    if (code == NVME_STATUS_INVALID_NAMESPACE) {
        return OS_ENOENT;
    }
    return OS_EDEVFAULT;
}

void
NvmeRequestSetLimits(
    _In_ NvmeController_t* controller)
{
    uint8_t mdts = controller->Identity.MaximumTransferSize;
    size_t  limit = SIZE_MAX;

    // MDTS counts in 4 KiB pages as a power of two, and 0 means no limit.
    // A limit above 512 KiB changes nothing, so large values are not shifted.
    if (mdts != 0 && mdts < 8) {
        limit = (size_t)NVME_PAGE_SIZE << mdts;
    }
    controller->DirectLength = limit < NVME_DIRECT_LENGTH_MAXIMUM ? limit : NVME_DIRECT_LENGTH_MAXIMUM;
    controller->BounceLength = limit < NVME_BOUNCE_LENGTH_MAXIMUM ? limit : NVME_BOUNCE_LENGTH_MAXIMUM;
}

// Undoes the mapping stages of a slot backwards. completedBytes is what
// DMAEndTransfer copies back, 0 for a piece that failed or was stopped.
// On failure the stage stays where it stopped, so a later call goes on
// from there.
static oserr_t
__ReleasePiece(
    _In_ NvmeController_t*  controller,
    _In_ NvmeCommandSlot_t* slot,
    _In_ size_t             completedBytes)
{
    oserr_t oserr;

    if (slot->PieceStage == NvmePieceTransfer) {
        oserr = DMAEndTransfer(slot->Mapping, completedBytes);
        if (oserr != OS_EOK) {
            ERROR("NVMe %u: ending the DMA transfer of CID %u failed: %u", controller->Device->Base.Id,
                (uint32_t)(slot - controller->Slots), oserr);
            return oserr;
        }
        slot->PieceStage = NvmePieceMapped;
    }

    if (slot->PieceStage == NvmePieceMapped) {
        oserr = DMAUnmap(&slot->Mapping);
        if (oserr != OS_EOK) {
            ERROR("NVMe %u: unmapping the piece of CID %u failed: %u", controller->Device->Base.Id,
                (uint32_t)(slot - controller->Slots), oserr);
            return oserr;
        }
        slot->PieceStage = NvmePieceNone;
    }
    return OS_EOK;
}

// Gives the client's buffer back. A failed release is only logged: the
// attachment is lost with the request, and the kernel releases it when the
// module ends.
static void
__ReleaseBuffer(
    _In_ NvmeController_t* controller,
    _In_ NvmeRequest_t*    request)
{
    oserr_t oserr;

    oserr = SHMRelease(&request->Buffer);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: releasing the buffer of disk %u failed: %u", controller->Device->Base.Id,
            request->Namespace->Descriptor.DeviceID, oserr);
    }
}

// The name of a request kind, for the log.
static const char*
__KindName(
    _In_ enum NvmeRequestKind kind)
{
    switch (kind) {
        case NvmeRequestKindRead:  return "read";
        case NvmeRequestKindWrite: return "write";
        case NvmeRequestKindFlush: return "flush";
    }
    return "request";
}

// Answers the deferred message of a request with its status, as a transfer
// (with the sectors done) or as a flush.
static void
__Answer(
    _In_ NvmeController_t* controller,
    _In_ NvmeRequest_t*    request)
{
    int result = 0;

    switch (request->Kind) {
        case NvmeRequestKindRead:
        case NvmeRequestKindWrite:
            result = ctt_storage_transfer_response(&request->Message[0], request->Status, request->SectorsDone);
            break;
        case NvmeRequestKindFlush:
            result = ctt_storage_flush_response(&request->Message[0], request->Status);
            break;
    }
    if (result) {
        WARNING("NVMe %u: answering a %s of disk %u failed: %i", controller->Device->Base.Id,
            __KindName(request->Kind), request->Namespace->Descriptor.DeviceID, result);
    }
}

// Gives the buffer back, answers the deferred message of a slot's request
// once and frees the request and the slot. A flush has no buffer. A slot
// whose mapping could not be released is held, and is never used again.
static void
__FinishRequest(
    _In_ NvmeController_t*  controller,
    _In_ NvmeCommandSlot_t* slot)
{
    NvmeRequest_t*   request = slot->Request;
    NvmeNamespace_t* ns = request->Namespace;

    if (request->Kind != NvmeRequestKindFlush) {
        __ReleaseBuffer(controller, request);
    }
    if (request->State == NvmeRequestActive) {
        __Answer(controller, request);
    }
    free(request);
    slot->Request = NULL;
    slot->State = slot->PieceStage == NvmePieceNone ? NvmeSlotFree : NvmeSlotHeld;

    // The namespace may have gone while the request was in flight. It was
    // kept for this request, and goes with the last one.
    NvmeNamespaceRelease(controller, ns);
}

static void
__SetStatus(
    _In_ NvmeRequest_t* request,
    _In_ oserr_t        status)
{
    // The first error is the one the client gets.
    if (request->Status == OS_EOK) {
        request->Status = status;
    }
}

bool
NvmeRequestUsesNamespace(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns)
{
    uint16_t i;

    for (i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        if (controller->Slots[i].Request != NULL && controller->Slots[i].Request->Namespace == ns) {
            return true;
        }
    }
    return false;
}

uint16_t
NvmeRequestCommandsInFlight(
    _In_ NvmeController_t* controller)
{
    uint16_t count = 0;
    uint16_t i;

    for (i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        if (controller->Slots[i].State == NvmeSlotBusy) {
            count++;
        }
    }
    return count;
}

// Sets the CID and the deadline of a slot's command, puts the command in the
// I/O submission queue and writes the doorbell. The slot must be busy.
static oserr_t
__Submit(
    _In_ NvmeController_t*  controller,
    _In_ NvmeCommandSlot_t* slot,
    _In_ NvmeCommand_t*     command)
{
    oserr_t oserr;

    slot->DeadlineUs = DDKGetTimeUs(OSTimeSource_MONOTONIC) + NVME_IO_TIMEOUT_US;
    slot->Timeout = NvmeSlotInTime;
    slot->CommandId = NVME_CID(slot - controller->Slots, controller->Generation);

    command->CommandId = slot->CommandId;
    oserr = NvmeQueueSubmit(&controller->IoQueue, command);
    if (oserr != OS_EOK) {
        WARNING("NVMe %u: the I/O submission queue is full", controller->Device->Base.Id);
        return OS_EBUSY;
    }

    // A worker without commands to watch waits without a timer. The first
    // command in flight wakes it, so it checks the deadline.
    if (NvmeRequestCommandsInFlight(controller) == 1) {
        usched_cnd_notify_all(&controller->WorkerCondition);
    }

    // The command is in the queue now. A failed doorbell write leaves it
    // there, as the controller may still fetch it with the next doorbell
    // write. Its memory must stay mapped until it completes.
    oserr = DeviceIoWrite(
        &controller->Registers,
        controller->IoQueue.SubmissionDoorbell,
        controller->IoQueue.SubmissionTail,
        sizeof(uint32_t)
    );
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: writing the I/O submission doorbell failed: %u", controller->Device->Base.Id, oserr);
    }
    return OS_EOK;
}

// Maps the next piece of the slot's request, describes it with PRPs, begins
// the DMA transfer and submits one Read or Write command. A read moves data
// from the device into the buffer, a write the other way. On failure the
// caller releases what was set up (__ReleasePiece).
static oserr_t
__StartPiece(
    _In_ NvmeController_t*  controller,
    _In_ NvmeCommandSlot_t* slot)
{
    NvmeRequest_t*           request = slot->Request;
    size_t                   sectorSize = request->Namespace->Descriptor.SectorSize;
    size_t                   remaining = (size_t)(request->SectorCount - request->SectorsDone) * sectorSize;
    uint16_t                 slotIndex = (uint16_t)(slot - controller->Slots);
    struct DMAChunkLimits    limits = {
        .DirectLength = controller->DirectLength,
        .BounceLength = controller->BounceLength,
        .BlockLength = sectorSize
    };
    const struct DMASegment* segments;
    const struct DMASegment* listSegments;
    uint32_t                 segmentCount = 0;
    uint32_t                 listSegmentCount = 0;
    NvmePrpList_t            list;
    NvmeCommand_t            command;
    uint64_t                 prp1;
    uint64_t                 prp2;
    uint64_t                 firstSector = request->FirstSector + request->SectorsDone;
    enum DMADirection        direction = request->Kind == NvmeRequestKindWrite ? DMAToDevice : DMAFromDevice;
    size_t                   mapped = 0;
    const char*              reason;
    oserr_t                  oserr;

    oserr = DMAMapSHMChunk(
        controller->DmaContext,
        &request->Buffer,
        request->BufferOffset + (size_t)request->SectorsDone * sectorSize,
        remaining,
        direction,
        &g_mapRequirements,
        &limits,
        &slot->Mapping,
        &mapped
    );
    if (oserr == OS_EOOM || oserr == OS_EBUFFER) {
        // The device pool is short. The client sends the request again.
        WARNING("NVMe %u: no device pool memory for a piece at sector %llu: %u", controller->Device->Base.Id,
            (unsigned long long)firstSector, oserr);
        return OS_EBUSY;
    } else if (oserr != OS_EOK) {
        ERROR("NVMe %u: mapping %llu bytes at sector %llu failed: %u", controller->Device->Base.Id,
            (unsigned long long)remaining, (unsigned long long)firstSector, oserr);
        return oserr;
    }

    slot->PieceStage = NvmePieceMapped;
    if (mapped == 0 || mapped > remaining || (mapped % sectorSize) != 0) {
        ERROR("NVMe %u: DMAMapSHMChunk mapped %llu of %llu bytes, not whole sectors", controller->Device->Base.Id,
            (unsigned long long)mapped, (unsigned long long)remaining);
        return OS_EUNKNOWN;
    }

    // Every slot has its own PRP list, at its index in the PRP list area. The
    // area is contiguous, so it has one segment.
    segments = DMAMappingSegments(slot->Mapping, &segmentCount);
    listSegments = DMABufferSegments(controller->PrpListMemory, &listSegmentCount);
    list.Entries = (uint64_t*)((uint8_t*)DMABufferData(controller->PrpListMemory) +
        (size_t)slotIndex * NVME_PRP_LIST_SIZE);
    list.Address = listSegments[0].Address + (uint64_t)slotIndex * NVME_PRP_LIST_SIZE;
    list.Capacity = NVME_PRP_LIST_ENTRIES;
    
    oserr = NvmePrpBuild(segments, segmentCount, &list, &prp1, &prp2, &reason);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: a piece of %u segments at sector %llu cannot be described with PRPs: %s",
            controller->Device->Base.Id, segmentCount, (unsigned long long)firstSector, reason);
        return oserr;
    }

    // The CPU must not touch the bytes while the controller uses them.
    oserr = DMABeginTransfer(slot->Mapping, 0, mapped, SHMWaitNonBlocking, NULL);
    if (oserr == OS_EBUSY) {
        // Another user of the buffer still has it. The client sends the
        // request again.
        WARNING("NVMe %u: the buffer at sector %llu is in use, the request is refused for now",
            controller->Device->Base.Id, (unsigned long long)firstSector);
        return OS_EBUSY;
    } else if (oserr != OS_EOK) {
        ERROR("NVMe %u: beginning the DMA transfer at sector %llu failed: %u", controller->Device->Base.Id,
            (unsigned long long)firstSector, oserr);
        return oserr;
    }

    slot->PieceStage = NvmePieceTransfer;
    slot->PieceSectors = (uint32_t)(mapped / sectorSize);

    memset(&command, 0, sizeof(command));
    command.Opcode = request->Kind == NvmeRequestKindWrite ? NVME_IO_WRITE : NVME_IO_READ;
    command.Prp1 = prp1;
    command.Prp2 = prp2;
    command.NamespaceId = request->Namespace->Id;
    command.Cdw10 = (uint32_t)(firstSector & 0xFFFFFFFFU);
    command.Cdw11 = (uint32_t)(firstSector >> 32);
    command.Cdw12 = slot->PieceSectors - 1U;
    return __Submit(controller, slot, &command);
}

static NvmeCommandSlot_t*
__FindFreeSlot(
    _In_ NvmeController_t* controller)
{
    for (uint16_t i = 0; i < controller->SlotCount; i++) {
        if (controller->Slots[i].State == NvmeSlotFree) {
            return &controller->Slots[i];
        }
    }
    return NULL;
}

static oserr_t
__CheckTransfer(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns,
    _In_ bool              write,
    _In_ uint64_t          firstSector,
    _In_ size_t            sectorCount)
{
    uint64_t sectors = ns->Descriptor.SectorCount;

    if (write && (ns->Descriptor.Flags & STORAGE_READONLY)) {
        WARNING("NVMe %u: a write to disk %u is refused, as namespace %u is write protected",
            controller->Device->Base.Id, ns->Descriptor.DeviceID, ns->Id);
        return OS_EPERMISSIONS;
    }

    // StorageAttachTransfer needs a byte length that fits in 32 bits.
    if (sectorCount == 0 || sectorCount > UINT32_MAX / ns->Descriptor.SectorSize) {
        return OS_EINVALPARAMS;
    }
    if (sectorCount > sectors || firstSector > sectors - sectorCount) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
NvmeRequestTransfer(
    _In_ NvmeController_t*              controller,
    _In_ NvmeNamespace_t*               ns,
    _In_ struct gracht_message*         message,
    _In_ bool                           write,
    _In_ uint64_t                       firstSector,
    _In_ size_t                         sectorCount,
    _In_ const struct sys_shm_transfer* buffer)
{
    NvmeCommandSlot_t* slot;
    NvmeRequest_t*     request;
    oserr_t            oserr;

    // The worker is resetting the controller. The client sends the request
    // again, and a reset normally takes less than a second.
    if (controller->State == NvmeControllerResetting) {
        return OS_EBUSY;
    }

    oserr = __CheckTransfer(controller, ns, write, firstSector, sectorCount);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // With every slot busy the client sends the request again later, so
    // the buffer is not attached.
    slot = __FindFreeSlot(controller);
    if (slot == NULL) {
        return OS_EBUSY;
    }

    request = calloc(1, sizeof(NvmeRequest_t) + GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (request == NULL) {
        return OS_EOOM;
    }
    request->State = NvmeRequestActive;
    request->Kind = write ? NvmeRequestKindWrite : NvmeRequestKindRead;
    request->Namespace = ns;
    request->Buffer.ID = UUID_INVALID;
    request->FirstSector = firstSector;
    request->SectorCount = (uint32_t)sectorCount;
    request->Status = OS_EOK;

    oserr = StorageAttachTransfer(buffer, ns->Descriptor.SectorSize, sectorCount, write,
        &request->Buffer, &request->BufferOffset);
    if (oserr != OS_EOK) {
        free(request);
        return oserr;
    }

    slot->State = NvmeSlotBusy;
    slot->Request = request;
    oserr = __StartPiece(controller, slot);
    if (oserr != OS_EOK) {
        // The message is not deferred, so the caller answers it. Only the
        // slot and the buffer are cleaned up here.
        if (__ReleasePiece(controller, slot, 0) != OS_EOK) {
            ERROR("NVMe %u: CID %u is held, as its mapping could not be released",
                controller->Device->Base.Id, (uint32_t)(slot - controller->Slots));
        }
        __ReleaseBuffer(controller, request);
        free(request);
        slot->Request = NULL;
        slot->State = slot->PieceStage == NvmePieceNone ? NvmeSlotFree : NvmeSlotHeld;
        return oserr;
    }

    // From here on the request answers the message, once.
    gracht_server_defer_message(message, &request->Message[0]);
    return OS_EOK;
}

oserr_t
NvmeRequestFlush(
    _In_ NvmeController_t*      controller,
    _In_ NvmeNamespace_t*       ns,
    _In_ struct gracht_message* message)
{
    NvmeCommandSlot_t* slot;
    NvmeRequest_t*     request;
    NvmeCommand_t      command;
    oserr_t            oserr;
    int                result;

    if (controller->State == NvmeControllerResetting) {
        return OS_EBUSY;
    }

    // Without a volatile write cache every completed write is stored
    // already, so there is nothing to flush.
    if (!(controller->Identity.VolatileWriteCache & NVME_VWC_PRESENT)) {
        result = ctt_storage_flush_response(message, OS_EOK);
        if (result) {
            WARNING("NVMe %u: answering a flush of disk %u failed: %i", controller->Device->Base.Id,
                ns->Descriptor.DeviceID, result);
        }
        return OS_EOK;
    }

    // NVMe's Flush covers the writes that completed before it was
    // submitted. Those include every write answered before the flush
    // arrived, which is what the storage contract asks for. Writes still in
    // flight are not waited for.
    slot = __FindFreeSlot(controller);
    if (slot == NULL) {
        return OS_EBUSY;
    }

    request = calloc(1, sizeof(NvmeRequest_t) + GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (request == NULL) {
        return OS_EOOM;
    }

    request->State = NvmeRequestActive;
    request->Kind = NvmeRequestKindFlush;
    request->Namespace = ns;
    request->Buffer.ID = UUID_INVALID;
    request->Status = OS_EOK;

    // Flush carries no data, so it has no PRPs and no mapping.
    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_IO_FLUSH;
    command.NamespaceId = ns->Id;
    slot->State = NvmeSlotBusy;
    slot->Request = request;
    
    oserr = __Submit(controller, slot, &command);
    if (oserr != OS_EOK) {
        free(request);
        slot->Request = NULL;
        slot->State = NvmeSlotFree;
        return oserr;
    }

    // From here on the request answers the message, once its Flush command
    // has completed.
    gracht_server_defer_message(message, &request->Message[0]);
    return OS_EOK;
}

// Ends a flush after the completion of its Flush command.
static void
__CompleteFlush(
    _In_ NvmeController_t*  controller,
    _In_ NvmeCommandSlot_t* slot,
    _In_ uint16_t           completionStatus)
{
    NvmeRequest_t* request = slot->Request;
    oserr_t        status;

    status = NvmeRequestStatusToError(completionStatus);
    if (status != OS_EOK) {
        ERROR("NVMe %u: flush of disk %u failed: status type %u, code 0x%x, do not retry %u",
            controller->Device->Base.Id, request->Namespace->Descriptor.DeviceID,
            NVME_STATUS_TYPE(completionStatus), NVME_STATUS_CODE(completionStatus),
            NVME_STATUS_DNR(completionStatus));
        __SetStatus(request, status);
    }
    __FinishRequest(controller, slot);
}

// Ends the piece in a slot after its completion, then starts the next piece
// or answers the request.
static void
__CompletePiece(
    _In_ NvmeController_t*  controller,
    _In_ NvmeCommandSlot_t* slot,
    _In_ uint16_t           completionStatus)
{
    NvmeRequest_t* request = slot->Request;
    size_t         sectorSize = request->Namespace->Descriptor.SectorSize;
    oserr_t        status;
    oserr_t        oserr;

    status = NvmeRequestStatusToError(completionStatus);
    if (status != OS_EOK) {
        ERROR("NVMe %u: %s of %u sectors at sector %llu of disk %u failed: status type %u, code 0x%x, "
            "do not retry %u", controller->Device->Base.Id, __KindName(request->Kind), slot->PieceSectors,
            (unsigned long long)(request->FirstSector + request->SectorsDone),
            request->Namespace->Descriptor.DeviceID, NVME_STATUS_TYPE(completionStatus),
            NVME_STATUS_CODE(completionStatus), NVME_STATUS_DNR(completionStatus));
        __SetStatus(request, status);
    }

    // The completed length counts the bytes of a successful piece. For a
    // read they are copied back to the client. A write has nothing to copy
    // back, and the count only tells the DMA layer what the device took.
    oserr = __ReleasePiece(
        controller,
        slot,
        status == OS_EOK ? (size_t)slot->PieceSectors * sectorSize : 0
    );
    if (oserr != OS_EOK) {
        __SetStatus(request, oserr);
        __FinishRequest(controller, slot);
        return;
    }
    if (status == OS_EOK) {
        request->SectorsDone += slot->PieceSectors;
    }
    slot->PieceSectors = 0;

    if (request->Status == OS_EOK && request->SectorsDone < request->SectorCount) {
        oserr = __StartPiece(controller, slot);
        if (oserr == OS_EOK) {
            return;
        }

        __SetStatus(request, oserr);
        if (__ReleasePiece(controller, slot, 0) != OS_EOK) {
            ERROR("NVMe %u: CID %u is held, as its mapping could not be released",
                controller->Device->Base.Id, (uint32_t)(slot - controller->Slots));
        }
    }
    __FinishRequest(controller, slot);
}

void
NvmeRequestHandleCompletions(
    _In_ NvmeController_t* controller)
{
    NvmeCompletion_t   completion;
    NvmeCommandSlot_t* slot;
    int                taken = 0;
    oserr_t            oserr;

    for (;;) {
        oserr = NvmeQueueTakeCompletion(&controller->IoQueue, &completion);
        if (oserr == OS_ENOENT) {
            break;
        }

        taken++;
        if (oserr != OS_EOK) {
            WARNING("NVMe %u: I/O completion for CID %u reports submission head %u, outside the queue",
                controller->Device->Base.Id, completion.CommandId, completion.SubmissionHead);
        }

        // A completion from before the last reset has an older generation in
        // its CID. It must not end a newer command in the same slot.
        if (NVME_CID_GENERATION(completion.CommandId) != (controller->Generation & NVME_CID_GENERATION_MASK)) {
            WARNING("NVMe %u: I/O completion for CID 0x%x of generation %u, from before the reset to generation %u",
                controller->Device->Base.Id, completion.CommandId, NVME_CID_GENERATION(completion.CommandId),
                controller->Generation & NVME_CID_GENERATION_MASK);
            continue;
        }

        // A busy slot always has a command at the controller while the
        // module lock is free. Any other CID has no command waiting.
        slot = NULL;
        if (NVME_CID_SLOT(completion.CommandId) < controller->SlotCount) {
            slot = &controller->Slots[NVME_CID_SLOT(completion.CommandId)];
        }

        if (slot == NULL || slot->State != NvmeSlotBusy || slot->CommandId != completion.CommandId) {
            WARNING("NVMe %u: I/O completion for CID 0x%x, which no command waits for",
                controller->Device->Base.Id, completion.CommandId);
            continue;
        }

        if (slot->Request->Kind == NvmeRequestKindFlush) {
            __CompleteFlush(controller, slot, completion.Status);
        } else {
            __CompletePiece(controller, slot, completion.Status);
        }
    }

    if (taken == 0) {
        return;
    }

    oserr = DeviceIoWrite(
        &controller->Registers,
        controller->IoQueue.CompletionDoorbell,
        controller->IoQueue.CompletionHead,
        sizeof(uint32_t)
    );
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: writing the I/O completion doorbell failed: %u", controller->Device->Base.Id, oserr);
    }
}

oserr_t
NvmeRequestEndAll(
    _In_ NvmeController_t* controller,
    _In_ oserr_t           result)
{
    oserr_t  firstError = OS_EOK;
    oserr_t  oserr;

    for (uint16_t i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        NvmeCommandSlot_t* slot = &controller->Slots[i];

        if (slot->State == NvmeSlotFree) {
            continue;
        }

        // No byte of a stopped piece is copied back.
        oserr = __ReleasePiece(controller, slot, 0);
        if (oserr != OS_EOK && firstError == OS_EOK) {
            firstError = oserr;
        }
        if (slot->Request != NULL) {
            __SetStatus(slot->Request, result);
            __FinishRequest(controller, slot);
        } else if (slot->PieceStage == NvmePieceNone) {
            slot->State = NvmeSlotFree;
        }
    }
    return firstError;
}

void
NvmeRequestFailKept(
    _In_ NvmeController_t* controller)
{
    for (uint16_t i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        NvmeRequest_t* request = controller->Slots[i].Request;

        if (request == NULL || request->State != NvmeRequestActive) {
            continue;
        }

        // The client gets its answer, but the buffer stays attached and
        // mapped, as the controller may still use it.
        ERROR("NVMe %u: the %s at sector %llu of disk %u fails, its buffer is kept", controller->Device->Base.Id,
            __KindName(request->Kind), (unsigned long long)request->FirstSector,
            request->Namespace->Descriptor.DeviceID);
        request->Status = OS_EDEVFAULT;
        __Answer(controller, request);
        request->State = NvmeRequestAnswered;
    }
}
