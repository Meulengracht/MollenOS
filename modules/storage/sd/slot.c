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
 * SD slot. See slot.h for the interface.
 *
 * States:
 *
 *   New             Created. SDSlotStart has not run yet.
 *   Empty           No card in use. Empty has three modes (__EmptyMode):
 *                   probe now, probe on the schedule (card setup every 1 s
 *                   for ten tries, then every 3 s), or leave the failed card
 *                   unused. With a card detect line the slot probes only
 *                   while the line reports a card, and an unused card waits
 *                   for its removal event. Without one, an unused card gets
 *                   a quiet probe every 10 s that compares its CID.
 *   SettingUp       Card setup runs for a card that has no disk yet.
 *   Ready           The card is a disk, and requests run.
 *   Checking        The disk waits while the slot asks the card for its
 *                   status (CMD13).
 *   Reinitialising  The disk waits while card setup runs again, to bring
 *                   the same card back after errors.
 *   Leaving         Everything stops, and the disk goes away.
 *   Failed          The host cannot be trusted. One reset is tried later.
 *                   Card setup that fails in the host (a SetBus call or
 *                   another host operation, not a card command) is a host
 *                   failure too. If the host fails again after a reset that
 *                   worked, before any card has become ready, the slot stays
 *                   Failed and does not reset again (__HostCondition). Only
 *                   SDSlotStop ends that, and the module may then create a
 *                   new slot.
 *   Stopped         SDSlotStop has finished. Nothing runs any more.
 *
 * What moves the slot, and the function that does it:
 *
 *   From             What happens                              To
 *   New              start (__StartSlot)                       Empty
 *   New              the host event handler cannot be set      Failed, no
 *                    (__StartFailed)                           reset
 *   New              SDSlotStop (__OnStop)                     Stopped
 *   Empty            probe timer or insertion (__Probe)        SettingUp
 *   SettingUp        card setup cannot start (__Probe)         Empty
 *   SettingUp        a card is ready (__StartDisk)             Ready
 *   SettingUp        creating the disk fails (__StartDisk)     Empty, the
 *                                                              card unused
 *   SettingUp        the failed card is still in a slot        Empty, the
 *                    without a detect line (__OnCardFound)     card unused
 *   SettingUp        no SD card and no MMC device (__OnNoCard) Empty
 *   SettingUp        a card command failed, or setup was       Empty
 *                    cancelled (__OnSetupFailed)
 *   Ready            1 s idle, no detect line (__CheckIdle)    Checking
 *   Ready            a chunk failed (__CheckFailedChunk)       Checking
 *   Ready            a chunk failed with OS_ENOENT, the host   Leaving
 *                    reports the card gone (__CheckFailedChunk)
 *   Ready            filed refuses the disk (__OnRegistered),  Leaving
 *                    the disk list refuses it, or the
 *                    register request cannot be sent
 *                    (__StartDisk)
 *   Checking         idle check, card ready (__BackToReady)    Ready
 *   Checking         after a failure, a wrong answer, or a     Reinitialising
 *                    CMD13 the host refused for another
 *                    reason than OS_ENOENT or OS_EDEVFAULT
 *                    (__Recover)
 *   Checking         no answer, and no detect line or the      Leaving
 *                    line reports no card (__OnCardSilent)
 *   Checking         no answer, but the detect line reports    Reinitialising
 *                    a card (__OnCardSilent)
 *   Checking         CMD13 ends or is refused with OS_ENOENT   Leaving
 *                    (__OnCardStatus, __OnStatusRefused)
 *   Reinitialising   the same card (__ContinueSameCard)        Ready
 *   Reinitialising   another card or no card (__OnReinitDone)  Leaving
 *   Reinitialising   a card command failed: next recovery      Reinitialising
 *                    (__Recover)
 *   Checking,        third recovery within 60 s, or card       Leaving
 *   Reinitialising   setup cannot start (__Recover)
 *   SettingUp,       setup failed in the host (__Leave)        Leaving
 *   Reinitialising
 *   Ready, Checking, removal event (__OnCardRemoved)           Leaving
 *   Reinitialising
 *   any but New,     host failed: its event, or a setup        Leaving
 *   Failed, Stopped  command or CMD13 without stop proof
 *                    (__Leave)
 *   any but New,     SDSlotStop (__OnStop)                     Leaving
 *   Stopped
 *   Leaving          finished, card removed or replaced        Empty
 *                    (__FinishLeaving)
 *   Leaving          finished, the disk failed                 Empty, the
 *                                                              card unused
 *   Leaving          finished, the host failed (__EnterFailed) Failed
 *   Leaving          finished, the host failed again after a   Failed, no
 *                    reset, no card ready since                reset
 *                    (__EnterFailed)
 *   Leaving          finished, SDSlotStop (__EnterStopped)     Stopped
 *   Failed           reset timer, Reset works (__TryReset)     Empty
 *
 * Recovery. When a chunk fails in a way that the sector layer's own retries
 * did not fix, the adapter keeps that request waiting, and the requests
 * behind it wait too (SDStorageCallbacks_t.ChunkFailed). The slot sends
 * CMD13. A card that answers is set up again, and its CID tells whether it
 * is the same card. The same card goes on as the same disk, with the same
 * storage device ID and media generation. The waiting read is sent once
 * more, a waiting write fails, and the queue goes on in arrival order.
 * Another card is a removal followed by an insertion: the old disk goes
 * away, its requests fail, and the new card gets a new disk. Each recovery
 * is one step on a ladder that counts recoveries within 60 seconds. The
 * first sets the card up with the same settings. The second sets a card that
 * ran at high speed up at default speed (25 MHz, default timing), and halves
 * the data clock of a card that already ran at default speed. The third fails
 * the disk. The card then stays unused until it is removed or replaced.
 *
 * Card setup. Every setup, a probe and a recovery alike, runs the SD setup of
 * sd_setup.h first. Only when it ends with SDCardSetupNoCard does the slot
 * run the MMC setup of mmc_setup.h on the same card structure, so an SD card
 * never sees an MMC command. The MMC setup continues on the device the SD
 * setup has just powered. It sends CMD0 and CMD1 without a second power
 * cycle. When the MMC setup finds nothing either, the slot is empty. The rest
 * of the slot treats both kinds alike. Where they differ (the card status
 * error bits, the identity, the clock of default timing and the width
 * ladder), the slot asks SDCard_t.Kind.
 *
 * Setup limits. Card setup of a new card that fails in the four-line part
 * (SDCardSetupBusWidthFailed) is tried again with one data line, and one that
 * fails in the high speed part (SDCardSetupHighSpeedFailed) with default
 * speed. An MMC device that failed on eight lines is tried again with at
 * most four, and one that failed on four with one. Such a failure still
 * counts toward the limit of three failed setups in a row. The limits, the
 * data clock limit of the ladder among them, belong to the card in the slot.
 * A new disk keeps the width and timing limits its setup needed. All limits
 * are cleared when the card leaves the slot, when the slot finds no card,
 * and when the card is left unused.
 *
 * Leaving runs the steps of __LeavingStep in order. On the way in, __Leave
 * calls __StopRunningWork once: it cancels card setup, stops the slot's
 * CMD13, takes the disk off the disk list (__UnlistDisk) and aborts the
 * adapter, which fails its queue and stops its running chunk. Then
 * __ContinueLeaving goes through the rest. Card setup and the CMD13 must
 * end. filed must answer the register request, if one is on its way, and
 * then the unregister request (the adapter knows where the disk stands,
 * SDStorageGetRegistration). Then the adapter is destroyed, or kept for good
 * when it still holds memory the controller may use (__KeepDisk). Each
 * completion, answer and timer on the way calls __ContinueLeaving again,
 * which goes on with the step it stopped at. A new disk is registered only
 * after Leaving has finished, so filed always gets the unregister of the old
 * disk first.
 *
 * The slot has one timer work item. It belongs to the current state, and
 * every state change cancels it: Empty uses it for probes, Ready for the
 * idle check, Failed for the reset, and Leaving for the unregister retry or
 * the next destroy attempt, which the Leaving step tells apart. A slot that
 * stays Failed for good has no timer.
 *
 * Every handler of an outside input (the timer and the other work items,
 * host events, the end of card setup, the CMD13 completion, the adapter's
 * callbacks and filed's answers) switches on the state and logs an input
 * that the state does not expect (__IgnoreInput).
 */

#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>
#include "disks.h"
#include "mmc_setup.h"
#include "sd_commands.h"
#include "sd_setup.h"
#include "slot.h"

// Empty slot probes without a detect line. After start, after a removal or
// after a card was replaced, the first ten tries start 1 s after the end of
// the try before, so a card put in during that time is found within a
// second. Then a try every 3 s. An empty probe runs the SD setup and then
// the MMC setup. The SD setup power cycles the card slot, which takes about
// 46 ms, and sends CMD0, CMD8 and CMD55. The MMC setup sets the bus once
// without a second power cycle and sends CMD0 and CMD1. CMD8, CMD55 and CMD1
// get no answer and end at the host's command timeout, at most 20 ms each.
// That is at most about 110 ms of waiting on the worker, under 4% of the time
// at the slower rate.
#define __FAST_PROBE_INTERVAL_US 1000000U
#define __FAST_PROBE_COUNT       10U
#define __SLOW_PROBE_INTERVAL_US 3000000U

// A failed card stays unused. A slot without a detect line cannot see it
// leave, so it sets the slot's card up every 10 s, quietly, and compares the
// CID. Another card, or none, ends the wait. 10 s keeps the cost of setting
// a failing card up again low and still finds a replacement quickly.
#define __REPLACED_CARD_PROBE_US 10000000U

// Card setup that fails this many times in a row leaves the card unused, as
// a failed disk does. Three tries survive a card that was put in slowly.
#define __SETUP_FAILURE_LIMIT 3U

// Without a detect line, a card that is Ready and idle for 1 s gets a CMD13.
// No answer means it was removed, so a removal is noticed within about 1 s.
#define __IDLE_CHECK_US 1000000U

// Recovery ladder. Recoveries are counted from the first one for 60 s. The
// second within that time slows the bus down, because errors that come back
// that fast point at the bus and not at one bad transfer: a card at high
// speed goes to default speed, a card at default speed gets half the data
// clock. The third fails the disk, because two recoveries did not help.
#define __RECOVERY_WINDOW_US 60000000U
#define __SLOWER_CLOCK_STEP  2U
#define __RECOVERY_LIMIT     3U

// After a host failure the slot waits 1 s before its one reset. A card that
// is being pulled out has left the slot by then, and a host that fails at
// once again is not reset in a tight loop.
#define __FAILED_RESET_DELAY_US 1000000U

// While the adapter still hands back memory, for example during a cleanup
// retry, SDStorageDestroy is tried again every 10 ms, for at most
// SD_SLOT_DESTROY_WAIT_US (slot.h).
#define __DESTROY_RETRY_US 10000U

enum __SlotState {
    __StateNew,
    __StateEmpty,
    __StateSettingUp,
    __StateReady,
    __StateChecking,
    __StateReinitialising,
    __StateLeaving,
    __StateFailed,
    __StateStopped,
    __StateCount
};

static const char* const g_stateNames[] = {
    [__StateNew]            = "new",
    [__StateEmpty]          = "empty",
    [__StateSettingUp]      = "setting up",
    [__StateReady]          = "ready",
    [__StateChecking]       = "checking",
    [__StateReinitialising] = "reinitialising",
    [__StateLeaving]        = "leaving",
    [__StateFailed]         = "failed",
    [__StateStopped]        = "stopped",
};

_Static_assert(sizeof(g_stateNames) / sizeof(g_stateNames[0]) == __StateCount,
               "g_stateNames needs exactly one name per __SlotState value");

// Why the slot leaves, which decides the state after Leaving. Ordered by
// weight: a reason that comes up during Leaving replaces the current one
// only when it is heavier.
enum __LeaveReason {
    // The card is gone. Empty, probing again.
    __LeaveRemoved,
    // Another card answered. Empty, probing at once.
    __LeaveReplaced,
    // The card failed. Empty, the card stays unused until it is replaced.
    __LeaveDiskFailed,
    // Card setup failed in the host. Failed, with a reset later unless the
    // last reset has not been followed by a ready card (see __HostCondition).
    __LeaveSetupHostFailed,
    // The host failed. Failed, with the same rule for the reset.
    __LeaveHostFailed,
    // SDSlotStop. Stopped.
    __LeaveStop
};

static const char* const g_leaveNames[] = {
    [__LeaveRemoved]         = "card removed",
    [__LeaveReplaced]        = "card replaced",
    [__LeaveDiskFailed]      = "card failed",
    [__LeaveSetupHostFailed] = "host failed during card setup",
    [__LeaveHostFailed]      = "host failed",
    [__LeaveStop]            = "slot stopped",
};

// Where Leaving stands. __ContinueLeaving runs the steps in this order, and
// each step waits for something that calls __ContinueLeaving again.
enum __LeavingStep {
    // __Leave is stopping the running work. Stopping can end card setup at
    // once, and its done callback must not finish Leaving before the disk
    // has been stopped too, so every step waits until __Leave moves on.
    __LeavingStopWork,
    // Card setup and the slot's CMD13 end through their completions.
    __LeavingCardWork,
    // filed must answer the register request, if one is on its way, and then
    // the unregister request (see SDStorageGetRegistration).
    __LeavingUnregister,
    // An unregister failed. The timer sends it again.
    __LeavingUnregisterRetry,
    // The adapter must hand back its memory. The timer tries
    // SDStorageDestroy again.
    __LeavingDestroy
};

// What a step of Leaving reports to __ContinueLeaving.
enum __LeavingProgress {
    // The step waits for a completion, an answer or the timer, which call
    // __ContinueLeaving again.
    __LeavingWaits,
    // The step has moved LeavingStep on. The next step runs now.
    __LeavingNext,
    // The last step is done. Leaving finishes.
    __LeavingDone
};

// Card work that is with the host. Kept apart from State: a setup or CMD13
// that Leaving stops is still with the host after the state has moved on,
// and Leaving must wait for its end.
enum __CardWork {
    __CardWorkNone,
    // Card setup has started and its done callback has not run yet.
    __CardWorkSetup,
    // The slot's CMD13 has been submitted and its completion has not run yet.
    __CardWorkStatusCheck
};

// Why the slot sends CMD13 in Checking.
enum __CheckReason {
    // The disk was idle for __IDLE_CHECK_US on a slot without a detect line.
    // A card that answers well is ready again at once.
    __CheckReasonIdle,
    // A chunk failed. The card is set up again even when it answers well.
    __CheckReasonFailedChunk
};

// How the Empty state looks for the next card.
enum __EmptyMode {
    // Probe at once: after start, an insertion event, a replaced card or a
    // host reset.
    __EmptyProbeNow,
    // Probe on the schedule: ten tries 1 s apart, then every 3 s.
    __EmptyProbeOnSchedule,
    // The card in the slot failed before it had a disk, so its identity is
    // not known. It stays unused until it is removed. With a detect line the
    // slot waits for the removal event. Without one it probes quietly every
    // 10 s, and any card that becomes ready ends the wait.
    __EmptyCardUnused,
    // As __EmptyCardUnused, for a card that failed as a disk. FailedCard
    // holds its identity, and a quiet probe that finds the same card again
    // keeps waiting.
    __EmptyKnownCardUnused
};

// Whether the host works, and whether a failure still gets a host reset. A
// reset that works leads to a new probe, and a host that fails again before
// a card is ready would otherwise be reset and fail once a second, for ever.
// So only one reset is tried until a card becomes ready again.
enum __HostCondition {
    // The host works. A failure is reported and gets one reset later. The
    // value of a new slot, set again whenever setup finds a ready card.
    __HostWorking,
    // The host failed and the module has been told. One reset follows.
    __HostFailed,
    // A reset has worked, and no card has been ready since.
    __HostWorkingAfterReset,
    // The host failed again after its reset, before any card was ready, or
    // the slot could not start (__StartFailed). The module has been told,
    // and the slot stays Failed until SDSlotStop.
    __HostFailedAfterReset
};

// What tells two cards apart: the kind, the CID and the capacity. SDCid is
// valid for an SD card, MMCCid for an MMC device.
typedef struct __CardIdentity {
    enum SDCardKind Kind;
    SDCid_t         SDCid;
    MMCCid_t        MMCCid;
    uint64_t        SectorCount;
} __CardIdentity_t;

struct SDSlot {
    // Fixed after SDSlotCreate.
    SDHost_t*                Host;
    uuid_t                   LogId;
    uuid_t                   DriverId;
    const SDSlotCallbacks_t* Callbacks;
    void*                    Context;

    // Everything below is used on the worker only. SDSlotDestroy reads State
    // and KeptDisks from another job, which slot.h allows only after the
    // Stopped callback or before SDSlotStart, when the worker no longer or
    // not yet writes them.
    enum __SlotState         State;
    enum __LeaveReason       LeaveReason;
    // Only valid while State is Leaving.
    enum __LeavingStep       LeavingStep;
    // The slot has a working card detect line and gets card events.
    bool                     HasDetectLine;
    SDCard_t                 Card;
    enum __CardWork          CardWork;
    // Options of the running setup. The MMC setup that follows an SD setup
    // without an SD card uses the same ones.
    SDCardSetupOptions_t     SetupOptions;
    enum __HostCondition     HostCondition;

    // Detection.
    // The detect line reports a card. Only used with a detect line.
    bool                     CardPresent;
    // How Empty looks for the next card. Set on the way into Empty and by
    // card events.
    enum __EmptyMode         EmptyMode;
    // The card that failed, while EmptyMode is __EmptyKnownCardUnused.
    __CardIdentity_t         FailedCard;
    // Probes since start, removal or replacement, at most
    // __FAST_PROBE_COUNT.
    uint32_t                 ProbeCount;
    // Card setups in a row that failed in a card command.
    uint32_t                 SetupFailures;

    // The disk.
    SDStorage_t*             Disk;
    uuid_t                   StorageId;
    // The card the disk was created for, and its media generation.
    __CardIdentity_t         DiskCard;
    uint32_t                 DiskGeneration;
    // The disk's place on the disk list. SDDisksIsListed says whether it is
    // on the list.
    SDDiskEntry_t            DiskEntry;
    uint32_t                 UnregisterAttempts;
    uint32_t                 DestroyWaitedUs;
    // Adapters that keep memory the controller may still use. They are
    // never freed, and the slot cannot be destroyed while there are any.
    uint32_t                 KeptDisks;

    // The slot's own CMD13.
    SDRequest_t              Check;
    // Only valid while State is Checking.
    enum __CheckReason       CheckReason;

    // Recovery.
    // Error of the chunk that failed, read by FailureWork.
    oserr_t                  ChunkFailure;
    // Recoveries since the recovery window started.
    uint32_t                 RecoveryCount;
    // Limits for the next card setup (SDCardSetupOptions_t). They belong to
    // the card in the slot, see "Setup limits" at the top.
    // Highest data clock for card setup, zero for the default. Lowered by
    // the ladder and kept for the life of the disk.
    uint32_t                 DataClockLimitHz;
    // Fewer data lines after a setup that failed in the bus width part: one
    // line for an SD card, four and then one for an MMC device.
    enum SDCardWidthLimit    WidthLimit;
    // Default speed after a setup that failed in the high speed part, or
    // after the ladder slowed down a card that ran at high speed.
    enum SDCardTimingLimit   TimingLimit;
    // Data clock and timing the card ran at when it last became ready.
    uint32_t                 DataClockHz;
    enum SDBusTiming         DataTiming;

    // Work items.
    SDWork_t                 Timer;
    SDWork_t                 StartWork;
    SDWork_t                 StopWork;
    SDWork_t                 FailureWork;
    SDWork_t                 RecoveryWindowWork;
};

// Transitions and inputs, defined further down in the order of the table
// at the top.
static void
__EnterEmpty(
    _In_ SDSlot_t* slot);

static void
__Probe(
    _In_ SDSlot_t* slot);

static void
__StartDisk(
    _In_ SDSlot_t* slot);

static void
__CheckIdle(
    _In_ SDSlot_t* slot);

static void
__StartCheck(
    _In_ SDSlot_t*          slot,
    _In_ enum __CheckReason reason);

static void
__BackToReady(
    _In_ SDSlot_t* slot);

static void
__Recover(
    _In_ SDSlot_t* slot);

static void
__Leave(
    _In_ SDSlot_t*          slot,
    _In_ enum __LeaveReason reason);

static void
__ContinueLeaving(
    _In_ SDSlot_t* slot);

static void
__OnLeavingTimer(
    _In_ SDSlot_t* slot);

static void
__TryReset(
    _In_ SDSlot_t* slot);

static void
__OnSetupDone(
    _In_ SDCard_t*              card,
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ void*                  context);

static void
__OnHostEvent(
    _In_ struct SDHost*   host,
    _In_ enum SDHostEvent event,
    _In_ void*            context);

static void
__OnDiskBusy(
    _In_ SDStorage_t* adapter,
    _In_ void*        context);

static void
__OnDiskIdle(
    _In_ SDStorage_t* adapter,
    _In_ void*        context);

static void
__OnDiskChunkFailed(
    _In_ SDStorage_t*         adapter,
    _In_ enum SDDataDirection direction,
    _In_ oserr_t              status,
    _In_ void*                context);

static const SDStorageCallbacks_t g_diskCallbacks = {
    .Busy = __OnDiskBusy,
    .Idle = __OnDiskIdle,
    .ChunkFailed = __OnDiskChunkFailed
};

/////////////////////////////////////////////////////////////////////////////
// Helpers.

static const char*
__StateName(
    _In_ const SDSlot_t* slot)
{
    return g_stateNames[slot->State];
}

// Logs an input that the current state does not expect. Every handler of an
// outside input ends its switch on the state with this line.
static void
__IgnoreInput(
    _In_ const SDSlot_t* slot,
    _In_ const char*     input)
{
    WARNING("SD slot %u: %s in state %s ignored", slot->LogId, input, __StateName(slot));
}

// Removes a work item that may be scheduled. OS_ENOENT means it was not,
// which is fine.
static void
__CancelWork(
    _In_ SDSlot_t* slot,
    _In_ SDWork_t* work)
{
    oserr_t oserr;

    oserr = slot->Host->Operations->CancelWork(slot->Host, work);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        WARNING("SD slot %u: removing a work item failed: %u", slot->LogId, oserr);
    }
}

