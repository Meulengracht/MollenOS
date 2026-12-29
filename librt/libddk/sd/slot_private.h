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
 * SD slot, private header. Internal to the three slot files:
 * - slot.c: the state machine. The states and what moves the slot between
 *   them, every handler of an outside input, the shared helpers declared
 *   below, and the entry points of slot.h.
 * - slot_leaving.c: the steps of Leaving. Stopping the running work, taking
 *   the disk off the disk list, the unregister with filed and its retry,
 *   and destroying or keeping the adapter.
 * - slot_recovery.c: the recovery ladder and the setup limits that a failed
 *   setup leaves for the next one.
 * slot.h is the public interface. Nothing outside these three files may
 * include this header.
 *
 * Threading: everything declared here runs on the controller worker.
 */

#ifndef __SD_SLOT_PRIVATE_H__
#define __SD_SLOT_PRIVATE_H__

#include <ddk/sd/disks.h>
#include <ddk/sd/slot.h>

enum SDSlotState {
    SDSlotStateNew,
    SDSlotStateEmpty,
    SDSlotStateSettingUp,
    SDSlotStateReady,
    SDSlotStateChecking,
    SDSlotStateReinitialising,
    SDSlotStateLeaving,
    SDSlotStateFailed,
    SDSlotStateStopped,
    SDSlotStateCount
};

// Why the slot leaves, which decides the state after Leaving. Ordered by
// weight: a reason that comes up during Leaving replaces the current one
// only when it is heavier.
enum SDSlotLeaveReason {
    // The card is gone. Empty, probing again.
    SDSlotLeaveRemoved,
    // Another card answered. Empty, probing at once.
    SDSlotLeaveReplaced,
    // The card failed. Empty, the card stays unused until it is replaced.
    SDSlotLeaveDiskFailed,
    // Card setup failed in the host. Failed, with a reset later unless the
    // last reset has not been followed by a ready card (see
    // SDSlotHostCondition).
    SDSlotLeaveSetupHostFailed,
    // The host failed. Failed, with the same rule for the reset.
    SDSlotLeaveHostFailed,
    // SDSlotStop. Stopped.
    SDSlotLeaveStop
};

// Where Leaving stands. SDSlotContinueLeaving runs the steps in this order,
// and each step waits for something that calls SDSlotContinueLeaving again.
enum SDSlotLeavingStep {
    // __Leave is stopping the running work. Stopping can end card setup at
    // once, and its done callback must not finish Leaving before the disk
    // has been stopped too, so every step waits until __Leave moves on.
    SDSlotLeavingStopWork,
    // Card setup and the slot's CMD13 end through their completions.
    SDSlotLeavingCardWork,
    // filed must answer the register request, if one is on its way, and then
    // the unregister request (see SDStorageGetRegistration).
    SDSlotLeavingUnregister,
    // An unregister failed. The timer sends it again.
    SDSlotLeavingUnregisterRetry,
    // The adapter must hand back its memory. The timer tries
    // SDStorageDestroy again.
    SDSlotLeavingDestroy
};

// Card work that is with the host. Kept apart from State: a setup or CMD13
// that Leaving stops is still with the host after the state has moved on,
// and Leaving must wait for its end.
enum SDSlotCardWork {
    SDSlotCardWorkNone,
    // Card setup has started and its done callback has not run yet.
    SDSlotCardWorkSetup,
    // The slot's CMD13 has been submitted and its completion has not run yet.
    SDSlotCardWorkStatusCheck
};

// Why the slot sends CMD13 in Checking.
enum SDSlotCheckReason {
    // The disk was idle for __IDLE_CHECK_US (slot.c) on a slot without a
    // detect line. A card that answers well is ready again at once.
    SDSlotCheckReasonIdle,
    // A chunk failed. The card is set up again even when it answers well.
    SDSlotCheckReasonFailedChunk
};

// How the Empty state looks for the next card.
enum SDSlotEmptyMode {
    // Probe at once: after start, an insertion event, a replaced card or a
    // host reset.
    SDSlotEmptyProbeNow,
    // Probe on the schedule: ten tries 1 s apart, then every 3 s.
    SDSlotEmptyProbeOnSchedule,
    // The card in the slot failed before it had a disk, so its identity is
    // not known. It stays unused until it is removed. With a detect line the
    // slot waits for the removal event. Without one it probes quietly every
    // 10 s, and any card that becomes ready ends the wait.
    SDSlotEmptyCardUnused,
    // As SDSlotEmptyCardUnused, for a card that failed as a disk. FailedCard
    // holds its identity, and a quiet probe that finds the same card again
    // keeps waiting.
    SDSlotEmptyKnownCardUnused
};

