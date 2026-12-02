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
 * NVMe admin commands: Identify, Set Features, the creation of the I/O queue
 * pair, Abort, Get Log Page and the Asynchronous Event Request. The worker
 * runs one admin command at a time: it submits it and waits, and the
 * interrupt event hands the completion over (NvmeAdminHandleCompletions).
 * Next to it, one Asynchronous Event Request stays at the controller with
 * its own command ID. Its completion is handed to the worker as a reported
 * event. See nvme.h for the interface.
 */

#define __TRACE
#include <ddk/io.h>
#include <ddk/utils.h>
#include <string.h>

#include "nvme.h"

// Copies a space padded Identify string and removes the trailing padding.
// output has room for length + 1 bytes.
static void
__CopyIdentifyString(
    _Out_ char*          output,
    _In_  const uint8_t* input,
    _In_  size_t         length)
{
    memcpy(output, input, length);
    output[length] = '\0';
    while (length > 0 && (output[length - 1] == ' ' || output[length - 1] == '\0')) {
        output[--length] = '\0';
    }
}

// The largest transfer in KiB that MDTS allows, 0 for no limit. MDTS counts
// in minimum memory pages, which are 4 KiB here (NvmeControllerReadCapabilities
// refuses any other size).
static uint32_t
__TransferLimitKiB(
    _In_ uint8_t maximumTransferSize)
{
    if (maximumTransferSize == 0) {
        return 0;
    }
    if (maximumTransferSize > 20) {
        return UINT32_MAX;
    }
    return 4U << maximumTransferSize;
}

