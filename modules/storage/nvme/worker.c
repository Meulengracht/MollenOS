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
 * The NVMe controller worker: a usched job per controller that runs the
 * bring-up, then watches the commands in flight and recovers the
 * controller, and the waits that release the module lock. See nvme.h for
 * the interface and docs/nvme-driver-design.md, "Errors, timeouts and
 * recovery".
 *
 * Recovery, in order:
 * 1. A command is late (its slot's DeadlineUs passed): one Abort is sent,
 *    and the command gets a new deadline. It is answered when it completes,
 *    aborted or not.
 * 2. The Abort fails or times out, the command is still late after it, or
 *    CSTS.CFS shows a fatal error: the controller is reset.
 *
 * Asynchronous events: the interrupt event reports the completion of the
 * Asynchronous Event Request to the worker (NvmeAsyncEventReported). The
 * worker reads the log page the event names, which lets the controller
 * report events of that type again, handles the event, and sends the
 * request again. A Namespace Attribute Changed notice runs the namespace
 * scan, which keeps the disks that did not change.
 *
 * The bring-up waits on the hardware for up to CAP.TO at a time, and up to
 * 60 seconds for an admin command. The module lock is released during each
 * wait, so the interrupt event and the IPC handlers of other controllers can
 * run. A removal marks the controller NvmeControllerRemoving and wakes the
 * worker. The worker checks for it after every wait and between the steps,
 * and leaves the teardown to the removal.
 */

#define __TRACE
#include <ddk/time.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>
#include <os/usched/usched.h>
#include <time.h>

#include "nvme.h"

// The order of the bring-up, "Controller bring-up" in
// docs/nvme-driver-design.md, steps 1 to 7, then the I/O queues and the
// namespace scan. The step that maps BAR0 also asks for DevicePrepare. The
// disks are registered after the last step (NvmeWorkerBringUp).
struct __BringUpStep {
    const char* Name;
    oserr_t   (*Run)(NvmeController_t* controller);
};

static const struct __BringUpStep g_bringUpSteps[] = {
    { "map BAR0", NvmeControllerMapRegisters },
    { "read CAP and VS", NvmeControllerReadCapabilities },
    { "disable", NvmeControllerDisable },
    { "admin queue", NvmeControllerSetupAdminQueue },
    { "DeviceStart", NvmeControllerStart },
    { "interrupts", NvmeInterruptSetup },
    { "enable", NvmeControllerEnable },
    { "Identify Controller", NvmeAdminIdentifyController },
    { "number of queues", NvmeAdminSetQueueCount },
    { "I/O queues", NvmeAdminCreateIoQueues },
    { "namespaces", NvmeNamespaceScan },
    { "asynchronous events", NvmeAdminStartEvents }
};

// The reset runs these after the disable, the end of the commands in flight
// and the queue reset. The memory, the vectors and bus mastering are kept.
static const struct __BringUpStep g_resetSteps[] = {
    { "enable", NvmeControllerEnable },
    { "Identify Controller", NvmeAdminIdentifyController },
    { "number of queues", NvmeAdminSetQueueCount },
    { "I/O queues", NvmeAdminCreateIoQueues },
    { "namespaces", NvmeNamespaceScan },
    { "asynchronous events", NvmeAdminStartEvents }
};

// What a scan of the commands in flight found.
enum __ScanResult {
    __ScanDone,
    __ScanNeedsReset
};

oserr_t
NvmeWorkerWaitAdmin(
    _In_ NvmeController_t* controller,
    _In_ uint64_t          timeoutUs)
{
    struct timespec deadline;
    int             result;

    // The condition takes the deadline as a time on the monotonic clock. Every
    // wait below uses the same deadline, so wake-ups that change nothing do
    // not extend it.
    if (usched_deadline_after_us(timeoutUs, &deadline) != 0) {
        ERROR("NVMe %u: reading the monotonic clock for the admin wait failed: %i", controller->Device->Base.Id, errno);
        return OS_EUNKNOWN;
    }

    // The interrupt event sets the state and notifies the condition. A
    // removal notifies it too. A wake-up that changed neither waits again.
    while (controller->AdminCommand.State != NvmeAdminCommandCompleted) {
        if (controller->State == NvmeControllerRemoving) {
            return OS_ECANCELLED;
        }
        result = usched_cnd_timedwait(&controller->WorkerCondition, controller->Lock, &deadline);
        if (result != 0 && controller->AdminCommand.State != NvmeAdminCommandCompleted) {
            if (errno == ETIME) {
                return OS_ETIMEOUT;
            }
            ERROR("NVMe %u: waiting for the admin command failed: %i", controller->Device->Base.Id, errno);
            return OS_EUNKNOWN;
        }
    }
    return OS_EOK;
}

oserr_t
NvmeWorkerBringUp(
    _In_ NvmeController_t* controller)
{
    oserr_t status;
    oserr_t cleanup;
    size_t  i;

    for (i = 0; i < sizeof(g_bringUpSteps) / sizeof(g_bringUpSteps[0]); i++) {
        if (controller->State == NvmeControllerRemoving) {
            return OS_ECANCELLED;
        }

        status = g_bringUpSteps[i].Run(controller);
        if (status == OS_EOK) {
            continue;
        }

        // A removal that came during the step does the teardown itself.
        if (controller->State == NvmeControllerRemoving) {
            return OS_ECANCELLED;
        }
        ERROR("NVMe %u: bring-up step \"%s\" failed: %u", controller->Device->Base.Id,
            g_bringUpSteps[i].Name, status);
        cleanup = NvmeControllerDestroy(controller);
        if (cleanup != OS_EOK) {
            ERROR("NVMe %u: releasing the controller after the failed bring-up did not finish: %u",
                controller->Device->Base.Id, cleanup);
        }
        if (controller->State != NvmeControllerUnresponsive) {
            controller->State = NvmeControllerFailed;
        }
        return status;
    }

    // A removal during the last step must not leave disks behind.
    if (controller->State == NvmeControllerRemoving) {
        return OS_ECANCELLED;
    }

    // filed asks for the disks at once. Nothing waits from here on, so the
    // controller is ready before filed's first request gets the module lock.
    NvmeNamespaceRegisterAll(controller);
    controller->State = NvmeControllerReady;
    NOTICE("NVMe %u: controller ready", controller->Device->Base.Id);
    return OS_EOK;
}

// Runs the steps of table from the first, and logs the one that fails. Checks
// for a removal before each step and after the last.
static oserr_t
__RunSteps(
    _In_ NvmeController_t*           controller,
    _In_ const struct __BringUpStep* steps,
    _In_ size_t                      count,
    _In_ const char*                 what)
{
    oserr_t status;
    size_t  i;

    for (i = 0; i < count; i++) {
        if (controller->State == NvmeControllerRemoving) {
            return OS_ECANCELLED;
        }
        status = steps[i].Run(controller);
        if (status != OS_EOK) {
            if (controller->State != NvmeControllerRemoving) {
                ERROR("NVMe %u: %s step \"%s\" failed: %u", controller->Device->Base.Id, what, steps[i].Name,
                    status);
            }
            return status;
        }
    }
    if (controller->State == NvmeControllerRemoving) {
        return OS_ECANCELLED;
    }
    return OS_EOK;
}

// One reset attempt. The controller is disabled first. If it never reports
// that it stopped, it is given up (NvmeControllerStopUnresponsive).
static oserr_t
__ResetOnce(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    status = NvmeControllerDisable(controller);
    if (status != OS_EOK) {
        NvmeControllerStopUnresponsive(controller);
        return status;
    }
    controller->Setup = NvmeSetupInterrupts;
    if (controller->State == NvmeControllerRemoving) {
        return OS_ECANCELLED;
    }

    // The controller no longer reads or writes memory, so every command it
    // had is ended. A slot whose mapping cannot be released stays held.
    status = NvmeRequestEndAll(controller, OS_EDEVFAULT);
    if (status != OS_EOK) {
        WARNING("NVMe %u: not every command could be released at the reset: %u", controller->Device->Base.Id,
            status);
    }

    // CIDs from here on carry the new generation. The admin command the
    // worker waited for, if any, and the Asynchronous Event Request are gone
    // with the old admin queue. The last reset step sends a new request.
    controller->Generation++;
    controller->AdminCommand.State = NvmeAdminCommandIdle;
    controller->AsyncEvent.State = NvmeAsyncEventIdle;
    status = NvmeControllerResetQueues(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __RunSteps(controller, g_resetSteps, sizeof(g_resetSteps) / sizeof(g_resetSteps[0]), "reset");
    if (status != OS_EOK) {
        return status;
    }
    NvmeNamespaceRegisterAll(controller);
    return OS_EOK;
}

oserr_t
NvmeWorkerReset(
    _In_ NvmeController_t* controller)
{
    oserr_t  status = OS_EOK;
    uint32_t attempt;

    for (attempt = 1; attempt <= NVME_RESET_ATTEMPTS; attempt++) {
        if (controller->State == NvmeControllerRemoving) {
            return OS_ECANCELLED;
        }
        controller->State = NvmeControllerResetting;
        WARNING("NVMe %u: resetting the controller, attempt %u of %u", controller->Device->Base.Id, attempt,
            NVME_RESET_ATTEMPTS);

        status = __ResetOnce(controller);
        if (status == OS_EOK) {
            controller->State = NvmeControllerReady;
            NOTICE("NVMe %u: the reset is done, controller ready", controller->Device->Base.Id);
            return OS_EOK;
        }
        if (controller->State == NvmeControllerRemoving) {
            return OS_ECANCELLED;
        }
        if (controller->State == NvmeControllerUnresponsive) {
            return status;
        }
    }

    // The disks go away. The controller stays as it is until the removal
    // releases it.
    ERROR("NVMe %u: %u resets in a row failed, the controller is given up and its disks are removed",
        controller->Device->Base.Id, NVME_RESET_ATTEMPTS);
    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    controller->State = NvmeControllerFailed;
    return status;
}

// Checks CSTS.CFS and the deadlines of the commands in flight. A late
// command gets one Abort, which the worker waits for here with the module
// lock released. The slots can change during that wait, so the scan ends
// after one Abort and the next scan looks again.
static enum __ScanResult
__Scan(
    _In_ NvmeController_t* controller)
{
    enum NvmeAbortOutcome outcome;
    NvmeCommandSlot_t*    slot;
    uint32_t              status;
    uint64_t              now;
    uint16_t              commandId;
    uint16_t              i;
    oserr_t               oserr;

    status = NvmeControllerReadStatus(controller);
    if (status & NVME_CSTS_CFS) {
        ERROR("NVMe %u: the controller reports a fatal error (CSTS 0x%x)", controller->Device->Base.Id, status);
        return __ScanNeedsReset;
    }

    now = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    for (i = 0; i < controller->SlotCount; i++) {
        slot = &controller->Slots[i];
        if (slot->State != NvmeSlotBusy || now < slot->DeadlineUs) {
            continue;
        }

        if (slot->Timeout == NvmeSlotAbortSent) {
            ERROR("NVMe %u: CID 0x%x did not complete after its Abort", controller->Device->Base.Id, slot->CommandId);
            return __ScanNeedsReset;
        }

        // The command gets a new deadline for after its Abort.
        commandId = slot->CommandId;
        WARNING("NVMe %u: CID 0x%x did not complete within %u s, sending an Abort", controller->Device->Base.Id,
            commandId, NVME_IO_TIMEOUT_US / 1000000U);
        slot->Timeout = NvmeSlotAbortSent;
        slot->DeadlineUs = now + NVME_IO_TIMEOUT_US;
        oserr = NvmeAdminAbort(controller, commandId, &outcome);
        if (oserr == OS_ECANCELLED) {
            return __ScanDone;
        }
        if (oserr != OS_EOK) {
            ERROR("NVMe %u: the Abort of CID 0x%x failed: %u", controller->Device->Base.Id, commandId, oserr);
            return __ScanNeedsReset;
        }
        NOTICE("NVMe %u: the Abort of CID 0x%x is done, the command was %s", controller->Device->Base.Id,
            commandId, outcome == NvmeAbortDone ? "aborted" : "not aborted");
        return __ScanDone;
    }
    return __ScanDone;
}

// The number of bytes of a log page the worker reads for an event: the
// first entry of the Error Information log, the SMART / Health Information
// log, the whole Changed Namespace List, and 512 bytes of any other page.
static uint32_t
__LogLength(
    _In_ uint32_t logId)
{
    switch (logId) {
        case NVME_LOG_ERROR_INFORMATION:  return sizeof(NvmeErrorLogEntry_t);
        case NVME_LOG_HEALTH_INFORMATION: return sizeof(NvmeHealthLog_t);
        case NVME_LOG_CHANGED_NAMESPACES: return NVME_CHANGED_NAMESPACE_LIST_LENGTH * sizeof(uint32_t);
        default:                          return 512;
    }
}

// A Namespace Attribute Changed notice: the Changed Namespace List is in the
// Identify buffer. Every namespace is scanned again, as the scan compares
// them all. The list only goes into the log.
static oserr_t
__HandleNamespaceChange(
    _In_ NvmeController_t* controller)
{
    const uint32_t* changed = DMABufferData(controller->IdentifyMemory);
    uint32_t        count = 0;
    oserr_t         oserr;

    if (changed[0] == NVME_CHANGED_NAMESPACE_OVERFLOW) {
        NOTICE("NVMe %u: more than %u namespaces changed, scanning them all", controller->Device->Base.Id,
            NVME_CHANGED_NAMESPACE_LIST_LENGTH);
    } else {
        while (count < NVME_CHANGED_NAMESPACE_LIST_LENGTH && changed[count] != 0) {
            count++;
        }
        NOTICE("NVMe %u: %u namespace(s) changed, the first is %u, scanning them all", controller->Device->Base.Id,
            count, count != 0 ? changed[0] : 0);
    }

    oserr = NvmeNamespaceScan(controller);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: the namespace scan after the change failed: %u", controller->Device->Base.Id, oserr);
        return oserr;
    }
    NvmeNamespaceRegisterAll(controller);
    return OS_EOK;
}

// Logs an error or health event from its log page in the Identify buffer, or
// any other event from its DW0 alone.
static void
__LogEvent(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          type,
    _In_ uint32_t          info,
    _In_ uint32_t          logId)
{
    const void* page = DMABufferData(controller->IdentifyMemory);

    if (type == NVME_ASYNC_EVENT_TYPE_ERROR && logId == NVME_LOG_ERROR_INFORMATION) {
        const NvmeErrorLogEntry_t* entry = page;

        WARNING("NVMe %u: error event 0x%x: error count %llu, queue %u, CID 0x%x, status 0x%x, LBA %llu, "
            "namespace %u", controller->Device->Base.Id, info, (unsigned long long)entry->ErrorCount,
            entry->SubmissionQueueId, entry->CommandId, entry->Status, (unsigned long long)entry->Lba,
            entry->NamespaceId);
        return;
    }

    if (type == NVME_ASYNC_EVENT_TYPE_HEALTH && logId == NVME_LOG_HEALTH_INFORMATION) {
        const NvmeHealthLog_t* health = page;

        WARNING("NVMe %u: health event 0x%x: critical warning 0x%x, temperature %u K, spare %u%% (threshold %u%%), "
            "%u%% used", controller->Device->Base.Id, info, health->CriticalWarning, health->Temperature,
            health->AvailableSpare, health->SpareThreshold, health->PercentageUsed);
        return;
    }
    NOTICE("NVMe %u: asynchronous event type %u, information 0x%x, log page 0x%x", controller->Device->Base.Id,
        type, info, logId);
}

// Handles the event the Asynchronous Event Request reported, then sends the
// request again. Every event names a log page, and reading it lets the
// controller report events of that type again.
static enum __ScanResult
__HandleEvent(
    _In_ NvmeController_t* controller)
{
    uint32_t result = controller->AsyncEvent.Result;
    uint32_t type = NVME_ASYNC_EVENT_TYPE(result);
    uint32_t info = NVME_ASYNC_EVENT_INFO(result);
    uint32_t logId = NVME_ASYNC_EVENT_LOG(result);
    uint32_t namespaceId = logId == NVME_LOG_HEALTH_INFORMATION ? 0xFFFFFFFFU : 0;
    oserr_t  oserr;

    controller->AsyncEvent.State = NvmeAsyncEventIdle;

    oserr = NvmeAdminReadLog(controller, logId, namespaceId, __LogLength(logId));
    if (oserr == OS_ECANCELLED) {
        return __ScanDone;
    } else if (oserr == OS_ETIMEOUT) {
        ERROR("NVMe %u: reading log page 0x%x timed out", controller->Device->Base.Id, logId);
        return __ScanNeedsReset;
    }

    if (oserr != OS_EOK) {
        ERROR("NVMe %u: reading log page 0x%x for event type %u, information 0x%x failed: %u",
            controller->Device->Base.Id, logId, type, info, oserr);
    } else if (type == NVME_ASYNC_EVENT_TYPE_NOTICE && info == NVME_ASYNC_EVENT_NAMESPACE_CHANGED &&
               logId == NVME_LOG_CHANGED_NAMESPACES) {
        oserr = __HandleNamespaceChange(controller);
        if (oserr == OS_ETIMEOUT) {
            return __ScanNeedsReset;
        }
    } else {
        __LogEvent(controller, type, info, logId);
    }

    // A reset sends its own request, and a removal needs none.
    if (controller->State != NvmeControllerReady) {
        return __ScanDone;
    }

    oserr = NvmeAdminRequestEvent(controller);
    if (oserr != OS_EOK) {
        ERROR("NVMe %u: sending the Asynchronous Event Request again failed: %u", controller->Device->Base.Id,
            oserr);
    }
    return __ScanDone;
}

// Waits for work: once a second while commands are in flight, and without a
// timer while there are none. The first command in flight, a reported
// asynchronous event and the removal notify the condition.
static void
__WaitForWork(
    _In_ NvmeController_t* controller)
{
    struct timespec deadline;

    if (NvmeRequestCommandsInFlight(controller) == 0) {
        if (controller->AsyncEvent.State != NvmeAsyncEventReported) {
            usched_cnd_wait(&controller->WorkerCondition, controller->Lock);
        }
        return;
    }

    if (usched_deadline_after_us(NVME_SCAN_INTERVAL_US, &deadline) != 0) {
        // A wait with no end could miss a late command, so the worker skips
        // the wait and scans at once.
        WARNING_ONCE(nvme_worker_clock, "NVMe %u: reading the monotonic clock for the worker wait failed: %i",
            controller->Device->Base.Id, errno);
        return;
    }

    // Both the timeout and a notification end the wait. Either way the
    // deadlines are checked next.
    (void)usched_cnd_timedwait(&controller->WorkerCondition, controller->Lock, &deadline);
}

void
NvmeWorkerRun(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    while (controller->State == NvmeControllerReady) {
        enum __ScanResult result = __ScanDone;

        if (controller->AsyncEvent.State == NvmeAsyncEventReported) {
            result = __HandleEvent(controller);
        } else {
            __WaitForWork(controller);
            if (controller->State != NvmeControllerReady) {
                break;
            }
            if (NvmeRequestCommandsInFlight(controller) != 0) {
                result = __Scan(controller);
            }
        }

        if (result != __ScanNeedsReset || controller->State != NvmeControllerReady) {
            continue;
        }
        
        status = NvmeWorkerReset(controller);
        if (status != OS_EOK) {
            TRACE("NVMe %u: the reset ended with %u", controller->Device->Base.Id, status);
        }
    }
}

static void
__WorkerJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    NvmeController_t* controller = argument;
    oserr_t           status;
    _CRT_UNUSED(cancellationToken);

    usched_mtx_lock(controller->Lock);
    status = NvmeWorkerBringUp(controller);
    if (status == OS_EOK) {
        NvmeWorkerRun(controller);
    } else {
        TRACE("NVMe %u: the worker ended with %u", controller->Device->Base.Id, status);
    }
    usched_mtx_unlock(controller->Lock);
}

