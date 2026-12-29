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
 * SD slot: the state machine. See slot.h for the interface, and
 * slot_private.h for how the slot files fit together.
 *
 * States:
 *
 *   New             Created. SDSlotStart has not run yet.
 *   Empty           No card in use. Empty has three modes (SDSlotEmptyMode):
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
 *                   Failed and does not reset again (SDSlotHostCondition).
 *                   Only SDSlotStop ends that, and the module may then create
 *                   a new slot.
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
 *                    (SDSlotFinishLeaving)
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
 * away, its requests fail, and the new card gets a new disk. How each
 * recovery sets the card up, and when the disk fails instead, is decided by
 * the recovery ladder in slot_recovery.c.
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
 * Setup limits. A setup that fails in the bus width or timing part leaves
 * limits for the next setup of the same card. The rules are in
 * slot_recovery.c.
 *
 * Leaving. The steps of Leaving and their order are described in
 * slot_leaving.c.
 *
 * Tuning again. When the host asks for a new tuning
 * (SDHostEventRetuneWanted) in Ready or Checking, the slot marks the card
 * (SDCardWantRetune), and the disk's next chunk tunes before its data
 * command (sectors.c). The event may arrive while a chunk runs, which only
 * changes the mark. The state does not change. In the other states the
 * event is ignored: no card is in use, or card setup runs and tunes anyway.
 * A new tuning that fails fails its chunk, which takes the usual check and
 * recovery, and recovery sets the card up again.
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
 * that the state does not expect (SDSlotIgnoreInput).
 */

#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/sd/disks.h>
#include "mmc_setup.h"
#include <ddk/sd/sd_commands.h>
#include "sd_setup.h"
#include "slot_private.h"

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
// A failure that lowers a setup limit (SDSlotLimitAfterSetupFailure) is not
// counted, so an MMC device that fails at every timing above default still
// gets a try at default timing. These uncounted failures cannot repeat
// without end. Each one lowers a limit, and a limit only goes down. The
// width limit has at most two steps (eight lines to four, four to one), and
// each timing above default can be blocked once. On an MMC device that makes
// at most five uncounted failures: two width steps, and one each for HS400
// with enhanced strobe, HS200 and high speed. On an SD card it makes at most
// seven: one width step, one each for the five SD UHS timings and one for
// high speed. A failed switch to 1.8 V blocks every UHS timing that is still
// open at once, and it can happen only while one of SDR50, DDR50 and SDR104
// is open, because only then does SD setup ask for 1.8 V. So it takes the
// place of at least one of the five, and the count stays within seven. The
// limits only go back up in __ClearCardLimits, which runs when the card is
// removed or left unused, when the slot finds no card, and at the end of
// Leaving.
#define __SETUP_FAILURE_LIMIT 3U

// Without a detect line, a card that is Ready and idle for 1 s gets a CMD13.
// No answer means it was removed, so a removal is noticed within about 1 s.
#define __IDLE_CHECK_US 1000000U

// After a host failure the slot waits 1 s before its one reset. A card that
// is being pulled out has left the slot by then, and a host that fails at
// once again is not reset in a tight loop.
#define __FAILED_RESET_DELAY_US 1000000U

static const char* const g_stateNames[] = {
    [SDSlotStateNew]            = "new",
    [SDSlotStateEmpty]          = "empty",
    [SDSlotStateSettingUp]      = "setting up",
    [SDSlotStateReady]          = "ready",
    [SDSlotStateChecking]       = "checking",
    [SDSlotStateReinitialising] = "reinitialising",
    [SDSlotStateLeaving]        = "leaving",
    [SDSlotStateFailed]         = "failed",
    [SDSlotStateStopped]        = "stopped",
};

_Static_assert(sizeof(g_stateNames) / sizeof(g_stateNames[0]) == SDSlotStateCount,
               "g_stateNames needs exactly one name per SDSlotState value");