// Schedules a work item. A failure is logged here, and the caller decides
// what the missed step means.
static oserr_t
__ScheduleWork(
    _In_ SDSlot_t*   slot,
    _In_ SDWork_t*   work,
    _In_ uint32_t    delayUs,
    _In_ const char* name)
{
    oserr_t oserr;

    oserr = slot->Host->Operations->Schedule(slot->Host, work, delayUs);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: scheduling the %s failed in state %s: %u", slot->LogId, name, __StateName(slot), oserr);
    }
    return oserr;
}

// (Re)starts the state's timer, so it runs delayUs from now. name says what
// the timer is for, for the log line of a failure (__ScheduleWork).
static oserr_t
__StartTimer(
    _In_ SDSlot_t*   slot,
    _In_ uint32_t    delayUs,
    _In_ const char* name)
{
    __CancelWork(slot, &slot->Timer);
    return __ScheduleWork(slot, &slot->Timer, delayUs, name);
}

// Moves to a new state. The timer belongs to the old state, so it goes. The
// TRACE line is compiled in only where __TRACE is defined, which this file
// does not do: the idle check of a slot without a detect line changes state
// twice a second (Ready to Checking and back).
static void
__SetState(
    _In_ SDSlot_t*        slot,
    _In_ enum __SlotState state)
{
    __CancelWork(slot, &slot->Timer);
    TRACE("SD slot %u: %s -> %s", slot->LogId, __StateName(slot), g_stateNames[state]);
    slot->State = state;
}