oserr_t
NvmeWorkerStart(
    _In_ NvmeController_t* controller)
{
    controller->WorkerJob = usched_job_queue(__WorkerJob, controller);
    if (controller->WorkerJob == UUID_INVALID) {
        ERROR("NVMe %u: queueing the worker job failed", controller->Device->Base.Id);
        return OS_EOOM;
    }
    return OS_EOK;
}

oserr_t
NvmeWorkerStop(
    _In_ NvmeController_t* controller)
{
    uuid_t job = controller->WorkerJob;
    int    exitCode;
    int    result;

    if (job == UUID_INVALID) {
        return OS_EOK;
    }

    // An unresponsive controller keeps that state, so the teardown never
    // frees its memory. Every other state ends here.
    if (controller->State != NvmeControllerUnresponsive) {
        controller->State = NvmeControllerRemoving;
    }
    usched_cnd_notify_all(&controller->WorkerCondition);

    // The worker needs the lock to see the change and end.
    usched_mtx_unlock(controller->Lock);
    result = usched_job_join(job, &exitCode);
    usched_mtx_lock(controller->Lock);
    if (result != 0) {
        ERROR("NVMe %u: waiting for the worker job to end failed: %i", controller->Device->Base.Id, errno);
        return OS_EUNKNOWN;
    }
    controller->WorkerJob = UUID_INVALID;
    return OS_EOK;
}