static oserr_t
__Execute(
    _In_ NvmeController_t* controller,
    _In_ NvmeCommand_t*    command)
{
    NvmeCompletion_t* completion = &controller->AdminCommand.Completion;
    uint16_t          status;
    oserr_t           oserr;

    // The command ID only has to differ from the commands still in the
    // queue. The worker sends one at a time, so a counter is enough. It
    // skips the ID of the Asynchronous Event Request, which stays queued.
    command->CommandId = controller->NextCommandId++;
    if (controller->NextCommandId == NVME_ASYNC_EVENT_COMMAND_ID) {
        controller->NextCommandId = 0;
    }
    controller->AdminCommand.CommandId = command->CommandId;
    controller->AdminCommand.State = NvmeAdminCommandWaiting;

    oserr = NvmeQueueSubmit(&controller->AdminQueue, command);
    if (oserr != OS_EOK) {
        controller->AdminCommand.State = NvmeAdminCommandIdle;
        ERROR("NVMe %u: the admin queue is full", controller->Device->Base.Id);
        return oserr;
    }

    oserr = DeviceIoWrite(&controller->Registers, controller->AdminQueue.SubmissionDoorbell,
        controller->AdminQueue.SubmissionTail, sizeof(uint32_t));
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: writing the admin submission doorbell failed: %u", controller->Device->Base.Id, oserr);
        return oserr;
    }

    // A command that does not complete stays in the queue. The controller
    // may still finish it later, and only the teardown stops it.
    oserr = NvmeWorkerWaitAdmin(controller, NVME_ADMIN_TIMEOUT_US);
    if (oserr != OS_EOK) {
        if (oserr == OS_ETIMEOUT) {
            ERROR("NVMe %u: admin command 0x%x (CID %u) did not complete within %u s",
                controller->Device->Base.Id, command->Opcode, command->CommandId,
                NVME_ADMIN_TIMEOUT_US / 1000000U);
        }
        return oserr;
    }

    controller->AdminCommand.State = NvmeAdminCommandIdle;
    status = completion->Status;
    if (NVME_STATUS_CODE(status) != 0 || NVME_STATUS_TYPE(status) != 0) {
        ERROR("NVMe %u: admin command 0x%x failed: status type %u, code 0x%x, do not retry %u",
            controller->Device->Base.Id, command->Opcode, NVME_STATUS_TYPE(status),
            NVME_STATUS_CODE(status), NVME_STATUS_DNR(status));
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

static void
__DecodeIdentity(
    _In_  const NvmeIdentifyController_t* data,
    _Out_ NvmeIdentity_t*                 identity)
{
    identity->VendorId = data->VendorId;
    __CopyIdentifyString(identity->Serial, data->SerialNumber, sizeof(data->SerialNumber));
    __CopyIdentifyString(identity->Model, data->ModelNumber, sizeof(data->ModelNumber));
    __CopyIdentifyString(identity->Firmware, data->FirmwareRevision, sizeof(data->FirmwareRevision));
    identity->MaximumTransferSize = data->MaximumTransferSize;
    identity->VolatileWriteCache = data->VolatileWriteCache;
    identity->SubmissionEntrySizes = data->SubmissionEntrySizes;
    identity->CompletionEntrySizes = data->CompletionEntrySizes;
    identity->OptionalCommands = data->OptionalCommands;
    identity->NamespaceCount = data->NamespaceCount;
    identity->ShutdownLatencyUs = data->EntryLatency;
    identity->AsyncEventsSupported = data->AsyncEventsSupported;
}

// The driver writes 64-byte submission and 16-byte completion entries. The
// sizes the controller accepts must include them.
static bool
__EntrySizeAllowed(
    _In_ uint8_t sizes,
    _In_ uint8_t shift)
{
    return NVME_ENTRY_SIZE_REQUIRED(sizes) <= shift && shift <= NVME_ENTRY_SIZE_LARGEST(sizes);
}

// The device address of a contiguous allocation.
static uint64_t
__BufferAddress(
    _In_ struct DMABuffer* buffer)
{
    const struct DMASegment* segments;
    uint32_t                 count;

    segments = DMABufferSegments(buffer, &count);
    return segments[0].Address;
}

oserr_t
NvmeAdminIdentify(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          cns,
    _In_ uint32_t          namespaceId)
{
    NvmeCommand_t command;

    // The buffer is one page, so PRP1 alone describes it.
    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_IDENTIFY;
    command.NamespaceId = namespaceId;
    command.Prp1 = __BufferAddress(controller->IdentifyMemory);
    command.Cdw10 = cns;
    return __Execute(controller, &command);
}

oserr_t
NvmeAdminIdentifyController(
    _In_ NvmeController_t* controller)
{
    NvmeIdentity_t* identity = &controller->Identity;
    oserr_t         oserr;

    oserr = NvmeAdminIdentify(controller, NVME_IDENTIFY_CNS_CONTROLLER, 0);
    if (oserr != OS_EOK) {
        return oserr;
    }

    __DecodeIdentity(DMABufferData(controller->IdentifyMemory), identity);
    NOTICE("NVMe %u: \"%s\", serial \"%s\", firmware \"%s\", vendor 0x%04x, MDTS %u (%u KiB), VWC %u, "
        "namespaces %u, SQES 0x%02x, CQES 0x%02x, RTD3E %u us",
        controller->Device->Base.Id, identity->Model, identity->Serial, identity->Firmware,
        identity->VendorId, identity->MaximumTransferSize, __TransferLimitKiB(identity->MaximumTransferSize),
        identity->VolatileWriteCache & NVME_VWC_PRESENT, identity->NamespaceCount,
        identity->SubmissionEntrySizes, identity->CompletionEntrySizes, identity->ShutdownLatencyUs);

    if (!__EntrySizeAllowed(identity->SubmissionEntrySizes, NVME_SUBMISSION_ENTRY_SHIFT) ||
        !__EntrySizeAllowed(identity->CompletionEntrySizes, NVME_COMPLETION_ENTRY_SHIFT)) {
        ERROR("NVMe %u: the controller does not take 64-byte submission and 16-byte completion entries",
            controller->Device->Base.Id);
        return OS_ENOTSUPPORTED;
    }
    NvmeRequestSetLimits(controller);
    return OS_EOK;
}

oserr_t
NvmeAdminSetQueueCount(
    _In_ NvmeController_t* controller)
{
    NvmeCommand_t command;
    uint32_t      granted;
    oserr_t       oserr;

    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_SET_FEATURES;
    command.Cdw10 = NVME_FEATURE_NUMBER_OF_QUEUES;
    command.Cdw11 = NVME_QUEUE_COUNTS(1, 1);
    oserr = __Execute(controller, &command);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A controller grants at least one queue of each kind, and may grant
    // more than asked for. The driver uses one pair either way.
    granted = controller->AdminCommand.Completion.Result;
    NOTICE("NVMe %u: %u submission and %u completion queues granted, one pair of %u entries used",
        controller->Device->Base.Id, NVME_QUEUES_GRANTED_SUBMISSION(granted),
        NVME_QUEUES_GRANTED_COMPLETION(granted), controller->IoQueue.Depth);
    return OS_EOK;
}

oserr_t
NvmeAdminCreateIoQueues(
    _In_ NvmeController_t* controller)
{
    NvmeCommand_t command;
    oserr_t       oserr;

    // The completion queue comes first, as the submission queue names it.
    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_CREATE_IO_COMPLETION_QUEUE;
    command.Prp1 = __BufferAddress(controller->IoCompletionMemory);
    command.Cdw10 = NVME_QUEUE_ID_AND_SIZE(NVME_IO_QUEUE_ID, controller->IoQueue.Depth);
    command.Cdw11 = NVME_QUEUE_CONTIGUOUS | NVME_COMPLETION_QUEUE_INTERRUPTS |
        NVME_COMPLETION_QUEUE_VECTOR(controller->IoVector);
    oserr = __Execute(controller, &command);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: creating the I/O completion queue failed: %u", controller->Device->Base.Id, oserr);
        return oserr;
    }

    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_CREATE_IO_SUBMISSION_QUEUE;
    command.Prp1 = __BufferAddress(controller->IoSubmissionMemory);
    command.Cdw10 = NVME_QUEUE_ID_AND_SIZE(NVME_IO_QUEUE_ID, controller->IoQueue.Depth);
    command.Cdw11 = NVME_QUEUE_CONTIGUOUS | NVME_SUBMISSION_QUEUE_COMPLETION(NVME_IO_QUEUE_ID);
    oserr = __Execute(controller, &command);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: creating the I/O submission queue failed: %u", controller->Device->Base.Id, oserr);
        return oserr;
    }

    // From here on the interrupt event drains the I/O completion queue. A
    // failure above leaves a completion queue that nothing posts to, and the
    // disable deletes it.
    controller->Setup = NvmeSetupIoQueues;
    return OS_EOK;
}