// True when a CMD13 answer shows a card that is in the transfer state, ready
// for data and reports no error. The error bits come from the request's
// mask, which follows the card's kind (SDCardPrepareStatus).
static bool
__CardReady(
    _In_ const SDResult_t* result)
{
    return SDResultR1Status(result) == OS_EOK && SDCardReadyForData(result->Response[0]);
}

static void
__TakeIdentity(
    _In_  const SDCard_t*   card,
    _Out_ __CardIdentity_t* identity)
{
    identity->Kind = card->Kind;
    identity->SDCid = card->SDRegisters.Cid;
    identity->MMCCid = card->MMCRegisters.Cid;
    identity->SectorCount = card->SectorCount;
}

// Whether the MMC device that setup just found is the one described by
// identity. Every CID field counts, and the capacity.
static bool
__SameMmcDevice(
    _In_ const __CardIdentity_t* identity,
    _In_ const SDCard_t*         card)
{
    const MMCCid_t* known = &identity->MMCCid;
    const MMCCid_t* found = &card->MMCRegisters.Cid;

    return known->ManufacturerId == found->ManufacturerId &&
           known->Cbx == found->Cbx &&
           known->OemId == found->OemId &&
           memcmp(known->ProductName, found->ProductName, sizeof(known->ProductName)) == 0 &&
           known->ProductRevision == found->ProductRevision &&
           known->SerialNumber == found->SerialNumber &&
           known->ManufactureYear == found->ManufactureYear &&
           known->ManufactureMonth == found->ManufactureMonth &&
           identity->SectorCount == card->SectorCount;
}

// Whether the card that setup just found is the one described by identity.
// A card of the other kind is another card. Every CID field counts, the
// serial number most of all, and the capacity.
static bool
__SameCard(
    _In_ const __CardIdentity_t* identity,
    _In_ const SDCard_t*         card)
{
    const SDCid_t* known = &identity->SDCid;
    const SDCid_t* found = &card->SDRegisters.Cid;

    if (identity->Kind != card->Kind) {
        return false;
    }
    if (card->Kind == SDCardKindMmc) {
        return __SameMmcDevice(identity, card);
    }
    return known->ManufacturerId == found->ManufacturerId &&
           memcmp(known->OemId, found->OemId, sizeof(known->OemId)) == 0 &&
           memcmp(known->ProductName, found->ProductName, sizeof(known->ProductName)) == 0 &&
           known->ProductRevision == found->ProductRevision &&
           known->SerialNumber == found->SerialNumber &&
           known->ManufactureYear == found->ManufactureYear &&
           known->ManufactureMonth == found->ManufactureMonth &&
           identity->SectorCount == card->SectorCount;
}

// Whether the card in the slot failed and stays unused (see __EmptyMode).
static bool
__CardUnused(
    _In_ const SDSlot_t* slot)
{
    return slot->EmptyMode == __EmptyCardUnused || slot->EmptyMode == __EmptyKnownCardUnused;
}

// Reads the detect line again, for the points where the slot needs the
// current state and not the last event: after Leaving and after a reset.
static void
__RefreshCardPresent(
    _In_ SDSlot_t* slot)
{
    uint32_t state = 0;
    oserr_t  oserr;

    if (!slot->HasDetectLine) {
        return;
    }
    oserr = slot->Host->Operations->GetCardState(slot->Host, &state);
    if (oserr != OS_EOK) {
        WARNING("SD slot %u: reading the card state failed: %u", slot->LogId, oserr);
        return;
    }
    slot->CardPresent = (state & SD_SLOT_SWITCH_CARD_PRESENT) != 0;
}