static const char* const g_leaveNames[] = {
    [SDSlotLeaveRemoved]         = "card removed",
    [SDSlotLeaveReplaced]        = "card replaced",
    [SDSlotLeaveDiskFailed]      = "card failed",
    [SDSlotLeaveSetupHostFailed] = "host failed during card setup",
    [SDSlotLeaveHostFailed]      = "host failed",
    [SDSlotLeaveStop]            = "slot stopped",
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
    _In_ SDSlot_t*              slot,
    _In_ enum SDSlotCheckReason reason);

static void
__BackToReady(
    _In_ SDSlot_t* slot);

static void
__Recover(
    _In_ SDSlot_t* slot);

static void
__Leave(
    _In_ SDSlot_t*              slot,
    _In_ enum SDSlotLeaveReason reason);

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

void
SDSlotIgnoreInput(
    _In_ const SDSlot_t* slot,
    _In_ const char*     input)
{
    WARNING("SD slot %u: %s in state %s ignored", slot->LogId, input, __StateName(slot));
}

void
SDSlotCancelWork(
    _In_ SDSlot_t* slot,
    _In_ SDWork_t* work)
{
    oserr_t oserr;

    oserr = slot->Host->Operations->CancelWork(slot->Host, work);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        WARNING("SD slot %u: removing a work item failed: %u", slot->LogId, oserr);
    }
}

