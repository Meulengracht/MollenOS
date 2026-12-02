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
 * SD slot: the steps of Leaving. See slot_private.h for how the slot files
 * fit together, and the top of slot.c for the states.
 *
 * Leaving runs the steps of SDSlotLeavingStep in order. On the way in,
 * __Leave (slot.c) calls SDSlotStopRunningWork once: it cancels card setup,
 * stops the slot's CMD13, takes the disk off the disk list (__UnlistDisk)
 * and aborts the adapter, which fails its queue and stops its running chunk.
 * Then SDSlotContinueLeaving goes through the rest. Card setup and the CMD13
 * must end. filed must answer the register request, if one is on its way,
 * and then the unregister request (the adapter knows where the disk stands,
 * SDStorageGetRegistration). Then the adapter is destroyed, or kept for good
 * when it still holds memory the controller may use (__KeepDisk). Each
 * completion, answer and timer on the way calls SDSlotContinueLeaving again,
 * which goes on with the step it stopped at. After the last step,
 * SDSlotFinishLeaving (slot.c) moves the slot to Empty, Failed or Stopped. A
 * new disk is registered only after Leaving has finished, so filed always
 * gets the unregister of the old disk first.
 *
 * Threading: everything here runs on the controller worker.
 */

#include <ddk/utils.h>
#include "slot_private.h"

// While the adapter still hands back memory, for example during a cleanup
// retry, SDStorageDestroy is tried again every 10 ms, for at most
// SD_SLOT_DESTROY_WAIT_US (slot.h).
#define __DESTROY_RETRY_US 10000U

// What a step of Leaving reports to SDSlotContinueLeaving.
enum __LeavingProgress {
    // The step waits for a completion, an answer or the timer, which call
    // SDSlotContinueLeaving again.
    __LeavingWaits,
    // The step has moved LeavingStep on. The next step runs now.
    __LeavingNext,
    // The last step is done. Leaving finishes.
    __LeavingDone
};

// The error that the adapter fails its queued and running requests with.
static oserr_t
__LeaveCause(
    _In_ enum SDSlotLeaveReason reason)
{
    switch (reason) {
        case SDSlotLeaveRemoved:
        case SDSlotLeaveReplaced:
            return OS_ENOENT;
        case SDSlotLeaveStop:
            return OS_ECANCELLED;
        default:
            return OS_EDEVFAULT;
    }
}

// Takes the disk off the disk list. After this, no handler calls the
// adapter.
static void
__UnlistDisk(
    _In_ SDSlot_t* slot)
{
    if (!SDDisksIsListed(&slot->DiskEntry)) {
        return;
    }
    SDDisksRemove(&slot->DiskEntry);
}

void
SDSlotStopRunningWork(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    SDSlotCancelWork(slot, &slot->FailureWork);
    SDSlotCancelWork(slot, &slot->RecoveryWindowWork);
    switch (slot->CardWork) {
        case SDSlotCardWorkSetup:
            oserr = SDCardSetupCancel(&slot->Card);
            if (oserr != OS_EOK && oserr != OS_ENOENT) {
                ERROR("SD slot %u: cancelling card setup failed: %u", slot->LogId, oserr);
            }
            break;
        case SDSlotCardWorkStatusCheck:
            oserr = slot->Host->Operations->Stop(slot->Host, &slot->Check);
            if (oserr != OS_EOK && oserr != OS_ENOENT) {
                ERROR("SD slot %u: stopping CMD13 failed: %u", slot->LogId, oserr);
            }
            break;
        default:
            break;
    }
    if (slot->Disk != NULL) {
        __UnlistDisk(slot);
        SDStorageAbort(slot->Disk, __LeaveCause(slot->LeaveReason));
    }
}

static void
__OnUnregistered(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      result,
    _In_ void*        context);

// Sending or answering an unregister failed. Try again later, at most
// SD_SLOT_UNREGISTER_ATTEMPTS times in all. When the attempts are used up,
// or the retry timer cannot start, the slot goes on without filed's answer.
static enum __LeavingProgress
__UnregisterFailed(
    _In_ SDSlot_t* slot)
{
    slot->UnregisterAttempts++;
    if (slot->UnregisterAttempts >= SD_SLOT_UNREGISTER_ATTEMPTS) {
        ERROR("SD slot %u: filed may still list storage device %u after %u unregister attempts, going on",
              slot->LogId, slot->StorageId, slot->UnregisterAttempts);
    } else if (SDSlotStartTimer(slot, SD_SLOT_UNREGISTER_RETRY_US, "unregister retry") == OS_EOK) {
        slot->LeavingStep = SDSlotLeavingUnregisterRetry;
        return __LeavingWaits;
    }
    slot->LeavingStep = SDSlotLeavingDestroy;
    return __LeavingNext;
}

// The reason filed gets for the disk. A card that is gone, was replaced or
// failed, and a host that failed, leave no disk to flush. SDSlotStop leaves
// the card in the slot.
static enum sys_storage_unregister_reason
__UnregisterReason(
    _In_ enum SDSlotLeaveReason reason)
{
    switch (reason) {
        case SDSlotLeaveStop:
            return SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING;
        default:
            return SYS_STORAGE_UNREGISTER_REASON_DISK_GONE;
    }
}