// Whether the host works, and whether a failure still gets a host reset. A
// reset that works leads to a new probe, and a host that fails again before
// a card is ready would otherwise be reset and fail once a second, for ever.
// So only one reset is tried until a card becomes ready again.
enum SDSlotHostCondition {
    // The host works. A failure is reported and gets one reset later. The
    // value of a new slot, set again whenever setup finds a ready card.
    SDSlotHostWorking,
    // The host failed and the module has been told. One reset follows.
    SDSlotHostFailed,
    // A reset has worked, and no card has been ready since.
    SDSlotHostWorkingAfterReset,
    // The host failed again after its reset, before any card was ready, or
    // the slot could not start (__StartFailed). The module has been told,
    // and the slot stays Failed until SDSlotStop.
    SDSlotHostFailedAfterReset
};

/**
 * @brief State of one slot. The fields under "Fixed" are set by SDSlotCreate
 * and never change.
 */
struct SDSlot {
    // Fixed after SDSlotCreate.
    SDHost_t*                  Host;
    uuid_t                     LogId;
    uuid_t                     DriverId;
    const SDSlotCallbacks_t*   Callbacks;
    void*                      Context;

    // Everything below is used on the worker only. SDSlotDestroy reads State
    // and KeptDisks from another job, which slot.h allows only after the
    // Stopped callback or before SDSlotStart, when the worker no longer or
    // not yet writes them.
    enum SDSlotState           State;
    enum SDSlotLeaveReason     LeaveReason;
    // Only valid while State is Leaving.
    enum SDSlotLeavingStep     LeavingStep;
    // The slot has a working card detect line and gets card events.
    bool                       HasDetectLine;
    SDCard_t                   Card;
    enum SDSlotCardWork        CardWork;
    // Options of the running setup. The MMC setup that follows an SD setup
    // without an SD card uses the same ones.
    SDCardSetupOptions_t       SetupOptions;
    enum SDSlotHostCondition   HostCondition;

    // Detection.
    // The detect line reports a card. Only used with a detect line.
    bool                       CardPresent;
    // How Empty looks for the next card. Set on the way into Empty and by
    // card events.
    enum SDSlotEmptyMode       EmptyMode;
    // The card that failed, while EmptyMode is SDSlotEmptyKnownCardUnused.
    SDCardIdentity_t           FailedCard;
    // Probes since start, removal or replacement, at most
    // __FAST_PROBE_COUNT (slot.c).
    uint32_t                   ProbeCount;
    // Card setups in a row that failed in a card command. A failure that
    // lowered a setup limit is not counted and leaves the count as it was
    // (__SETUP_FAILURE_LIMIT in slot.c).
    uint32_t                   SetupFailures;

    // The disk.
    SDStorage_t*               Disk;
    uuid_t                     StorageId;
    // The card the disk was created for, and its media generation.
    SDCardIdentity_t           DiskCard;
    uint32_t                   DiskGeneration;
    // The disk's place on the disk list. SDDisksIsListed says whether it is
    // on the list.
    SDDiskEntry_t              DiskEntry;
    uint32_t                   UnregisterAttempts;
    uint32_t                   DestroyWaitedUs;
    // Adapters that keep memory the controller may still use. They are
    // never freed, and the slot cannot be destroyed while there are any.
    uint32_t                   KeptDisks;

    // The slot's own CMD13.
    SDRequest_t                Check;
    // Only valid while State is Checking.
    enum SDSlotCheckReason     CheckReason;

    // Recovery.
    // Error of the chunk that failed, read by FailureWork.
    oserr_t                    ChunkFailure;
    // Recoveries since the recovery window started.
    uint32_t                   RecoveryCount;
    // Limits for the next card setup (SDCardSetupOptions_t). They belong to
    // the card in the slot, see "Setup limits" in slot_recovery.c.
    // Highest data clock for card setup, zero for the default. Lowered by
    // the ladder and kept for the life of the disk.
    uint32_t                   DataClockLimitHz;
    // Fewer data lines after a setup that failed in the bus width part: one
    // line for an SD card, four and then one for an MMC device.
    enum SDCardWidthLimit      WidthLimit;
    // SD_HOST_TIMING_* bits of the timings the next setup must not use. Set
    // for the timing whose part of setup failed, and for the timing a card
    // ran at when the ladder slowed it down.
    uint32_t                   BlockedTimings;
    // Data clock and timing the card ran at when it last became ready.
    uint32_t                   DataClockHz;
    enum SDBusTiming           DataTiming;

    // Work items.
    SDWork_t                   Timer;
    SDWork_t                   StartWork;
    SDWork_t                   StopWork;
    SDWork_t                   FailureWork;
    SDWork_t                   RecoveryWindowWork;
};

/**
 * @brief Remove a work item that may be scheduled. OS_ENOENT from the host
 * means it was not scheduled, which is fine. Any other error is logged.
 * Defined in slot.c.
 *
 * @param slot The slot.
 * @param work One of the slot's work items.
 */
__EXTERN void
SDSlotCancelWork(
    _In_ SDSlot_t* slot,
    _In_ SDWork_t* work);