// Starts card setup with the SD setup. __OnSetupDone starts the MMC setup
// when the SD setup finds no SD card.
static oserr_t
__StartSetup(
    _In_ SDSlot_t*                   slot,
    _In_ const SDCardSetupOptions_t* options)
{
    oserr_t oserr;

    // Set first: the done callback may run before the call returns.
    slot->CardWork = __CardWorkSetup;
    slot->SetupOptions = *options;
    oserr = SDCardSetupWithOptions(&slot->Card, slot->Host, options, __OnSetupDone, slot);
    if (oserr != OS_EOK) {
        slot->CardWork = __CardWorkNone;
        ERROR("SD slot %u: card setup could not start: %u", slot->LogId, oserr);
    }
    return oserr;
}

// Starts the MMC setup after an SD setup that found no SD card, with the
// same options.
static oserr_t
__StartMmcSetup(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    // Set first: the done callback may run before the call returns.
    slot->CardWork = __CardWorkSetup;
    oserr = MMCSetupWithOptions(&slot->Card, slot->Host, &slot->SetupOptions, __OnSetupDone, slot);
    if (oserr != OS_EOK) {
        slot->CardWork = __CardWorkNone;
        ERROR("SD slot %u: MMC setup could not start: %u", slot->LogId, oserr);
    }
    return oserr;
}

// Options for the next card setup, from the limits of the card in the slot.
static SDCardSetupOptions_t
__SetupOptions(
    _In_ const SDSlot_t* slot,
    _In_ bool            quiet)
{
    SDCardSetupOptions_t options = {
        .DataClockLimitHz = slot->DataClockLimitHz,
        .WidthLimit = slot->WidthLimit,
        .TimingLimit = slot->TimingLimit,
        .Quiet = quiet
    };

    return options;
}

// The card the limits were learned for has left, or is left unused. The next
// card is set up with every feature again.
static void
__ClearCardLimits(
    _In_ SDSlot_t* slot)
{
    slot->DataClockLimitHz = 0;
    slot->WidthLimit = SDCardWidthLimitNone;
    slot->TimingLimit = SDCardTimingLimitNone;
}

// Logs the bus a ready card runs on: data lines, timing and clock.
static void
__LogBus(
    _In_ const SDSlot_t* slot,
    _In_ const char*     what)
{
    NOTICE("SD slot %u: %s, %s, %s, %u Hz%s",
           slot->LogId, what, SDCardDataLinesText(slot->Card.Width), SDCardTimingText(slot->Card.Timing),
           slot->Card.ClockHz, slot->Card.WriteProtected ? ", read-only" : "");
}

// The card in the slot failed before it had a disk. It stays unused until
// it is removed. Its identity is not known.
static void
__LeaveCardUnused(
    _In_ SDSlot_t* slot)
{
    __ClearCardLimits(slot);
    slot->EmptyMode = __EmptyCardUnused;
}

// The card of the disk failed. It stays unused until it is removed or
// replaced. A slot without a detect line recognises it by its identity.
static void
__LeaveDiskCardUnused(
    _In_ SDSlot_t* slot)
{
    __ClearCardLimits(slot);
    slot->EmptyMode = __EmptyKnownCardUnused;
    slot->FailedCard = slot->DiskCard;
}

/////////////////////////////////////////////////////////////////////////////
// New to Empty.

// The event handler could not be set. The host breaks its contract
// (SetEventHandler returns OS_EOK), so a reset would not help. The module is
// told, and the slot stays Failed until SDSlotStop.
static void
__StartFailed(
    _In_ SDSlot_t* slot,
    _In_ oserr_t   oserr)
{
    ERROR("SD slot %u: setting the host event handler failed: %u, the slot stays failed until it is stopped",
          slot->LogId, oserr);
    slot->HostCondition = __HostFailedAfterReset;
    __SetState(slot, __StateFailed);
    slot->Callbacks->HostFailed(slot, slot->Context);
}

// New to Empty. The handler is set before the state is read, so no change
// between the two is lost (see SetEventHandler in host.h).
static void
__StartSlot(
    _In_ SDSlot_t* slot)
{
    SDHost_t* host = slot->Host;
    uint32_t  state = 0;
    oserr_t   oserr;

    oserr = host->Operations->SetEventHandler(host, __OnHostEvent, slot);
    if (oserr != OS_EOK) {
        __StartFailed(slot, oserr);
        return;
    }
    oserr = host->Operations->GetCardState(host, &state);
    if (oserr != OS_EOK && oserr != OS_ENOTSUPPORTED) {
        ERROR("SD slot %u: reading the card state failed: %u, probing with commands instead", slot->LogId, oserr);
    }
    slot->HasDetectLine = oserr == OS_EOK;
    slot->CardPresent = (state & SD_SLOT_SWITCH_CARD_PRESENT) != 0;

    if (!slot->HasDetectLine) {
        NOTICE("SD slot %u: no card detect line, looking for a card with commands", slot->LogId);
    } else {
        NOTICE("SD slot %u: card detect line reports %s", slot->LogId, slot->CardPresent ? "a card" : "no card");
    }
    slot->ProbeCount = 0;
    slot->EmptyMode = __EmptyProbeNow;
    __EnterEmpty(slot);
}

static void
__OnStart(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case __StateNew:
            __StartSlot(slot);
            return;
        default:
            __IgnoreInput(slot, "start");
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Empty: probes and card events.

// Delay before the next probe of an empty slot. See __FAST_PROBE_INTERVAL_US
// and __REPLACED_CARD_PROBE_US.
static uint32_t
__ProbeDelay(
    _In_ const SDSlot_t* slot)
{
    switch (slot->EmptyMode) {
        case __EmptyProbeNow:
            return 0;
        case __EmptyCardUnused:
        case __EmptyKnownCardUnused:
            return __REPLACED_CARD_PROBE_US;
        default:
            if (slot->ProbeCount < __FAST_PROBE_COUNT) {
                return __FAST_PROBE_INTERVAL_US;
            }
            return __SLOW_PROBE_INTERVAL_US;
    }
}

// With a detect line, the slot probes only while the line reports a card
// that has not failed. Otherwise the next card event wakes it. A probe timer
// that cannot start is logged (__ScheduleWork), and the next card event or
// SDSlotStop moves the slot on.
static void
__EnterEmpty(
    _In_ SDSlot_t* slot)
{
    __SetState(slot, __StateEmpty);
    if (slot->HasDetectLine && (!slot->CardPresent || __CardUnused(slot))) {
        return;
    }
    (void)__StartTimer(slot, __ProbeDelay(slot), "probe timer");
}

// Empty to SettingUp. A probe of a failed card is quiet, because it repeats
// every 10 s while that card stays in the slot.
static void
__Probe(
    _In_ SDSlot_t* slot)
{
    SDCardSetupOptions_t options = __SetupOptions(slot, __CardUnused(slot));

    if (slot->ProbeCount < __FAST_PROBE_COUNT) {
        slot->ProbeCount++;
    }
    if (slot->EmptyMode == __EmptyProbeNow) {
        slot->EmptyMode = __EmptyProbeOnSchedule;
    }
    __SetState(slot, __StateSettingUp);
    if (__StartSetup(slot, &options) != OS_EOK) {
        __EnterEmpty(slot);
    }
}

static void
__OnCardInserted(
    _In_ SDSlot_t* slot)
{
    NOTICE("SD slot %u: card inserted", slot->LogId);
    slot->CardPresent = true;
    slot->ProbeCount = 0;
    slot->EmptyMode = __EmptyProbeNow;

    switch (slot->State) {
        case __StateEmpty:
            __EnterEmpty(slot);
            return;
        case __StateSettingUp:
        case __StateReady:
        case __StateChecking:
        case __StateReinitialising:
        case __StateLeaving:
        case __StateFailed:
            // The next Empty probes at once: after the running setup, after
            // Leaving (which reads the line again) or after a reset.
            return;
        default:
            __IgnoreInput(slot, "insertion");
            return;
    }
}

static void
__CancelSetupOnRemoval(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    // Setup ends through its done callback, which goes back to Empty.
    oserr = SDCardSetupCancel(&slot->Card);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("SD slot %u: cancelling card setup failed: %u", slot->LogId, oserr);
    }
}

static void
__OnCardRemoved(
    _In_ SDSlot_t* slot)
{
    NOTICE("SD slot %u: card removed", slot->LogId);
    __ClearCardLimits(slot);
    slot->CardPresent = false;
    slot->ProbeCount = 0;
    slot->EmptyMode = __EmptyProbeOnSchedule;

    switch (slot->State) {
        case __StateEmpty:
            __EnterEmpty(slot);
            return;
        case __StateSettingUp:
            __CancelSetupOnRemoval(slot);
            return;
        case __StateReady:
        case __StateChecking:
        case __StateReinitialising:
            __Leave(slot, __LeaveRemoved);
            return;
        case __StateLeaving:
        case __StateFailed:
            // Leaving reads the line again when it ends, and a reset does too.
            return;
        default:
            __IgnoreInput(slot, "removal");
            return;
    }
}

static void
__OnHostFailedEvent(
    _In_ SDSlot_t* slot)
{
    switch (slot->State) {
        case __StateNew:
        case __StateStopped:
            __IgnoreInput(slot, "host failure");
            return;
        default:
            __Leave(slot, __LeaveHostFailed);
            return;
    }
}