oserr_t
NvmeAdminAbort(
    _In_  NvmeController_t*      controller,
    _In_  uint16_t               commandId,
    _Out_ enum NvmeAbortOutcome* outcomeOut)
{
    NvmeCommand_t command;
    oserr_t       oserr;

    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_ABORT;
    command.Cdw10 = NVME_ABORT_TARGET(NVME_IO_QUEUE_ID, commandId);
    oserr = __Execute(controller, &command);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *outcomeOut = (controller->AdminCommand.Completion.Result & NVME_ABORT_NOT_DONE) ? NvmeAbortNotDone : NvmeAbortDone;
    return OS_EOK;
}

oserr_t
NvmeAdminRequestEvent(
    _In_ NvmeController_t* controller)
{
    NvmeCommand_t command;
    oserr_t       oserr;

    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_ASYNC_EVENT_REQUEST;
    command.CommandId = NVME_ASYNC_EVENT_COMMAND_ID;
    oserr = NvmeQueueSubmit(&controller->AdminQueue, &command);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: the admin queue is full, the Asynchronous Event Request is not sent",
            controller->Device->Base.Id);
        return oserr;
    }
    controller->AsyncEvent.State = NvmeAsyncEventQueued;

    oserr = DeviceIoWrite(&controller->Registers, controller->AdminQueue.SubmissionDoorbell,
        controller->AdminQueue.SubmissionTail, sizeof(uint32_t));
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: writing the admin submission doorbell failed: %u", controller->Device->Base.Id, oserr);
    }
    return oserr;
}

