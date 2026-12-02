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
 * One NVMe submission and completion queue pair: ring indexes, the phase bit
 * and doorbell offsets. See nvme.h for the interface.
 *
 * The controller writes completion entries into host memory while the
 * driver reads them, so a completion entry is read through a volatile
 * pointer. Its status word is read first. Only when the phase bit shows a new
 * entry is the rest of the entry read, after a read barrier, so the CPU does
 * not use fields it read before the controller finished the entry.
 */

#include <os/barrier.h>
#include <string.h>

#include "nvme.h"

size_t
NvmeQueueDoorbellOffset(
    _In_ uint16_t      queueId,
    _In_ enum NvmeRing ring,
    _In_ uint32_t      stride)
{
    size_t index = ((size_t)queueId * 2U) + (ring == NvmeRingCompletion ? 1U : 0U);

    return NVME_REG_DOORBELLS + (index * stride);
}

void
NvmeQueueInitialize(
    _Out_ NvmeQueue_t*      queue,
    _In_  uint16_t          queueId,
    _In_  uint16_t          depth,
    _In_  uint32_t          stride,
    _In_  NvmeCommand_t*    submissions,
    _In_  NvmeCompletion_t* completions)
{
    memset(queue, 0, sizeof(NvmeQueue_t));
    queue->Id = queueId;
    queue->Depth = depth;
    queue->Submissions = submissions;
    queue->Completions = completions;

    // The controller writes the first round of completion entries with the
    // phase bit set. The memory starts zeroed, so no entry looks new yet.
    queue->ExpectedPhase = 1;
    queue->SubmissionDoorbell = NvmeQueueDoorbellOffset(queueId, NvmeRingSubmission, stride);
    queue->CompletionDoorbell = NvmeQueueDoorbellOffset(queueId, NvmeRingCompletion, stride);
}

uint16_t
NvmeQueueFreeSlots(
    _In_ const NvmeQueue_t* queue)
{
    uint16_t used;

    // One slot always stays free. Otherwise a full ring would look empty,
    // with the tail equal to the head.
    used = (uint16_t)((queue->SubmissionTail + queue->Depth - queue->SubmissionHead) % queue->Depth);
    return (uint16_t)(queue->Depth - 1U - used);
}

oserr_t
NvmeQueueSubmit(
    _InOut_ NvmeQueue_t*         queue,
    _In_    const NvmeCommand_t* command)
{
    if (NvmeQueueFreeSlots(queue) == 0) {
        return OS_EBUSY;
    }

    memcpy(&queue->Submissions[queue->SubmissionTail], command, sizeof(NvmeCommand_t));
    queue->SubmissionTail = (uint16_t)((queue->SubmissionTail + 1U) % queue->Depth);

    // The entry must be in memory before the controller learns of the new
    // tail through the doorbell.
    dma_wmb();
    return OS_EOK;
}

oserr_t
NvmeQueueTakeCompletion(
    _InOut_ NvmeQueue_t*      queue,
    _Out_   NvmeCompletion_t* completionOut)
{
    volatile NvmeCompletion_t* entry = &queue->Completions[queue->CompletionHead];
    uint16_t                   status;

    status = entry->Status;
    if ((status & NVME_STATUS_PHASE) != queue->ExpectedPhase) {
        return OS_ENOENT;
    }

    // The phase bit is the last thing the controller writes. The rest of the
    // entry is read only after it.
    dma_rmb();
    completionOut->Result = entry->Result;
    completionOut->Reserved = entry->Reserved;
    completionOut->SubmissionHead = entry->SubmissionHead;
    completionOut->SubmissionQueueId = entry->SubmissionQueueId;
    completionOut->CommandId = entry->CommandId;
    completionOut->Status = status;

    queue->CompletionHead++;
    if (queue->CompletionHead == queue->Depth) {
        queue->CompletionHead = 0;
        queue->ExpectedPhase ^= 1U;
    }

    if (completionOut->SubmissionHead >= queue->Depth) {
        return OS_EPROTOCOL;
    }
    queue->SubmissionHead = completionOut->SubmissionHead;
    return OS_EOK;
}