static void
__OnHostEvent(
    _In_ struct SDHost*   host,
    _In_ enum SDHostEvent event,
    _In_ void*            context)
{
    SDSlot_t* slot = context;

    (void)host;
    switch (event) {
        case SDHostEventCardInserted:
            __OnCardInserted(slot);
            return;
        case SDHostEventCardRemoved:
            __OnCardRemoved(slot);
            return;
        case SDHostEventFailed:
            __OnHostFailedEvent(slot);
            return;
        default:
            WARNING("SD slot %u: unknown host event %u ignored", slot->LogId, (unsigned int)event);
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// SettingUp: what the first setup of a card found.

static void
__OnCardFound(
    _In_ SDSlot_t* slot)
{
    // The host has set a card up from power off, so it works again.
    slot->HostCondition = __HostWorking;

    // The card that failed is still in a slot without a detect line. It
    // stays unused, and the quiet probe goes on.
    if (slot->EmptyMode == __EmptyKnownCardUnused && __SameCard(&slot->FailedCard, &slot->Card)) {
        __EnterEmpty(slot);
        return;
    }
    slot->EmptyMode = __EmptyProbeOnSchedule;
    slot->SetupFailures = 0;
    __StartDisk(slot);
}

static void
__OnNoCard(
    _In_ SDSlot_t* slot)
{
    slot->SetupFailures = 0;
    __ClearCardLimits(slot);
    if (slot->HasDetectLine) {
        // The line reports a card that answers neither the SD-only commands
        // nor CMD1, such as a card of another kind.
        NOTICE("SD slot %u: the card in the slot is no SD card and no MMC device, waiting for it to be removed",
               slot->LogId);
        slot->EmptyMode = __EmptyCardUnused;
    } else if (__CardUnused(slot)) {
        NOTICE("SD slot %u: the failed card is gone", slot->LogId);
        slot->EmptyMode = __EmptyProbeOnSchedule;
        slot->ProbeCount = 0;
    }
    __EnterEmpty(slot);
}

// Lowers the width limit after a setup that failed in the bus width part.
// An MMC device steps down from eight lines to four and from four to one. An
// SD card goes from four lines to one. The limit never rises.
static void
__LimitWidthAfterFailure(
    _In_ SDSlot_t* slot)
{
    bool eightLines = (slot->Host->Limits.BusWidths & SD_HOST_BUS_WIDTH_8) != 0;

    if (slot->Card.Kind == SDCardKindMmc && eightLines && slot->WidthLimit == SDCardWidthLimitNone) {
        WARNING("SD slot %u: MMC setup failed in the switch to eight data lines, the next setup uses at most four",
                slot->LogId);
        slot->WidthLimit = SDCardWidthLimitFourLines;
        return;
    }
    if (slot->WidthLimit != SDCardWidthLimitOneLine) {
        WARNING("SD slot %u: card setup failed in the switch to four data lines, the next setup uses one data line",
                slot->LogId);
        slot->WidthLimit = SDCardWidthLimitOneLine;
    }
}

// Turns off the feature whose part of setup failed, for the next attempt.
// The bus state was not known after the failure, so the next attempt avoids
// the switch that may have caused it.
static void
__LimitAfterSetupFailure(
    _In_ SDSlot_t*              slot,
    _In_ enum SDCardSetupResult result)
{
    if (result == SDCardSetupBusWidthFailed) {
        __LimitWidthAfterFailure(slot);
    } else if (result == SDCardSetupHighSpeedFailed && slot->TimingLimit == SDCardTimingLimitNone) {
        WARNING("SD slot %u: card setup failed in the switch to high speed, the next setup uses default speed",
                slot->LogId);
        slot->TimingLimit = SDCardTimingLimitDefaultSpeed;
    }
}

static void
__OnSetupFailed(
    _In_ SDSlot_t*              slot,
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status)
{
    // A removal event cancelled setup. A failed card is not counted twice.
    if (status == OS_ECANCELLED || __CardUnused(slot)) {
        __EnterEmpty(slot);
        return;
    }
    __LimitAfterSetupFailure(slot, result);
    slot->SetupFailures++;
    if (slot->SetupFailures >= __SETUP_FAILURE_LIMIT) {
        ERROR("SD slot %u: card setup failed %u times in a row, the card stays unused until it is replaced",
              slot->LogId, slot->SetupFailures);
        slot->SetupFailures = 0;
        __LeaveCardUnused(slot);
    }
    __EnterEmpty(slot);
}

static void
__OnFirstSetupDone(
    _In_ SDSlot_t*              slot,
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status)
{
    switch (result) {
        case SDCardSetupReady:
            __OnCardFound(slot);
            return;
        case SDCardSetupNoCard:
            __OnNoCard(slot);
            return;
        case SDCardSetupHostFailed:
            // The runner has logged the step and the host's error. Another
            // probe would fail the same way, so this is a host failure.
            __Leave(slot, __LeaveSetupHostFailed);
            return;
        default:
            __OnSetupFailed(slot, result, status);
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// SettingUp to Ready: the disk.

// Creates the new disk's adapter with a new storage device ID. The disk
// list picks its serial when it lists the disk (__StartDisk).
static oserr_t
__CreateDisk(
    _In_ SDSlot_t* slot)
{
    SDStorageParameters_t parameters = {
        .DriverId = slot->DriverId,
        .MediaGeneration = slot->Card.MediaGeneration,
        .Callbacks = &g_diskCallbacks,
        .CallbackContext = slot
    };
    oserr_t oserr;

    parameters.DeviceId = SDDisksAllocateId();
    oserr = SDStorageCreate(&slot->Card, &parameters, &slot->Disk);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: creating the disk failed: %u, the card stays unused", slot->LogId, oserr);
        slot->Disk = NULL;
        return oserr;
    }
    slot->StorageId = parameters.DeviceId;
    return OS_EOK;
}

// Arms the idle check of a slot without a detect line. A request that starts
// takes it away again (__OnDiskBusy). A timer that cannot start is logged,
// and the next request's end tries again.
static void
__ArmIdleCheck(
    _In_ SDSlot_t* slot)
{
    if (!slot->HasDetectLine) {
        (void)__StartTimer(slot, __IDLE_CHECK_US, "idle check timer");
    }
}

// filed refused the disk. The card stays unused.
static void
__OnDiskRefused(
    _In_ SDSlot_t* slot,
    _In_ oserr_t   result)
{
    ERROR("SD slot %u: filed refused storage device %u: %u, the card stays unused",
          slot->LogId, slot->StorageId, result);
    __LeaveDiskCardUnused(slot);
    __Leave(slot, __LeaveDiskFailed);
}

// filed's answer to register. The adapter has recorded where the disk stands
// (SDStorageGetRegistration), see SDStorageRegistrationState for how an
// unknown answer counts.
static void
__OnRegistered(
    _In_ SDStorage_t* adapter,
    _In_ oserr_t      result,
    _In_ void*        context)
{
    SDSlot_t* slot = context;

    switch (slot->State) {
        case __StateReady:
        case __StateChecking:
        case __StateReinitialising:
            if (SDStorageGetRegistration(adapter) == SDStorageNotRegistered) {
                __OnDiskRefused(slot, result);
            }
            return;
        case __StateLeaving:
            __ContinueLeaving(slot);
            return;
        default:
            __IgnoreInput(slot, "register answer");
            return;
    }
}

// SettingUp to Ready. A new card gets a new storage device ID, a new disk
// and the default data clock. The width and timing limits its setup needed
// stay, because they belong to this card. The disk goes on the disk list
// before the register request goes to filed, because filed's stat query
// follows at once.
static void
__StartDisk(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    oserr = __CreateDisk(slot);
    if (oserr != OS_EOK) {
        __LeaveCardUnused(slot);
        __EnterEmpty(slot);
        return;
    }

    slot->DiskGeneration = slot->Card.MediaGeneration;
    __TakeIdentity(&slot->Card, &slot->DiskCard);
    slot->DataClockLimitHz = 0;
    slot->DataClockHz = slot->Card.ClockHz;
    slot->DataTiming = slot->Card.Timing;
    slot->RecoveryCount = 0;
    slot->UnregisterAttempts = 0;
    slot->DestroyWaitedUs = 0;
    __SetState(slot, __StateReady);

    oserr = SDDisksAdd(&slot->DiskEntry, slot->Disk, slot->StorageId, slot->LogId);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: listing storage device %u failed: %u, the card stays unused",
              slot->LogId, slot->StorageId, oserr);
        __LeaveDiskCardUnused(slot);
        __Leave(slot, __LeaveDiskFailed);
        return;
    }
    oserr = SDStorageRegister(slot->Disk, __OnRegistered, slot);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: sending register to filed failed: %u, the card stays unused", slot->LogId, oserr);
        __LeaveDiskCardUnused(slot);
        __Leave(slot, __LeaveDiskFailed);
        return;
    }
    NOTICE("SD slot %u: storage device %u, generation %u, register sent to filed",
           slot->LogId, slot->StorageId, slot->DiskGeneration);
    __LogBus(slot, "card ready");
    __ArmIdleCheck(slot);
}

/////////////////////////////////////////////////////////////////////////////
// Ready: what the adapter reports.