/**
 * @brief Schedule a work item. A failure is logged here, and the caller
 * decides what the missed step means. Defined in slot.c.
 *
 * @param slot The slot.
 * @param work One of the slot's work items.
 * @param delayUs Delay in microseconds before the work item runs.
 * @param name What the work item is for, for the log line of a failure.
 * @return OS_EOK, or the host's error.
 */
__EXTERN oserr_t
SDSlotScheduleWork(
    _In_ SDSlot_t*   slot,
    _In_ SDWork_t*   work,
    _In_ uint32_t    delayUs,
    _In_ const char* name);

/**
 * @brief Start the state's timer again, so it runs delayUs from now. The
 * timer belongs to the current state (see the top of slot.c). Defined in
 * slot.c.
 *
 * @param slot The slot.
 * @param delayUs Delay in microseconds.
 * @param name What the timer is for, for the log line of a failure.
 * @return OS_EOK, or the host's error (logged).
 */
__EXTERN oserr_t
SDSlotStartTimer(
    _In_ SDSlot_t*   slot,
    _In_ uint32_t    delayUs,
    _In_ const char* name);

/**
 * @brief Log an input that the current state does not expect. Every handler
 * of an outside input ends its switch on the state with this call. Defined
 * in slot.c.
 *
 * @param slot The slot.
 * @param input Name of the input, for the log.
 */
__EXTERN void
SDSlotIgnoreInput(
    _In_ const SDSlot_t* slot,
    _In_ const char*     input);

/**
 * @brief Leaving to the state that LeaveReason leads to: Empty, Failed or
 * Stopped. Defined in slot.c. Called by SDSlotContinueLeaving when the last
 * step of Leaving is done. It may end in the Stopped callback, so the caller
 * must not touch the slot afterwards.
 *
 * @param slot The slot. State is Leaving.
 */
__EXTERN void
SDSlotFinishLeaving(
    _In_ SDSlot_t* slot);

/**
 * @brief Stop everything that runs, on the way into Leaving. Card setup is
 * cancelled and the slot's CMD13 is stopped. Both end later through their
 * completions. The disk is taken off the disk list, and the adapter fails
 * its queue and stops its running chunk. Defined in slot_leaving.c. Called
 * once by __Leave, while LeavingStep is SDSlotLeavingStopWork.
 *
 * @param slot The slot. LeaveReason is set.
 */
__EXTERN void
SDSlotStopRunningWork(
    _In_ SDSlot_t* slot);

/**
 * @brief Go on with Leaving where it stopped. Runs the steps of
 * SDSlotLeavingStep in order until one waits, and calls SDSlotFinishLeaving
 * after the last one. Called after every completion, answer and timer that
 * Leaving waits for. Does nothing when State is not Leaving. Defined in
 * slot_leaving.c. The caller must not touch the slot afterwards, because
 * SDSlotFinishLeaving may end in the Stopped callback.
 *
 * @param slot The slot.
 */
__EXTERN void
SDSlotContinueLeaving(
    _In_ SDSlot_t* slot);

/**
 * @brief The state's timer while Leaving: the unregister retry or the next
 * destroy attempt, told apart by LeavingStep. Defined in slot_leaving.c.
 *
 * @param slot The slot. State is Leaving.
 */
__EXTERN void
SDSlotOnLeavingTimer(
    _In_ SDSlot_t* slot);

/**
 * @brief Turn off the feature whose part of setup failed, for the next
 * attempt. The bus state was not known after the failure, so the next
 * attempt avoids the switch that may have caused it. The caller does not
 * count a failure that lowered a limit toward the limit of three failed
 * setups in a row. Defined in slot_recovery.c.
 *
 * @param slot The slot. Card holds the card whose setup failed.
 * @param result The result of the failed setup. Only
 *               SDCardSetupBusWidthFailed, SDCardSetupTimingFailed and
 *               SDCardSetupSignalFailed change a limit. After
 *               SDCardSetupTimingFailed the timing that failed
 *               (SDCardSetupFailedTiming) is blocked. After
 *               SDCardSetupSignalFailed every SD UHS timing is blocked.
 * @return true when a limit was lowered: the width limit went down a step,
 *         or a timing that is now blocked was not blocked before. false
 *         when nothing changed: the width limit was already at one line,
 *         the timings were already blocked, or result is none of the three
 *         results above.
 */
__EXTERN bool
SDSlotLimitAfterSetupFailure(
    _In_ SDSlot_t*              slot,
    _In_ enum SDCardSetupResult result);

/**
 * @brief Count one more recovery on the ladder, and slow the bus down on the
 * second within the window: block the timing the card ran at, or lower the
 * data clock limit of a card at default timing or at SD UHS SDR12. A window
 * that cannot be scheduled is logged, and the count then lasts until the
 * disk goes away, which only fails the disk sooner. Defined in slot_recovery.c.
 *
 * @param slot The slot. It has a disk.
 * @return true when the card is set up again. false on the third recovery
 *         within the window, when the disk must fail.
 */
__EXTERN bool
SDSlotClimbLadder(
    _In_ SDSlot_t* slot);

#endif //!__SD_SLOT_PRIVATE_H__