oserr_t
NvmeAdminStartEvents(
    _In_ NvmeController_t* controller)
{
    NvmeCommand_t command;
    oserr_t       oserr;

    // The configuration is lost with every reset, so it is set each time.
    // Only the events OAES lists may be enabled.
    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_SET_FEATURES;
    command.Cdw10 = NVME_FEATURE_ASYNC_EVENT_CONFIGURATION;
    command.Cdw11 = controller->Identity.AsyncEventsSupported & NVME_ASYNC_EVENT_NAMESPACE_NOTICES;
    oserr = __Execute(controller, &command);
    if (oserr == OS_EDEVFAULT) {
        WARNING("NVMe %u: the controller refused the asynchronous event configuration, namespace changes are "
            "not reported", controller->Device->Base.Id);
    } else if (oserr != OS_EOK) {
        return oserr;
    }
    return NvmeAdminRequestEvent(controller);
}

oserr_t
NvmeAdminReadLog(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          logId,
    _In_ uint32_t          namespaceId,
    _In_ uint32_t          bytes)
{
    NvmeCommand_t command;

    // The Identify buffer is one page, so PRP1 alone describes it. RAE is
    // clear, so reading the page clears the event that named it.
    memset(&command, 0, sizeof(command));
    command.Opcode = NVME_ADMIN_GET_LOG_PAGE;
    command.NamespaceId = namespaceId;
    command.Prp1 = __BufferAddress(controller->IdentifyMemory);
    command.Cdw10 = NVME_LOG_PAGE_CDW10(logId, bytes);
    command.Cdw11 = NVME_LOG_PAGE_CDW11(bytes);
    return __Execute(controller, &command);
}

// Hands the completion of the Asynchronous Event Request to the worker. An
// event is reported to it. An error status stops the request until the next
// reset, so a controller that keeps failing it does not cause a loop.
static void
__HandleEventCompletion(
    _In_ NvmeController_t*       controller,
    _In_ const NvmeCompletion_t* completion)
{
    uint16_t status = completion->Status;

    if (controller->AsyncEvent.State != NvmeAsyncEventQueued) {
        WARNING("NVMe %u: an Asynchronous Event Request completed, but none was sent", controller->Device->Base.Id);
        return;
    }
    if (NVME_STATUS_CODE(status) != 0 || NVME_STATUS_TYPE(status) != 0) {
        controller->AsyncEvent.State = NvmeAsyncEventStopped;
        WARNING("NVMe %u: the Asynchronous Event Request ended with status type %u, code 0x%x. It is sent again "
            "after the next reset", controller->Device->Base.Id, NVME_STATUS_TYPE(status), NVME_STATUS_CODE(status));
        return;
    }
    controller->AsyncEvent.Result = completion->Result;
    controller->AsyncEvent.State = NvmeAsyncEventReported;
    usched_cnd_notify_all(&controller->WorkerCondition);
}

void
NvmeAdminHandleCompletions(
    _In_ NvmeController_t* controller)
{
    NvmeAdminCommand_t* waiting = &controller->AdminCommand;
    NvmeCompletion_t    completion;
    int                 taken = 0;
    oserr_t             oserr;

    for (;;) {
        oserr = NvmeQueueTakeCompletion(&controller->AdminQueue, &completion);
        if (oserr == OS_ENOENT) {
            break;
        }
        taken++;
        if (oserr != OS_EOK) {
            WARNING("NVMe %u: admin completion for CID %u reports submission head %u, outside the queue",
                controller->Device->Base.Id, completion.CommandId, completion.SubmissionHead);
        }

        if (completion.CommandId == NVME_ASYNC_EVENT_COMMAND_ID) {
            __HandleEventCompletion(controller, &completion);
        } else if (waiting->State == NvmeAdminCommandWaiting && completion.CommandId == waiting->CommandId) {
            waiting->Completion = completion;
            waiting->State = NvmeAdminCommandCompleted;
            usched_cnd_notify_all(&controller->WorkerCondition);
        } else {
            WARNING("NVMe %u: admin completion for CID %u, which no command waits for",
                controller->Device->Base.Id, completion.CommandId);
        }
    }

    if (taken == 0) {
        return;
    }
    oserr = DeviceIoWrite(&controller->Registers, controller->AdminQueue.CompletionDoorbell,
        controller->AdminQueue.CompletionHead, sizeof(uint32_t));
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: writing the admin completion doorbell failed: %u", controller->Device->Base.Id, oserr);
    }
}