// No idle check while a request runs. Only the current disk counts. A kept
// adapter may still finish its own cleanup.
static void
__OnDiskBusy(
    _In_ SDStorage_t* adapter,
    _In_ void*        context)
{
    SDSlot_t* slot = context;

    if (adapter != slot->Disk) {
        return;
    }
    switch (slot->State) {
        case __StateReady:
            __CancelWork(slot, &slot->Timer);
            return;
        case __StateChecking:
        case __StateReinitialising:
        case __StateLeaving:
            // The disk waits or goes away, and the slot's timer is not the
            // idle check.
            return;
        default:
            __IgnoreInput(slot, "disk busy");
            return;
    }
}

static void
__OnDiskIdle(
    _In_ SDStorage_t* adapter,
    _In_ void*        context)
{
    SDSlot_t* slot = context;

    if (adapter != slot->Disk) {
        return;
    }
    switch (slot->State) {
        case __StateReady:
            __ArmIdleCheck(slot);
            return;
        case __StateChecking:
        case __StateReinitialising:
        case __StateLeaving:
            // __BackToReady arms the check, and Leaving needs none.
            return;
        default:
            __IgnoreInput(slot, "disk idle");
            return;
    }
}

// Called from inside the adapter, which must not be entered again, so the
// slot looks at the failure in its own step (__OnChunkFailure). If that step
// cannot be scheduled, the request keeps waiting. A removal event or
// SDSlotStop then ends the wait, because both take the disk away.
static void
__OnDiskChunkFailed(
    _In_ SDStorage_t*         adapter,
    _In_ enum SDDataDirection direction,
    _In_ oserr_t              status,
    _In_ void*                context)
{
    SDSlot_t* slot = context;

    (void)direction;
    if (adapter != slot->Disk) {
        return;
    }
    switch (slot->State) {
        case __StateReady:
            slot->ChunkFailure = status;
            (void)__ScheduleWork(slot, &slot->FailureWork, 0, "failure check");
            return;
        default:
            __IgnoreInput(slot, "chunk failure");
            return;
    }
}

// Ready to Checking, or to Leaving for a card the host reports removed.
static void
__CheckFailedChunk(
    _In_ SDSlot_t* slot)
{
    if (slot->ChunkFailure == OS_ENOENT) {
        __Leave(slot, __LeaveRemoved);
        return;
    }
    __StartCheck(slot, __CheckReasonFailedChunk);
}

// FailureWork. Leaving removes it, so it runs only in Ready.
static void
__OnChunkFailure(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case __StateReady:
            __CheckFailedChunk(slot);
            return;
        default:
            __IgnoreInput(slot, "failure check");
            return;
    }
}

// Ready to Checking after 1 s without requests, on a slot without a detect
// line. A request that started meanwhile wins, and its end arms the timer
// again.
static void
__CheckIdle(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    oserr = SDStoragePause(slot->Disk);
    if (oserr == OS_EBUSY) {
        return;
    }
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: pausing storage device %u for the idle check failed: %u",
              slot->LogId, slot->StorageId, oserr);
        return;
    }
    __StartCheck(slot, __CheckReasonIdle);
}

/////////////////////////////////////////////////////////////////////////////
// Checking: the slot's own CMD13.

// The card does not answer. Without a detect line that means it is gone.
// With one, the line decides: a card that is still there is set up again.
static void
__OnCardSilent(
    _In_ SDSlot_t* slot)
{
    __RefreshCardPresent(slot);
    if (slot->HasDetectLine && slot->CardPresent) {
        __Recover(slot);
        return;
    }
    NOTICE("SD slot %u: the card does not answer, it was removed", slot->LogId);
    __Leave(slot, __LeaveRemoved);
}

// What the CMD13 answer means in Checking.
static void
__OnCardStatus(
    _In_ SDSlot_t*         slot,
    _In_ const SDResult_t* result)
{
    if (result->Status == OS_ENOENT) {
        __Leave(slot, __LeaveRemoved);
        return;
    }
    if (SDResultNoAnswer(result)) {
        __OnCardSilent(slot);
        return;
    }
    if (slot->CheckReason == __CheckReasonIdle && __CardReady(result)) {
        __BackToReady(slot);
        return;
    }
    if (slot->CheckReason == __CheckReasonIdle) {
        WARNING("SD slot %u: card status 0x%08x (%u) while idle, setting the card up again",
                slot->LogId, result->Response[0], result->Status);
    }
    __Recover(slot);
}

static void
__OnCheckComplete(
    _In_ SDRequest_t* request)
{
    SDSlot_t*         slot = request->CompleteContext;
    const SDResult_t* result = &request->Result;

    slot->CardWork = __CardWorkNone;
    // Without stop proof the host marks itself failed.
    if (!result->HardwareStopped) {
        __Leave(slot, __LeaveHostFailed);
        return;
    }
    switch (slot->State) {
        case __StateChecking:
            __OnCardStatus(slot, result);
            return;
        case __StateLeaving:
            __ContinueLeaving(slot);
            return;
        default:
            __IgnoreInput(slot, "CMD13 completion");
            return;
    }
}

// What a refused CMD13 means in Checking. The request never reached the
// card. OS_ENOENT: the host knows that no card is there. OS_EDEVFAULT: the
// host has failed.
static void
__OnStatusRefused(
    _In_ SDSlot_t* slot,
    _In_ oserr_t   oserr)
{
    if (oserr == OS_ENOENT) {
        __Leave(slot, __LeaveRemoved);
        return;
    }
    if (oserr == OS_EDEVFAULT) {
        __Leave(slot, __LeaveHostFailed);
        return;
    }
    ERROR("SD slot %u: the host refused CMD13: %u", slot->LogId, oserr);
    __Recover(slot);
}

static void
__OnCheckRefused(
    _In_ SDSlot_t* slot,
    _In_ oserr_t   oserr)
{
    switch (slot->State) {
        case __StateChecking:
            __OnStatusRefused(slot, oserr);
            return;
        default:
            __IgnoreInput(slot, "refused CMD13");
            return;
    }
}

// Ready to Checking: CMD13 SEND_STATUS (R1) to the card's address. The disk
// waits meanwhile: paused for an idle check, or holding the failed request.
static void
__StartCheck(
    _In_ SDSlot_t*          slot,
    _In_ enum __CheckReason reason)
{
    SDRequest_t* request = &slot->Check;
    oserr_t      oserr;

    memset(request, 0, sizeof(*request));
    SDCardPrepareStatus(&slot->Card, request);
    request->Complete = __OnCheckComplete;
    request->CompleteContext = slot;

    __SetState(slot, __StateChecking);
    slot->CheckReason = reason;
    slot->CardWork = __CardWorkStatusCheck;
    oserr = slot->Host->Operations->Submit(slot->Host, request);
    if (oserr != OS_EOK) {
        slot->CardWork = __CardWorkNone;
        __OnCheckRefused(slot, oserr);
    }
}

// Checking or Reinitialising to Ready. A request that waited after a failed
// chunk goes on first (a read once more, a write fails), then the queue.
// OS_ENOENT from SDStorageRecoveryDone means no request waited, as after an
// idle check.
static void
__BackToReady(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    __SetState(slot, __StateReady);
    __ArmIdleCheck(slot);
    oserr = SDStorageRecoveryDone(slot->Disk, true);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("SD slot %u: ending the request's wait failed: %u", slot->LogId, oserr);
    }
    SDStorageResume(slot->Disk);
}

/////////////////////////////////////////////////////////////////////////////
// Reinitialising: the recovery ladder.

static void
__OnRecoveryWindowEnd(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case __StateReady:
        case __StateChecking:
        case __StateReinitialising:
            TRACE("SD slot %u: %u recoveries in the last 60 s, counting from zero again",
                  slot->LogId, slot->RecoveryCount);
            slot->RecoveryCount = 0;
            return;
        default:
            __IgnoreInput(slot, "end of the recovery window");
            return;
    }
}

// Slows the bus down for the next setup. A card that last ran at high speed
// is set up at default speed, which also brings the clock down to 25 MHz
// (26 MHz on an MMC device). A card that already ran at default speed gets
// half the clock it last ran at, but never below the setup clock (sd_setup.c
// and mmc_setup.c raise a lower limit).
static void
__LowerDataClock(
    _In_ SDSlot_t* slot)
{
    uint32_t clockHz = slot->DataClockHz;
    uint32_t defaultClockHz = SD_CARD_DEFAULT_SPEED_CLOCK_HZ;

    if (slot->DataTiming == SDBusTimingHighSpeed) {
        slot->TimingLimit = SDCardTimingLimitDefaultSpeed;
        return;
    }

    if (slot->Card.Kind == SDCardKindMmc) {
        defaultClockHz = SD_CARD_MMC_DEFAULT_SPEED_CLOCK_HZ;
    }
    if (clockHz == 0 || clockHz > defaultClockHz) {
        clockHz = defaultClockHz;
    }
    clockHz /= 2U;
    if (clockHz < SD_CARD_SETUP_CLOCK_HZ) {
        clockHz = SD_CARD_SETUP_CLOCK_HZ;
    }
    slot->DataClockLimitHz = clockHz;
}