static enum __LeavingProgress
__SendUnregister(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    oserr = SDStorageUnregister(slot->Disk, __UnregisterReason(slot->LeaveReason), __OnUnregistered, slot);
    if (oserr == OS_EOK) {
        return __LeavingWaits;
    }
    ERROR("SD slot %u: sending unregister for storage device %u failed: %u", slot->LogId, slot->StorageId, oserr);
    return __UnregisterFailed(slot);
}

// filed's answer to unregister. OS_EOK and OS_ENOENT leave the disk
// unregistered (SDStorageGetRegistration). Any other answer leaves it
// registered, and the unregister is sent again.
static void
__OnUnregistered(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      result,
    _In_ void*        context)
{
    SDSlot_t* slot = context;

    (void)result;
    switch (slot->State) {
        case SDSlotStateLeaving:
            if (SDStorageGetRegistration(adapter) == SDStorageRegistered &&
                __UnregisterFailed(slot) == __LeavingWaits) {
                return;
            }
            SDSlotContinueLeaving(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "unregister answer");
            return;
    }
}

// Leaving step: filed no longer lists the disk. Sends the unregister when
// filed may list it. Waits while a register or unregister answer is on its
// way.
static enum __LeavingProgress
__UnregisterDisk(
    _In_ SDSlot_t* slot)
{
    if (slot->Disk == NULL) {
        slot->LeavingStep = SDSlotLeavingDestroy;
        return __LeavingNext;
    }
    switch (SDStorageGetRegistration(slot->Disk)) {
        case SDStorageNotRegistered:
            slot->LeavingStep = SDSlotLeavingDestroy;
            return __LeavingNext;
        case SDStorageRegistered:
            return __SendUnregister(slot);
        default:
            return __LeavingWaits;
    }
}

// The adapter keeps memory that the controller may still use, or it did not
// hand its memory back within SD_SLOT_DESTROY_WAIT_US. It is never freed.
static void
__KeepDisk(
    _In_ SDSlot_t* slot)
{
    ERROR("SD slot %u: storage device %u keeps memory the controller may still use, it is never freed",
          slot->LogId, slot->StorageId);
    slot->KeptDisks++;
    slot->Disk = NULL;
}

// Leaving step: the adapter is destroyed, or kept for good. While it still
// hands back memory, the timer tries again. A retry timer that cannot start
// keeps the adapter, so Leaving still ends.
static enum __LeavingProgress
__DestroyDisk(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    if (slot->Disk == NULL) {
        return __LeavingDone;
    }
    oserr = SDStorageDestroy(slot->Disk);
    if (oserr == OS_EOK) {
        TRACE("SD slot %u: storage device %u destroyed", slot->LogId, slot->StorageId);
        slot->Disk = NULL;
        return __LeavingDone;
    }
    if (oserr != OS_EBUSY) {
        ERROR("SD slot %u: destroying storage device %u failed: %u", slot->LogId, slot->StorageId, oserr);
    }
    if (SDStorageMemoryInUse(slot->Disk) || slot->DestroyWaitedUs >= SD_SLOT_DESTROY_WAIT_US ||
        SDSlotStartTimer(slot, __DESTROY_RETRY_US, "destroy retry") != OS_EOK) {
        __KeepDisk(slot);
        return __LeavingDone;
    }
    slot->DestroyWaitedUs += __DESTROY_RETRY_US;
    return __LeavingWaits;
}

// Runs the current step of Leaving.
static enum __LeavingProgress
__RunLeavingStep(
    _In_ SDSlot_t* slot)
{
    switch (slot->LeavingStep) {
        case SDSlotLeavingCardWork:
            if (slot->CardWork != SDSlotCardWorkNone) {
                return __LeavingWaits;
            }
            slot->LeavingStep = SDSlotLeavingUnregister;
            return __LeavingNext;
        case SDSlotLeavingUnregister:
            return __UnregisterDisk(slot);
        case SDSlotLeavingDestroy:
            return __DestroyDisk(slot);
        default:
            // SDSlotLeavingStopWork: __Leave goes on when the work is stopped.
            // SDSlotLeavingUnregisterRetry: the timer goes on.
            return __LeavingWaits;
    }
}

void
SDSlotContinueLeaving(
    _In_ SDSlot_t* slot)
{
    enum __LeavingProgress progress;

    if (slot->State != SDSlotStateLeaving) {
        return;
    }
    do {
        progress = __RunLeavingStep(slot);
    } while (progress == __LeavingNext);
    if (progress == __LeavingDone) {
        SDSlotFinishLeaving(slot);
    }
}

void
SDSlotOnLeavingTimer(
    _In_ SDSlot_t* slot)
{
    switch (slot->LeavingStep) {
        case SDSlotLeavingUnregisterRetry:
            slot->LeavingStep = SDSlotLeavingUnregister;
            SDSlotContinueLeaving(slot);
            return;
        case SDSlotLeavingDestroy:
            SDSlotContinueLeaving(slot);
            return;
        default:
            WARNING("SD slot %u: timer in leaving step %u ignored", slot->LogId, (unsigned int)slot->LeavingStep);
            return;
    }
}