oserr_t
SDSlotScheduleWork(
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

oserr_t
SDSlotStartTimer(
    _In_ SDSlot_t*   slot,
    _In_ uint32_t    delayUs,
    _In_ const char* name)
{
    SDSlotCancelWork(slot, &slot->Timer);
    return SDSlotScheduleWork(slot, &slot->Timer, delayUs, name);
}

// Moves to a new state. The timer belongs to the old state, so it goes. The
// TRACE line is compiled in only where __TRACE is defined, which this file
// does not do: the idle check of a slot without a detect line changes state
// twice a second (Ready to Checking and back).
static void
__SetState(
    _In_ SDSlot_t*        slot,
    _In_ enum SDSlotState state)
{
    SDSlotCancelWork(slot, &slot->Timer);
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

// Whether the card in the slot failed and stays unused (see SDSlotEmptyMode).
static bool
__CardUnused(
    _In_ const SDSlot_t* slot)
{
    return slot->EmptyMode == SDSlotEmptyCardUnused || slot->EmptyMode == SDSlotEmptyKnownCardUnused;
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
    slot->CardWork = SDSlotCardWorkSetup;
    slot->SetupOptions = *options;
    oserr = SDCardSetupWithOptions(&slot->Card, slot->Host, options, __OnSetupDone, slot);
    if (oserr != OS_EOK) {
        slot->CardWork = SDSlotCardWorkNone;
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
    slot->CardWork = SDSlotCardWorkSetup;
    oserr = MMCSetupWithOptions(&slot->Card, slot->Host, &slot->SetupOptions, __OnSetupDone, slot);
    if (oserr != OS_EOK) {
        slot->CardWork = SDSlotCardWorkNone;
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
        .BlockedTimings = slot->BlockedTimings,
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
    slot->BlockedTimings = 0;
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
    slot->EmptyMode = SDSlotEmptyCardUnused;
}

// The card of the disk failed. It stays unused until it is removed or
// replaced. A slot without a detect line recognises it by its identity.
static void
__LeaveDiskCardUnused(
    _In_ SDSlot_t* slot)
{
    __ClearCardLimits(slot);
    slot->EmptyMode = SDSlotEmptyKnownCardUnused;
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
    slot->HostCondition = SDSlotHostFailedAfterReset;
    __SetState(slot, SDSlotStateFailed);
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
    slot->EmptyMode = SDSlotEmptyProbeNow;
    __EnterEmpty(slot);
}

static void
__OnStart(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case SDSlotStateNew:
            __StartSlot(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "start");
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
        case SDSlotEmptyProbeNow:
            return 0;
        case SDSlotEmptyCardUnused:
        case SDSlotEmptyKnownCardUnused:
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
// that cannot start is logged (SDSlotScheduleWork), and the next card event or
// SDSlotStop moves the slot on.
static void
__EnterEmpty(
    _In_ SDSlot_t* slot)
{
    __SetState(slot, SDSlotStateEmpty);
    if (slot->HasDetectLine && (!slot->CardPresent || __CardUnused(slot))) {
        return;
    }
    (void)SDSlotStartTimer(slot, __ProbeDelay(slot), "probe timer");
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
    if (slot->EmptyMode == SDSlotEmptyProbeNow) {
        slot->EmptyMode = SDSlotEmptyProbeOnSchedule;
    }
    __SetState(slot, SDSlotStateSettingUp);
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
    slot->EmptyMode = SDSlotEmptyProbeNow;

    switch (slot->State) {
        case SDSlotStateEmpty:
            __EnterEmpty(slot);
            return;
        case SDSlotStateSettingUp:
        case SDSlotStateReady:
        case SDSlotStateChecking:
        case SDSlotStateReinitialising:
        case SDSlotStateLeaving:
        case SDSlotStateFailed:
            // The next Empty probes at once: after the running setup, after
            // Leaving (which reads the line again) or after a reset.
            return;
        default:
            SDSlotIgnoreInput(slot, "insertion");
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
    slot->EmptyMode = SDSlotEmptyProbeOnSchedule;

    switch (slot->State) {
        case SDSlotStateEmpty:
            __EnterEmpty(slot);
            return;
        case SDSlotStateSettingUp:
            __CancelSetupOnRemoval(slot);
            return;
        case SDSlotStateReady:
        case SDSlotStateChecking:
        case SDSlotStateReinitialising:
            __Leave(slot, SDSlotLeaveRemoved);
            return;
        case SDSlotStateLeaving:
        case SDSlotStateFailed:
            // Leaving reads the line again when it ends, and a reset does too.
            return;
        default:
            SDSlotIgnoreInput(slot, "removal");
            return;
    }
}

static void
__OnHostFailedEvent(
    _In_ SDSlot_t* slot)
{
    switch (slot->State) {
        case SDSlotStateNew:
        case SDSlotStateStopped:
            SDSlotIgnoreInput(slot, "host failure");
            return;
        default:
            __Leave(slot, SDSlotLeaveHostFailed);
            return;
    }
}

static void
__OnRetuneWanted(
    _In_ SDSlot_t* slot)
{
    switch (slot->State) {
        case SDSlotStateReady:
        case SDSlotStateChecking:
            // The disk's next chunk tunes first (sectors.c). A card without a
            // tuning result stays as it is, for example one at HS400 with
            // enhanced strobe, or one at DDR50 whose tuning failed in setup.
            // The event may arrive while a chunk runs. Only the mark changes
            // here, and the sector layer reads it at the start of a chunk and
            // before it sends a failed read again, so the running command is
            // not disturbed, and a read retried in this chunk tunes first.
            if (SDCardWantRetune(&slot->Card)) {
                TRACE("SD slot %u: the host asks to be tuned again, the next data request tunes first",
                      slot->LogId);
            }
            return;
        case SDSlotStateEmpty:
        case SDSlotStateSettingUp:
        case SDSlotStateReinitialising:
        case SDSlotStateLeaving:
        case SDSlotStateFailed:
            // No card is in use, or card setup runs, which tunes anyway.
            return;
        default:
            SDSlotIgnoreInput(slot, "request to tune again");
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
        case SDHostEventRetuneWanted:
            __OnRetuneWanted(slot);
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
    slot->HostCondition = SDSlotHostWorking;

    // The card that failed is still in a slot without a detect line. It
    // stays unused, and the quiet probe goes on.
    if (slot->EmptyMode == SDSlotEmptyKnownCardUnused && SDCardIsSame(&slot->FailedCard, &slot->Card)) {
        __EnterEmpty(slot);
        return;
    }
    slot->EmptyMode = SDSlotEmptyProbeOnSchedule;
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
        slot->EmptyMode = SDSlotEmptyCardUnused;
    } else if (__CardUnused(slot)) {
        NOTICE("SD slot %u: the failed card is gone", slot->LogId);
        slot->EmptyMode = SDSlotEmptyProbeOnSchedule;
        slot->ProbeCount = 0;
    }
    __EnterEmpty(slot);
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

    // The next setup runs with the lower limit, and the failure is not
    // counted (see __SETUP_FAILURE_LIMIT).
    if (SDSlotLimitAfterSetupFailure(slot, result)) {
        __EnterEmpty(slot);
        return;
    }
    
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
            __Leave(slot, SDSlotLeaveSetupHostFailed);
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
        (void)SDSlotStartTimer(slot, __IDLE_CHECK_US, "idle check timer");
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
    __Leave(slot, SDSlotLeaveDiskFailed);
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
        case SDSlotStateReady:
        case SDSlotStateChecking:
        case SDSlotStateReinitialising:
            if (SDStorageGetRegistration(adapter) == SDStorageNotRegistered) {
                __OnDiskRefused(slot, result);
            }
            return;
        case SDSlotStateLeaving:
            SDSlotContinueLeaving(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "register answer");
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
    SDCardTakeIdentity(&slot->Card, &slot->DiskCard);
    slot->DataClockLimitHz = 0;
    slot->DataClockHz = slot->Card.ClockHz;
    slot->DataTiming = slot->Card.Timing;
    slot->RecoveryCount = 0;
    slot->UnregisterAttempts = 0;
    slot->DestroyWaitedUs = 0;
    __SetState(slot, SDSlotStateReady);

    oserr = SDDisksAdd(&slot->DiskEntry, slot->Disk, slot->StorageId, slot->LogId);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: listing storage device %u failed: %u, the card stays unused",
              slot->LogId, slot->StorageId, oserr);
        __LeaveDiskCardUnused(slot);
        __Leave(slot, SDSlotLeaveDiskFailed);
        return;
    }
    oserr = SDStorageRegister(slot->Disk, __OnRegistered, slot);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: sending register to filed failed: %u, the card stays unused", slot->LogId, oserr);
        __LeaveDiskCardUnused(slot);
        __Leave(slot, SDSlotLeaveDiskFailed);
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
        case SDSlotStateReady:
            SDSlotCancelWork(slot, &slot->Timer);
            return;
        case SDSlotStateChecking:
        case SDSlotStateReinitialising:
        case SDSlotStateLeaving:
            // The disk waits or goes away, and the slot's timer is not the
            // idle check.
            return;
        default:
            SDSlotIgnoreInput(slot, "disk busy");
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
        case SDSlotStateReady:
            __ArmIdleCheck(slot);
            return;
        case SDSlotStateChecking:
        case SDSlotStateReinitialising:
        case SDSlotStateLeaving:
            // __BackToReady arms the check, and Leaving needs none.
            return;
        default:
            SDSlotIgnoreInput(slot, "disk idle");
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
        case SDSlotStateReady:
            slot->ChunkFailure = status;
            (void)SDSlotScheduleWork(slot, &slot->FailureWork, 0, "failure check");
            return;
        default:
            SDSlotIgnoreInput(slot, "chunk failure");
            return;
    }
}

// Ready to Checking, or to Leaving for a card the host reports removed.
static void
__CheckFailedChunk(
    _In_ SDSlot_t* slot)
{
    if (slot->ChunkFailure == OS_ENOENT) {
        __Leave(slot, SDSlotLeaveRemoved);
        return;
    }
    __StartCheck(slot, SDSlotCheckReasonFailedChunk);
}

// FailureWork. Leaving removes it, so it runs only in Ready.
static void
__OnChunkFailure(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case SDSlotStateReady:
            __CheckFailedChunk(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "failure check");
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
    __StartCheck(slot, SDSlotCheckReasonIdle);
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
    __Leave(slot, SDSlotLeaveRemoved);
}

// What the CMD13 answer means in Checking.
static void
__OnCardStatus(
    _In_ SDSlot_t*         slot,
    _In_ const SDResult_t* result)
{
    if (result->Status == OS_ENOENT) {
        __Leave(slot, SDSlotLeaveRemoved);
        return;
    }
    if (SDResultNoAnswer(result)) {
        __OnCardSilent(slot);
        return;
    }
    if (slot->CheckReason == SDSlotCheckReasonIdle && __CardReady(result)) {
        __BackToReady(slot);
        return;
    }
    if (slot->CheckReason == SDSlotCheckReasonIdle) {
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

    slot->CardWork = SDSlotCardWorkNone;
    // Without stop proof the host marks itself failed.
    if (!result->HardwareStopped) {
        __Leave(slot, SDSlotLeaveHostFailed);
        return;
    }
    switch (slot->State) {
        case SDSlotStateChecking:
            __OnCardStatus(slot, result);
            return;
        case SDSlotStateLeaving:
            SDSlotContinueLeaving(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "CMD13 completion");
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
        __Leave(slot, SDSlotLeaveRemoved);
        return;
    }
    if (oserr == OS_EDEVFAULT) {
        __Leave(slot, SDSlotLeaveHostFailed);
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
        case SDSlotStateChecking:
            __OnStatusRefused(slot, oserr);
            return;
        default:
            SDSlotIgnoreInput(slot, "refused CMD13");
            return;
    }
}

// Ready to Checking: CMD13 SEND_STATUS (R1) to the card's address. The disk
// waits meanwhile: paused for an idle check, or holding the failed request.
static void
__StartCheck(
    _In_ SDSlot_t*              slot,
    _In_ enum SDSlotCheckReason reason)
{
    SDRequest_t* request = &slot->Check;
    oserr_t      oserr;

    memset(request, 0, sizeof(*request));
    SDCardPrepareStatus(&slot->Card, request);
    request->Complete = __OnCheckComplete;
    request->CompleteContext = slot;

    __SetState(slot, SDSlotStateChecking);
    slot->CheckReason = reason;
    slot->CardWork = SDSlotCardWorkStatusCheck;
    oserr = slot->Host->Operations->Submit(slot->Host, request);
    if (oserr != OS_EOK) {
        slot->CardWork = SDSlotCardWorkNone;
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

    __SetState(slot, SDSlotStateReady);
    __ArmIdleCheck(slot);
    oserr = SDStorageRecoveryDone(slot->Disk, true);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("SD slot %u: ending the request's wait failed: %u", slot->LogId, oserr);
    }
    SDStorageResume(slot->Disk);
}

/////////////////////////////////////////////////////////////////////////////
// Reinitialising: card setup runs again. The ladder in slot_recovery.c
// decides how.

static void
__OnRecoveryWindowEnd(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case SDSlotStateReady:
        case SDSlotStateChecking:
        case SDSlotStateReinitialising:
            TRACE("SD slot %u: %u recoveries in the last 60 s, counting from zero again",
                  slot->LogId, slot->RecoveryCount);
            slot->RecoveryCount = 0;
            return;
        default:
            SDSlotIgnoreInput(slot, "end of the recovery window");
            return;
    }
}

// Checking or Reinitialising to Reinitialising, or to Leaving when the
// ladder says the disk has failed.
static void
__Recover(
    _In_ SDSlot_t* slot)
{
    SDCardSetupOptions_t options;

    if (!SDSlotClimbLadder(slot)) {
        __LeaveDiskCardUnused(slot);
        __Leave(slot, SDSlotLeaveDiskFailed);
        return;
    }
    options = __SetupOptions(slot, false);
    __SetState(slot, SDSlotStateReinitialising);
    if (__StartSetup(slot, &options) != OS_EOK) {
        __LeaveDiskCardUnused(slot);
        __Leave(slot, SDSlotLeaveDiskFailed);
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
            if (SDCardIsSame(&slot->DiskCard, &slot->Card)) {
                __ContinueSameCard(slot);
                return;
            }
            NOTICE("SD slot %u: another card answered, storage device %u goes away", slot->LogId, slot->StorageId);
            __Leave(slot, SDSlotLeaveReplaced);
            return;
        case SDCardSetupNoCard:
            NOTICE("SD slot %u: no card answered, it was removed", slot->LogId);
            __Leave(slot, SDSlotLeaveRemoved);
            return;
        case SDCardSetupHostFailed:
            // As in __OnFirstSetupDone. The ladder cannot help a host that
            // cannot set any card up.
            __Leave(slot, SDSlotLeaveSetupHostFailed);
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
        (slot->State == SDSlotStateSettingUp || slot->State == SDSlotStateReinitialising)) {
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

    slot->CardWork = SDSlotCardWorkNone;
    // A command without stop proof: the host marks itself failed.
    if (result == SDCardSetupNoStopProof) {
        __Leave(slot, SDSlotLeaveHostFailed);
        return;
    }
    if (__StartMmcAfterSd(slot, card, result)) {
        return;
    }
    switch (slot->State) {
        case SDSlotStateSettingUp:
            __OnFirstSetupDone(slot, result, status);
            return;
        case SDSlotStateReinitialising:
            __OnReinitDone(slot, result);
            return;
        case SDSlotStateLeaving:
            SDSlotContinueLeaving(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "end of card setup");
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Leaving: the way in and the way out. The steps in between are in
// slot_leaving.c.

// Tells the module once per host failure (see SDSlotHostCondition). After
// setup that failed in the host, the sequence runner has logged the step and
// the error as an ERROR, and __Leave names the reason, so no second ERROR line
// is written here.
static void
__ReportHostFailure(
    _In_ SDSlot_t*              slot,
    _In_ enum SDSlotLeaveReason reason)
{
    switch (slot->HostCondition) {
        case SDSlotHostWorking:
            slot->HostCondition = SDSlotHostFailed;
            break;
        case SDSlotHostWorkingAfterReset:
            slot->HostCondition = SDSlotHostFailedAfterReset;
            break;
        default:
            return;
    }
    if (reason == SDSlotLeaveHostFailed) {
        ERROR("SD slot %u: the host has failed, taking the disk away", slot->LogId);
    }
    slot->Callbacks->HostFailed(slot, slot->Context);
}

// Any state to Leaving. A reason that comes up while the slot is already
// leaving replaces the current one when it weighs more. A failed slot only
// leaves for SDSlotStop.
static void
__Leave(
    _In_ SDSlot_t*              slot,
    _In_ enum SDSlotLeaveReason reason)
{
    if (slot->State == SDSlotStateNew || slot->State == SDSlotStateStopped) {
        return;
    }
    if (reason == SDSlotLeaveHostFailed || reason == SDSlotLeaveSetupHostFailed) {
        __ReportHostFailure(slot, reason);
    }
    if (slot->State == SDSlotStateFailed && reason != SDSlotLeaveStop) {
        return;
    }
    if (slot->State == SDSlotStateLeaving) {
        if (reason > slot->LeaveReason) {
            slot->LeaveReason = reason;
        }
        SDSlotContinueLeaving(slot);
        return;
    }

    NOTICE("SD slot %u: leaving state %s, %s", slot->LogId, __StateName(slot), g_leaveNames[reason]);
    slot->LeaveReason = reason;
    __SetState(slot, SDSlotStateLeaving);
    slot->LeavingStep = SDSlotLeavingStopWork;
    SDSlotStopRunningWork(slot);
    slot->LeavingStep = SDSlotLeavingCardWork;
    SDSlotContinueLeaving(slot);
}

// Leaving to Failed. The timer brings the one host reset, except when the
// host failed again after a reset, before any card was ready. Then the slot
// stays Failed until SDSlotStop.
static void
__EnterFailed(
    _In_ SDSlot_t* slot)
{
    __SetState(slot, SDSlotStateFailed);
    if (slot->HostCondition == SDSlotHostFailedAfterReset) {
        NOTICE("SD slot %u: the host failed again after its reset, the slot stays failed until it is stopped",
               slot->LogId);
        return;
    }
    // A reset timer that cannot start is logged (SDSlotScheduleWork). The slot
    // then stays Failed until SDSlotStop.
    (void)SDSlotStartTimer(slot, __FAILED_RESET_DELAY_US, "reset timer");
}

static void
__EnterStopped(
    _In_ SDSlot_t* slot)
{
    oserr_t status = slot->KeptDisks != 0 ? OS_EBUSY : OS_EOK;
    oserr_t oserr;

    __SetState(slot, SDSlotStateStopped);
    SDSlotCancelWork(slot, &slot->StartWork);
    SDSlotCancelWork(slot, &slot->FailureWork);
    SDSlotCancelWork(slot, &slot->RecoveryWindowWork);
    oserr = slot->Host->Operations->SetEventHandler(slot->Host, NULL, NULL);
    if (oserr != OS_EOK) {
        ERROR("SD slot %u: clearing the host event handler failed: %u", slot->LogId, oserr);
    }
    NOTICE("SD slot %u: stopped%s", slot->LogId, status == OS_EOK ? "" : ", DMA memory is kept");
    // The last thing the worker does with the slot: SDSlotDestroy may run in
    // another job as soon as the module has seen this call.
    slot->Callbacks->Stopped(slot, status, slot->Context);
}

void
SDSlotFinishLeaving(
    _In_ SDSlot_t* slot)
{
    slot->RecoveryCount = 0;
    __ClearCardLimits(slot);
    switch (slot->LeaveReason) {
        case SDSlotLeaveRemoved:
        case SDSlotLeaveReplaced:
            // With a detect line, a card that is there now was put in
            // during Leaving and is set up at once.
            slot->ProbeCount = 0;
            slot->EmptyMode = SDSlotEmptyProbeOnSchedule;
            if (slot->HasDetectLine || slot->LeaveReason == SDSlotLeaveReplaced) {
                slot->EmptyMode = SDSlotEmptyProbeNow;
            }
            __RefreshCardPresent(slot);
            __EnterEmpty(slot);
            return;
        case SDSlotLeaveDiskFailed:
            __EnterEmpty(slot);
            return;
        case SDSlotLeaveSetupHostFailed:
        case SDSlotLeaveHostFailed:
            __EnterFailed(slot);
            return;
        default:
            __EnterStopped(slot);
            return;
    }
}

/////////////////////////////////////////////////////////////////////////////
// Failed and Stopped.

// Failed to Empty when the host reset works. A reset that fails leaves the
// slot failed until it is stopped. A reset that works is remembered, so a
// host failure before the next ready card ends the resets (see
// SDSlotHostCondition and __EnterFailed).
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
    slot->HostCondition = SDSlotHostWorkingAfterReset;
    slot->ProbeCount = 0;
    slot->EmptyMode = SDSlotEmptyProbeNow;
    __RefreshCardPresent(slot);
    __EnterEmpty(slot);
}

static void
__OnStop(
    _In_ SDWork_t* work)
{
    SDSlot_t* slot = work->Context;

    switch (slot->State) {
        case SDSlotStateNew:
            __EnterStopped(slot);
            return;
        case SDSlotStateStopped:
            return;
        default:
            __Leave(slot, SDSlotLeaveStop);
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
        case SDSlotStateEmpty:
            __Probe(slot);
            return;
        case SDSlotStateReady:
            __CheckIdle(slot);
            return;
        case SDSlotStateLeaving:
            SDSlotOnLeavingTimer(slot);
            return;
        case SDSlotStateFailed:
            __TryReset(slot);
            return;
        default:
            SDSlotIgnoreInput(slot, "timer");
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
    slot->State = SDSlotStateNew;
    slot->HostCondition = SDSlotHostWorking;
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
    if ((slot->State != SDSlotStateNew && slot->State != SDSlotStateStopped) || slot->KeptDisks != 0) {
        return OS_EBUSY;
    }
    free(slot);
    return OS_EOK;
}