// Counts one more recovery. Returns false on the third within the window,
// when the disk must fail. A window that cannot be scheduled is logged, and
// the count then lasts until the disk goes away, which only fails the disk
// sooner.
static bool
__ClimbLadder(
    _In_ SDSlot_t* slot)
{
    slot->RecoveryCount++;
    if (slot->RecoveryCount == 1U) {
        __CancelWork(slot, &slot->RecoveryWindowWork);
        (void)__ScheduleWork(slot, &slot->RecoveryWindowWork, __RECOVERY_WINDOW_US, "recovery window");
    }
    if (slot->RecoveryCount >= __RECOVERY_LIMIT) {
        ERROR("SD slot %u: storage device %u failed %u times within %u s, taking it away",
              slot->LogId, slot->StorageId, slot->RecoveryCount, __RECOVERY_WINDOW_US / 1000000U);
        return false;
    }
    if (slot->RecoveryCount == __SLOWER_CLOCK_STEP) {
        __LowerDataClock(slot);
    }
    if (slot->DataClockLimitHz != 0) {
        WARNING("SD slot %u: setting the card up again, recovery %u within %u s, data clock limit %u Hz",
                slot->LogId, slot->RecoveryCount, __RECOVERY_WINDOW_US / 1000000U, slot->DataClockLimitHz);
    } else {
        WARNING("SD slot %u: setting the card up again, recovery %u within %u s, %s",
                slot->LogId, slot->RecoveryCount, __RECOVERY_WINDOW_US / 1000000U,
                slot->TimingLimit == SDCardTimingLimitDefaultSpeed ? "default speed" : "same settings");
    }
    return true;
}

// Checking or Reinitialising to Reinitialising, or to Leaving when the
// ladder says the disk has failed.
static void
__Recover(
    _In_ SDSlot_t* slot)
{
    SDCardSetupOptions_t options;

    if (!__ClimbLadder(slot)) {
        __LeaveDiskCardUnused(slot);
        __Leave(slot, __LeaveDiskFailed);
        return;
    }
    options = __SetupOptions(slot, false);
    __SetState(slot, __StateReinitialising);
    if (__StartSetup(slot, &options) != OS_EOK) {
        __LeaveDiskCardUnused(slot);
        __Leave(slot, __LeaveDiskFailed);
    }
}

// Reinitialising to Ready. Setting the card up raised its media generation.
// It is the same medium, so the generation goes back to the disk's, and the
// adapter's requests reach the card again.
static void
__ContinueSameCard(
    _In_ SDSlot_t* slot)
{
    slot->Card.MediaGeneration = slot->DiskGeneration;
    slot->DataClockHz = slot->Card.ClockHz;
    slot->DataTiming = slot->Card.Timing;
    NOTICE("SD slot %u: the same card is back, storage device %u goes on", slot->LogId, slot->StorageId);
    __LogBus(slot, "card ready");
    __BackToReady(slot);
}

static void
__OnReinitDone(
    _In_ SDSlot_t*              slot,
    _In_ enum SDCardSetupResult result)
{
    switch (result) {
        case SDCardSetupReady:
            if (__SameCard(&slot->DiskCard, &slot->Card)) {
                __ContinueSameCard(slot);
                return;
            }
            NOTICE("SD slot %u: another card answered, storage device %u goes away", slot->LogId, slot->StorageId);
            __Leave(slot, __LeaveReplaced);
            return;
        case SDCardSetupNoCard:
            NOTICE("SD slot %u: no card answered, it was removed", slot->LogId);
            __Leave(slot, __LeaveRemoved);
            return;
        case SDCardSetupHostFailed:
            // As in __OnFirstSetupDone. The ladder cannot help a host that
            // cannot set any card up.
            __Leave(slot, __LeaveSetupHostFailed);
            return;
        default:
            // The sequence runner has logged the failed step.
            __Recover(slot);
            return;
    }
}

// The SD setup found no SD card. The slot may hold an MMC device, so the MMC
// setup runs next, unless the slot is on its way out. Returns true when it
// started. When it cannot start, the slot goes on as for an empty slot.
static bool
__StartMmcAfterSd(
    _In_ SDSlot_t*              slot,
    _In_ const SDCard_t*        card,
    _In_ enum SDCardSetupResult result)
{
    if (result == SDCardSetupNoCard && card->Kind == SDCardKindSd &&
        (slot->State == __StateSettingUp || slot->State == __StateReinitialising)) {
        return __StartMmcSetup(slot) == OS_EOK;
    }
    return false;
}

static void
__OnSetupDone(
    _In_ SDCard_t*              card,
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ void*                  context)
{
    SDSlot_t* slot = context;

    slot->CardWork = __CardWorkNone;
    // A command without stop proof: the host marks itself failed.
    if (result == SDCardSetupNoStopProof) {
        __Leave(slot, __LeaveHostFailed);
        return;
    }
    if (__StartMmcAfterSd(slot, card, result)) {
        return;
    }
    switch (slot->State) {
        case __StateSettingUp:
            __OnFirstSetupDone(slot, result, status);
            return;
        case __StateReinitialising:
            __OnReinitDone(slot, result);
            return;
        case __StateLeaving:
            __ContinueLeaving(slot);
            return;
        default:
            __IgnoreInput(slot, "end of card setup");
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Leaving.

static oserr_t
__LeaveCause(
    _In_ enum __LeaveReason reason)
{
    switch (reason) {
        case __LeaveRemoved:
        case __LeaveReplaced:
            return OS_ENOENT;
        case __LeaveStop:
            return OS_ECANCELLED;
        default:
            return OS_EDEVFAULT;
    }
}

// Tells the module once per host failure (see __HostCondition). After setup
// that failed in the host, the sequence runner has logged the step and the
// error as an ERROR, and __Leave names the reason, so no second ERROR line is
// written here.
static void
__ReportHostFailure(
    _In_ SDSlot_t*          slot,
    _In_ enum __LeaveReason reason)
{
    switch (slot->HostCondition) {
        case __HostWorking:
            slot->HostCondition = __HostFailed;
            break;
        case __HostWorkingAfterReset:
            slot->HostCondition = __HostFailedAfterReset;
            break;
        default:
            return;
    }
    if (reason == __LeaveHostFailed) {
        ERROR("SD slot %u: the host has failed, taking the disk away", slot->LogId);
    }
    slot->Callbacks->HostFailed(slot, slot->Context);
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

// Stops everything that runs. Setup and the CMD13 end later through their
// completions. The adapter fails its queue and stops its running chunk.
static void
__StopRunningWork(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    __CancelWork(slot, &slot->FailureWork);
    __CancelWork(slot, &slot->RecoveryWindowWork);
    switch (slot->CardWork) {
        case __CardWorkSetup:
            oserr = SDCardSetupCancel(&slot->Card);
            if (oserr != OS_EOK && oserr != OS_ENOENT) {
                ERROR("SD slot %u: cancelling card setup failed: %u", slot->LogId, oserr);
            }
            break;
        case __CardWorkStatusCheck:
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

// Any state to Leaving. A reason that comes up while the slot is already
// leaving replaces the current one when it weighs more. A failed slot only
// leaves for SDSlotStop.
static void
__Leave(
    _In_ SDSlot_t*          slot,
    _In_ enum __LeaveReason reason)
{
    if (slot->State == __StateNew || slot->State == __StateStopped) {
        return;
    }
    if (reason == __LeaveHostFailed || reason == __LeaveSetupHostFailed) {
        __ReportHostFailure(slot, reason);
    }
    if (slot->State == __StateFailed && reason != __LeaveStop) {
        return;
    }
    if (slot->State == __StateLeaving) {
        if (reason > slot->LeaveReason) {
            slot->LeaveReason = reason;
        }
        __ContinueLeaving(slot);
        return;
    }

    NOTICE("SD slot %u: leaving state %s, %s", slot->LogId, __StateName(slot), g_leaveNames[reason]);
    slot->LeaveReason = reason;
    __SetState(slot, __StateLeaving);
    slot->LeavingStep = __LeavingStopWork;
    __StopRunningWork(slot);
    slot->LeavingStep = __LeavingCardWork;
    __ContinueLeaving(slot);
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
    } else if (__StartTimer(slot, SD_SLOT_UNREGISTER_RETRY_US, "unregister retry") == OS_EOK) {
        slot->LeavingStep = __LeavingUnregisterRetry;
        return __LeavingWaits;
    }
    slot->LeavingStep = __LeavingDestroy;
    return __LeavingNext;
}

// forced is set: the disk is gone from the driver's view once the adapter
// has stopped.
static enum __LeavingProgress
__SendUnregister(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    oserr = SDStorageUnregister(slot->Disk, true, __OnUnregistered, slot);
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
        case __StateLeaving:
            if (SDStorageGetRegistration(adapter) == SDStorageRegistered &&
                __UnregisterFailed(slot) == __LeavingWaits) {
                return;
            }
            __ContinueLeaving(slot);
            return;
        default:
            __IgnoreInput(slot, "unregister answer");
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
        slot->LeavingStep = __LeavingDestroy;
        return __LeavingNext;
    }
    switch (SDStorageGetRegistration(slot->Disk)) {
        case SDStorageNotRegistered:
            slot->LeavingStep = __LeavingDestroy;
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
        __StartTimer(slot, __DESTROY_RETRY_US, "destroy retry") != OS_EOK) {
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
        case __LeavingCardWork:
            if (slot->CardWork != __CardWorkNone) {
                return __LeavingWaits;
            }
            slot->LeavingStep = __LeavingUnregister;
            return __LeavingNext;
        case __LeavingUnregister:
            return __UnregisterDisk(slot);
        case __LeavingDestroy:
            return __DestroyDisk(slot);
        default:
            // __LeavingStopWork: __Leave goes on when the work is stopped.
            // __LeavingUnregisterRetry: the timer goes on.
            return __LeavingWaits;
    }
}

// Leaving to Failed. The timer brings the one host reset, except when the
// host failed again after a reset, before any card was ready. Then the slot
// stays Failed until SDSlotStop.
static void
__EnterFailed(
    _In_ SDSlot_t* slot)
{
    __SetState(slot, __StateFailed);
    if (slot->HostCondition == __HostFailedAfterReset) {
        NOTICE("SD slot %u: the host failed again after its reset, the slot stays failed until it is stopped",
               slot->LogId);
        return;
    }
    // A reset timer that cannot start is logged (__ScheduleWork). The slot
    // then stays Failed until SDSlotStop.
    (void)__StartTimer(slot, __FAILED_RESET_DELAY_US, "reset timer");
}

static void
__EnterStopped(
    _In_ SDSlot_t* slot)
{
    oserr_t status = slot->KeptDisks != 0 ? OS_EBUSY : OS_EOK;
    oserr_t oserr;

    __SetState(slot, __StateStopped);
    __CancelWork(slot, &slot->StartWork);
    __CancelWork(slot, &slot->FailureWork);
    __CancelWork(slot, &slot->RecoveryWindowWork);
    oserr = slot->Host->Operations->SetEventHandler(slot->Host, NULL, NULL);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: clearing the host event handler failed: %u", slot->LogId, oserr);
    }
    NOTICE("SD slot %u: stopped%s", slot->LogId, status == OS_EOK ? "" : ", DMA memory is kept");
    // The last thing the worker does with the slot: SDSlotDestroy may run in
    // another job as soon as the module has seen this call.
    slot->Callbacks->Stopped(slot, status, slot->Context);
}

// Leaving to the state its reason leads to.
static void
__FinishLeaving(
    _In_ SDSlot_t* slot)
{
    slot->RecoveryCount = 0;
    __ClearCardLimits(slot);
    switch (slot->LeaveReason) {
        case __LeaveRemoved:
        case __LeaveReplaced:
            // With a detect line, a card that is there now was put in
            // during Leaving and is set up at once.
            slot->ProbeCount = 0;
            slot->EmptyMode = __EmptyProbeOnSchedule;
            if (slot->HasDetectLine || slot->LeaveReason == __LeaveReplaced) {
                slot->EmptyMode = __EmptyProbeNow;
            }
            __RefreshCardPresent(slot);
            __EnterEmpty(slot);
            return;
        case __LeaveDiskFailed:
            __EnterEmpty(slot);
            return;
        case __LeaveSetupHostFailed:
        case __LeaveHostFailed:
            __EnterFailed(slot);
            return;
        default:
            __EnterStopped(slot);
            return;
    }
}

// Goes on with Leaving where it stopped, see the top of this file. Called
// after every completion, answer and timer that Leaving waits for. Runs the
// steps of __LeavingStep in order until one waits. Nothing touches the slot
// after __FinishLeaving, which may end in the Stopped callback.
static void
__ContinueLeaving(
    _In_ SDSlot_t* slot)
{
    enum __LeavingProgress progress;

    if (slot->State != __StateLeaving) {
        return;
    }
    do {
        progress = __RunLeavingStep(slot);
    } while (progress == __LeavingNext);
    if (progress == __LeavingDone) {
        __FinishLeaving(slot);
    }
}

// The timer while Leaving: the unregister retry, or the next destroy
// attempt, told apart by the step.
static void
__OnLeavingTimer(
    _In_ SDSlot_t* slot)
{
    switch (slot->LeavingStep) {
        case __LeavingUnregisterRetry:
            slot->LeavingStep = __LeavingUnregister;
            __ContinueLeaving(slot);
            return;
        case __LeavingDestroy:
            __ContinueLeaving(slot);
            return;
        default:
            WARNING("SD slot %u: timer in leaving step %u ignored", slot->LogId, (unsigned int)slot->LeavingStep);
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Failed and Stopped.

// Failed to Empty when the host reset works. A reset that fails leaves the
// slot failed until it is stopped. A reset that works is remembered, so a
// host failure before the next ready card ends the resets (see
// __HostCondition and __EnterFailed).
static void
__TryReset(
    _In_ SDSlot_t* slot)
{
    oserr_t oserr;

    oserr = slot->Host->Operations->Reset(slot->Host);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: host reset failed: %u, the slot stays failed", slot->LogId, oserr);
        return;
    }
    NOTICE("SD slot %u: host reset worked, looking for a card again", slot->LogId);
    slot->HostCondition = __HostWorkingAfterReset;
    slot->ProbeCount = 0;
    slot->EmptyMode = __EmptyProbeNow;
    __RefreshCardPresent(slot);
    __EnterEmpty(slot);
}

static void
__OnStop(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case __StateNew:
            __EnterStopped(slot);
            return;
        case __StateStopped:
            return;
        default:
            __Leave(slot, __LeaveStop);
            return;
    }
}

// The state's timer is due. See the top of this file for who uses it.
static void
__OnTimer(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case __StateEmpty:
            __Probe(slot);
            return;
        case __StateReady:
            __CheckIdle(slot);
            return;
        case __StateLeaving:
            __OnLeavingTimer(slot);
            return;
        case __StateFailed:
            __TryReset(slot);
            return;
        default:
            __IgnoreInput(slot, "timer");
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Entry points.

static void
__InitWork(
    _In_ SDWork_t* work,
    _In_ SDWorkFn  function,
    _In_ SDSlot_t* slot)
{
    work->Function = function;
    work->Context = slot;
}

static bool
__CallbacksValid(
    _In_ const SDSlotCallbacks_t* callbacks)
{
    return callbacks != NULL && callbacks->HostFailed != NULL && callbacks->Stopped != NULL;
}

// The slot calls every host operation. SetBus is called by the card layer.
static bool
__HostValid(
    _In_ const SDHost_t* host)
{
    const SDHostOperations_t* operations;

    if (host == NULL || host->Operations == NULL) {
        return false;
    }
    operations = host->Operations;
    return operations->Submit != NULL && operations->SetBus != NULL && operations->Stop != NULL &&
           operations->Reset != NULL && operations->GetCardState != NULL && operations->Schedule != NULL &&
           operations->CancelWork != NULL && operations->SetEventHandler != NULL;
}

oserr_t
SDSlotCreate(
    _In_  SDHost_t*                 host,
    _In_  const SDSlotParameters_t* parameters,
    _Out_ SDSlot_t**                slotOut)
{
    SDSlot_t* slot;

    if (!__HostValid(host) || parameters == NULL || slotOut == NULL || !__CallbacksValid(parameters->Callbacks)) {
        ERROR("SD slot: creating a slot refused, an argument, a callback or a host operation is missing");
        return OS_EINVALPARAMS;
    }

    // calloc zeroes the card and the work items, as the card layer and the
    // host require before first use.
    slot = calloc(1, sizeof(SDSlot_t));
    if (slot == NULL) {
        return OS_EOOM;
    }
    slot->Host = host;
    slot->LogId = parameters->LogId;
    slot->DriverId = parameters->DriverId;
    slot->Callbacks = parameters->Callbacks;
    slot->Context = parameters->Context;
    slot->State = __StateNew;
    slot->HostCondition = __HostWorking;
    __InitWork(&slot->Timer, __OnTimer, slot);
    __InitWork(&slot->StartWork, __OnStart, slot);
    __InitWork(&slot->StopWork, __OnStop, slot);
    __InitWork(&slot->FailureWork, __OnChunkFailure, slot);
    __InitWork(&slot->RecoveryWindowWork, __OnRecoveryWindowEnd, slot);
    *slotOut = slot;
    return OS_EOK;
}

// Schedules one of the entry work items. OS_EBUSY means it is already on its
// way, which is the same outcome.
static oserr_t
__ScheduleEntry(
    _In_ SDSlot_t* slot,
    _In_ SDWork_t* work)
{
    oserr_t oserr;

    oserr = slot->Host->Operations->Schedule(slot->Host, work, 0);
    if (oserr == OS_EBUSY) {
        return OS_EOK;
    }
    return oserr;
}

oserr_t
SDSlotStart(
    _In_ SDSlot_t* slot)
{
    if (slot == NULL) {
        return OS_EINVALPARAMS;
    }
    return __ScheduleEntry(slot, &slot->StartWork);
}

oserr_t
SDSlotStop(
    _In_ SDSlot_t* slot)
{
    if (slot == NULL) {
        return OS_EINVALPARAMS;
    }
    return __ScheduleEntry(slot, &slot->StopWork);
}

// Reads State and KeptDisks without a lock, which slot.h allows only when the
// worker no longer, or not yet, writes them.
oserr_t
SDSlotDestroy(
    _In_ SDSlot_t* slot)
{
    if (slot == NULL) {
        return OS_EOK;
    }
    if ((slot->State != __StateNew && slot->State != __StateStopped) || slot->KeptDisks != 0) {
        return OS_EBUSY;
    }
    free(slot);
    return OS_EOK;
}
