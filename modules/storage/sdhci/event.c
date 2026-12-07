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
 * SDHCI engine, host events and card detect. See event.h for the life of a
 * card change and why no change is lost or reported twice.
 *
 * Logging: card changes and delivered events are traced. A failure is logged
 * once, where it is detected, with the device ID.
 */

#define __TRACE
#include <ddk/time.h>
#include <ddk/utils.h>

#include "access.h"
#include "board.h"
#include "controller.h"
#include "event.h"
#include "interrupt.h"
#include "registers.h"
#include "worker.h"

static void __DebounceStep(_In_ SDWork_t* work);
static void __EnterFailed(_In_ SDHCIController_t* controller);

static const char*
__EventName(
    _In_ enum SDHostEvent event)
{
    switch (event) {
        case SDHostEventCardInserted: return "card inserted";
        case SDHostEventCardRemoved: return "card removed";
        case SDHostEventFailed: return "host failed";
        case SDHostEventRetuneWanted: return "re-tune wanted";
        default: return "unknown";
    }
}

// ---------------------------------------------------------------------------
// Event queue
// ---------------------------------------------------------------------------

static void
__DropQueue(
    _In_ SDHCIEvents_t* events)
{
    events->First = 0;
    events->Count = 0;
}

void
SDHCIEventQueue(
    _In_ SDHCIController_t* controller,
    _In_ enum SDHostEvent   event)
{
    SDHCIEvents_t* events = &controller->Events;
    uint32_t       last;

    // Nobody would hear it. The card layer reads the card state itself when
    // it sets its handler, and learns of a failure from Submit.
    if (events->Handler == NULL) {
        return;
    }

    // A failure that comes back before the first one was delivered says
    // nothing new: Submit and SetBus refuse work either way.
    if (event == SDHostEventFailed && events->Count != 0) {
        last = (events->First + events->Count - 1U) % SDHCI_EVENT_QUEUE_SIZE;
        if (events->Queue[last] == SDHostEventFailed) {
            return;
        }
    }

    // The queue is sized for what one card change, one failure and one
    // re-tuning event can produce, so this means the worker stopped
    // stepping.
    if (events->Count == SDHCI_EVENT_QUEUE_SIZE) {
        ERROR("SDHCI %u: host event queue is full, dropping \"%s\"",
            controller->Device->Id, __EventName(event));
        return;
    }
    events->Queue[(events->First + events->Count) % SDHCI_EVENT_QUEUE_SIZE] = event;
    events->Count++;
}

void
SDHCIEventDeliver(
    _In_ SDHCIController_t* controller)
{
    SDHCIEvents_t*   events = &controller->Events;
    enum SDHostEvent event;

    if (events->Count == 0) {
        return;
    }

    // The event leaves the queue before the handler runs, so a handler that
    // causes a new event (a failed Reset, for example) queues behind it.
    event = events->Queue[events->First];
    events->First = (events->First + 1U) % SDHCI_EVENT_QUEUE_SIZE;
    events->Count--;
    if (events->Handler == NULL) {
        return;
    }
    TRACE("SDHCI %u: host event \"%s\"", controller->Device->Id, __EventName(event));
    events->Handler(&controller->Host, event, events->Context);
}

bool
SDHCIEventPending(
    _In_ SDHCIController_t* controller)
{
    return controller->Events.Count != 0;
}

// ---------------------------------------------------------------------------
// Health. The only code that changes or reads SDHCIController_t.Health.
// ---------------------------------------------------------------------------

void
SDHCIEventMarkFailed(
    _In_ SDHCIController_t* controller,
    _In_ const char*        cause,
    _In_ oserr_t            status)
{
    // The failing step has logged its details. Only the change from working
    // to failed is logged and reported, so each failure sends one event.
    if (controller->Health == SDHCIHealthFailed) {
        return;
    }
    controller->Health = SDHCIHealthFailed;
    ERROR("SDHCI %u: controller failed: %s (%u), no work until a full reset succeeds",
        controller->Device->Id, cause, status);
    SDHCIEventQueue(controller, SDHostEventFailed);
}

void
SDHCIEventMarkWorking(
    _In_ SDHCIController_t* controller)
{
    if (controller->Health == SDHCIHealthWorking) {
        return;
    }
    controller->Health = SDHCIHealthWorking;
    NOTICE("SDHCI %u: controller works again after a full reset", controller->Device->Id);
}

bool
SDHCIEventHostFailed(
    _In_ SDHCIController_t* controller)
{
    return controller->Health == SDHCIHealthFailed;
}

// ---------------------------------------------------------------------------
// Card detect
// ---------------------------------------------------------------------------

oserr_t
SDHCICardDetectGetState(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          stateOut)
{
    uint32_t presentState;
    uint32_t state = 0;

    if (controller == NULL || stateOut == NULL || (controller->Stages & SDHCI_STAGE_CONFIGURED) == 0) {
        return OS_EINVALPARAMS;
    }
    if ((controller->BoardValues.Flags & SDHCI_BOARD_CARD_DETECT) == 0) {
        return OS_ENOTSUPPORTED;
    }

    // A card counts as present only once the detect signal is stable, so a
    // card that is still being pushed in is not probed yet. The write
    // protect bit reads 1 when writes are allowed.
    presentState = SDHCIRead32(controller, SDHCI_PRESENT_STATE);
    if ((presentState & SDHCI_PRESENT_CARD_INSERTED) != 0 && (presentState & SDHCI_PRESENT_CARD_STABLE) != 0) {
        state |= SD_SLOT_SWITCH_CARD_PRESENT;
        if ((controller->Host.Limits.Flags & SD_HOST_FLAG_WRITE_PROTECT) != 0 &&
            (presentState & SDHCI_PRESENT_WRITE_ENABLED) == 0) {
            state |= SD_SLOT_SWITCH_WRITE_PROTECTED;
        }
    }
    *stateOut = state;
    return OS_EOK;
}

static oserr_t
__ReadPresence(
    _In_  SDHCIController_t* controller,
    _Out_ bool*              presentOut)
{
    uint32_t state;
    oserr_t  status;

    // The same reading GetCardState gives the card layer: inserted and
    // stable. Using one definition keeps the debounce and the card layer in
    // agreement.
    *presentOut = false;
    status = SDHCICardDetectGetState(controller, &state);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reading the card state for card detect failed: %u", controller->Device->Id, status);
        return status;
    }
    *presentOut = (state & SD_SLOT_SWITCH_CARD_PRESENT) != 0;
    return OS_EOK;
}

static void
__NoteBits(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           bits)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;

    // A removal latched by the host is a removal, even when the card is back
    // before anyone reads the present state.
    if ((bits & SDHCI_INT_CARD_REMOVAL) != 0 && cardDetect->Present) {
        cardDetect->RemovalSeen = true;
    }
}

static void
__NoteSample(
    _In_ SDHCIController_t* controller,
    _In_ bool               present)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;

    if (!present && cardDetect->Present) {
        cardDetect->RemovalSeen = true;
    }
}

static void
__ScheduleDebounceStep(
    _In_ SDHCIController_t* controller,
    _In_ uint64_t           nowUs)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint64_t           dueUs;
    oserr_t            status;

    // The next read is due after the poll interval, or earlier when the
    // stable time or the limit ends first. That makes the settle time exact.
    dueUs = nowUs + SDHCI_CARD_DEBOUNCE_POLL_US;
    if (cardDetect->StableSinceUs + SDHCI_CARD_DEBOUNCE_US < dueUs) {
        dueUs = cardDetect->StableSinceUs + SDHCI_CARD_DEBOUNCE_US;
    }
    if (cardDetect->StartUs + SDHCI_CARD_DEBOUNCE_LIMIT_US < dueUs) {
        dueUs = cardDetect->StartUs + SDHCI_CARD_DEBOUNCE_LIMIT_US;
    }
    if (dueUs < nowUs) {
        dueUs = nowUs;
    }

    status = SDHCIWorkSchedule(controller, &cardDetect->Work, (uint32_t)(dueUs - nowUs));
    if (status != OS_EOK) {
        ERROR("SDHCI %u: scheduling the card detect debounce failed, card changes are no longer followed: %u",
            controller->Device->Id, status);
        __EnterFailed(controller);
    }
}

static void
__StartDebounce(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint32_t           latched;
    uint64_t           nowUs;
    bool               present;
    oserr_t            status;

    nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    cardDetect->State = SDHCICardDetectDebouncing;
    cardDetect->StartUs = nowUs;

    // Card detect interrupts go off while the present state is read by
    // polling, so a bouncing detect signal cannot keep the shared line busy.
    // A bit latched just before is still a change and is noted.
    status = SDHCIInterruptSetCardBits(controller, 0, &latched);
    if (status != OS_EOK) {
        WARNING("SDHCI %u: turning card detect interrupts off failed: %u, the debounce reads the "
            "present state anyway", controller->Device->Id, status);
    }
    __NoteBits(controller, latched);

    // The first read starts the stable time. It comes after the interrupts
    // went off, so every change from here on is seen by a read.
    status = __ReadPresence(controller, &present);
    if (status != OS_EOK) {
        present = cardDetect->WatchPresent;
    }
    __NoteSample(controller, present);
    cardDetect->LastSample = present;
    cardDetect->StableSinceUs = nowUs;
    __ScheduleDebounceStep(controller, nowUs);
}

static oserr_t
__Watch(
    _In_ SDHCIController_t* controller,
    _In_ bool               present)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint32_t           watchBit;
    uint32_t           latched;
    bool               now;
    oserr_t            status;

    // Watch only the change that can happen next, see event.h. The state
    // says watching only once the bit is enabled.
    watchBit = present ? SDHCI_INT_CARD_REMOVAL : SDHCI_INT_CARD_INSERTION;
    status = SDHCIInterruptSetCardBits(controller, watchBit, &latched);
    __NoteBits(controller, latched);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: enabling the card detect interrupt failed, card changes are no longer followed: %u",
            controller->Device->Id, status);
        __EnterFailed(controller);
        return status;
    }
    cardDetect->State = SDHCICardDetectWatching;
    cardDetect->WatchPresent = present;

    // A bit of the new direction means the card changed right after the
    // watch started.
    if (latched != 0) {
        __StartDebounce(controller);
        return OS_EOK;
    }

    // Between the last read and the new watch, nothing latched a change.
    // One more read closes that gap. A failed read is logged by
    // __ReadPresence, and the watch stays on.
    status = __ReadPresence(controller, &now);
    if (status != OS_EOK) {
        return status;
    }
    if (now != present) {
        __StartDebounce(controller);
    }
    return OS_EOK;
}

static void
__Report(
    _In_ SDHCIController_t* controller,
    _In_ bool               present)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;

    // Present always flips with the event, so the next event of a slot is
    // always the other kind.
    cardDetect->Present = present;
    TRACE("SDHCI %u: card %s", controller->Device->Id, present ? "inserted" : "removed");
    SDHCIEventQueue(controller, present ? SDHostEventCardInserted : SDHostEventCardRemoved);
}

static void
__ReportPendingRemoval(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;

    // A removal is reported even when a card is back in the slot, because it
    // may be another card. Requests stay refused until then, because
    // RemovalSeen is set, and afterwards, because Present is false.
    if (cardDetect->Present && cardDetect->RemovalSeen) {
        __Report(controller, false);
    }
    cardDetect->RemovalSeen = false;
}

static void
__Settle(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    bool               present = cardDetect->LastSample;
    oserr_t            status;

    // The completion of an accepted request comes before a removal event.
    // Requests that are not allowed are ended by the request processing,
    // which runs before the work of the next step. So the settle waits for
    // that step. The state stays SDHCICardDetectDebouncing meanwhile.
    if (controller->Request.Active != NULL && !SDHCICardDetectAllowsRequests(controller)) {
        status = SDHCIWorkSchedule(controller, &cardDetect->Work, 0);
        if (status == OS_EOK) {
            return;
        }
        ERROR("SDHCI %u: postponing the card detect settle failed, settling now: %u",
            controller->Device->Id, status);
    }

    // A card that is back after a removal follows as its own event.
    __ReportPendingRemoval(controller);
    if (present != cardDetect->Present) {
        __Report(controller, present);
    }

    // __Watch logs its own failures, and leaves the state that follows
    // from them.
    status = __Watch(controller, present);
    if (status != OS_EOK) {
        TRACE("SDHCI %u: the watch after a debounce did not start completely: %u",
            controller->Device->Id, status);
    }
}

static void
__DebounceStep(
    _In_ SDWork_t* work)
{
    SDHCIController_t* controller = work->Context;
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint64_t           nowUs;
    bool               present;
    oserr_t            status;

    if (cardDetect->State != SDHCICardDetectDebouncing) {
        return;
    }

    // Any reading other than the last one starts the stable time again. A
    // failed read counts as no change, and the limit still ends the wait.
    nowUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    status = __ReadPresence(controller, &present);
    if (status == OS_EOK && present != cardDetect->LastSample) {
        cardDetect->LastSample = present;
        cardDetect->StableSinceUs = nowUs;
    }
    __NoteSample(controller, cardDetect->LastSample);

    if (nowUs - cardDetect->StableSinceUs >= SDHCI_CARD_DEBOUNCE_US) {
        __Settle(controller);
        return;
    }
    if (nowUs - cardDetect->StartUs >= SDHCI_CARD_DEBOUNCE_LIMIT_US) {
        WARNING("SDHCI %u: card detect signal not stable after %u us, taking the card as %s",
            controller->Device->Id, SDHCI_CARD_DEBOUNCE_LIMIT_US,
            cardDetect->LastSample ? "present" : "absent");
        __Settle(controller);
        return;
    }
    __ScheduleDebounceStep(controller, nowUs);
}

static void
__EnterFailed(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint32_t           latched;
    oserr_t            status;

    // Card detect can no longer follow the slot. The watched bit is turned
    // off, so a change cannot keep the shared line busy with nobody taking
    // it. A bit latched before that is still a change and is noted. The
    // caller has logged why card detect failed. Without a debounce to end,
    // a removal seen so far is reported at once.
    cardDetect->State = SDHCICardDetectFailed;
    status = SDHCIInterruptSetCardBits(controller, 0, &latched);
    __NoteBits(controller, latched);
    if (status != OS_EOK) {
        WARNING("SDHCI %u: turning card detect interrupts off after the failure failed: %u",
            controller->Device->Id, status);
    }
    __ReportPendingRemoval(controller);
}

oserr_t
SDHCICardDetectSetup(
    _In_ SDHCIController_t* controller)
{
    const SDHCIVariant_t* variant = controller->Variant;
    SDHCICardDetect_t*    cardDetect = &controller->CardDetect;
    bool                  present;
    oserr_t               status;

    if ((controller->BoardValues.Flags & SDHCI_BOARD_CARD_DETECT) == 0) {
        return OS_EOK;
    }

    // Card detect keeps its bit in the signal enable register between
    // requests, and the fast handler writes the status register for it.
    // Neither is allowed while a write delay applies, so a slot with card
    // detect on a variant with a delay is refused. The slowest clock and the
    // stopped clock are where a delay would show.
    if (variant->WriteDelayUs(controller, 0) != 0 ||
        variant->WriteDelayUs(controller, controller->Host.Limits.MinimumClockHz) != 0) {
        ERROR("SDHCI %u: the %s slot has card detect and the %s variant a register write delay, "
            "which the engine does not support together", controller->Device->Id, controller->Board->Name,
            variant->Name);
        return OS_ENOTSUPPORTED;
    }

    status = __ReadPresence(controller, &present);
    if (status != OS_EOK) {
        return status;
    }
    cardDetect->Work.Function = __DebounceStep;
    cardDetect->Work.Context = controller;
    cardDetect->Present = present;
    cardDetect->RemovalSeen = false;
    TRACE("SDHCI %u: card detect on, card %s", controller->Device->Id, present ? "present" : "absent");
    return __Watch(controller, present);
}

void
SDHCICardDetectProcess(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint32_t           bits;

    if (cardDetect->State == SDHCICardDetectOff) {
        return;
    }
    bits = SDHCIInterruptTakeCardBits(controller);
    if (bits == 0) {
        return;
    }

    __NoteBits(controller, bits);
    if (cardDetect->State == SDHCICardDetectFailed) {
        // A bit from before the failure, or from an interrupt bit that could
        // not be turned off. No debounce runs any more, so a removal is
        // reported now.
        __ReportPendingRemoval(controller);
        return;
    }
    if (cardDetect->State == SDHCICardDetectDebouncing) {
        // A bit from a handler call that started before the interrupts went
        // off. It is another change, so the stable time starts again.
        cardDetect->StableSinceUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
        return;
    }
    __StartDebounce(controller);
}

void
SDHCICardDetectRecheck(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    bool               present;
    oserr_t            status;

    // During a debounce the reads see every change anyway.
    if (cardDetect->State != SDHCICardDetectWatching) {
        return;
    }
    status = __ReadPresence(controller, &present);
    if (status != OS_EOK) {
        return;
    }
    if (present != cardDetect->WatchPresent) {
        __StartDebounce(controller);
    }
}

bool
SDHCICardDetectAllowsRequests(
    _In_ SDHCIController_t* controller)
{
    const SDHCICardDetect_t* cardDetect = &controller->CardDetect;

    return cardDetect->State == SDHCICardDetectOff || (cardDetect->Present && !cardDetect->RemovalSeen);
}

// ---------------------------------------------------------------------------
// Handler and teardown
// ---------------------------------------------------------------------------

oserr_t
SDHCIEventSetHandler(
    _In_ SDHCIController_t* controller,
    _In_ SDHostEventFn      handler,
    _In_ void*              context)
{
    SDHCICardDetect_t* cardDetect;
    bool               present;
    oserr_t            status;

    if (controller == NULL) {
        return OS_EINVALPARAMS;
    }
    cardDetect = &controller->CardDetect;

    // Queued events were meant for the old handler. The new one reads the
    // card state itself, right after this call, so events report changes
    // from that state.
    controller->Events.Handler = handler;
    controller->Events.Context = context;
    __DropQueue(&controller->Events);
    if (cardDetect->State == SDHCICardDetectOff) {
        return OS_EOK;
    }

    // A removal that waits to be reported stays: the card the card layer
    // reads now can be a different one.
    status = __ReadPresence(controller, &present);
    if (status != OS_EOK) {
        return OS_EOK;
    }
    cardDetect->Present = present;
    return OS_EOK;
}

void
SDHCIEventStop(
    _In_ SDHCIController_t* controller)
{
    SDHCICardDetect_t* cardDetect = &controller->CardDetect;
    uint32_t           latched;
    oserr_t            status;

    controller->Events.Handler = NULL;
    controller->Events.Context = NULL;
    __DropQueue(&controller->Events);

    // Nobody takes a re-tuning event any more either, so it must not raise
    // the line.
    status = SDHCIInterruptStopRetuneWatch(controller);
    if (status != OS_EOK) {
        WARNING("SDHCI %u: turning the re-tuning event off failed: %u", controller->Device->Id, status);
    }
    if (cardDetect->State == SDHCICardDetectOff) {
        return;
    }

    // The worker loop has ended, so the debounce step is not running. It is
    // removed when it is still scheduled. OS_ENOENT means it was not.
    if (cardDetect->State == SDHCICardDetectDebouncing) {
        status = SDHCIWorkCancel(controller, &cardDetect->Work);
        if (status != OS_EOK) {
            TRACE("SDHCI %u: card detect debounce was not scheduled: %u", controller->Device->Id, status);
        }
    }
    cardDetect->State = SDHCICardDetectOff;

    // Nothing takes card bits any more, so they must not raise the line.
    status = SDHCIInterruptSetCardBits(controller, 0, &latched);
    if (status != OS_EOK) {
        WARNING("SDHCI %u: turning card detect interrupts off failed: %u", controller->Device->Id, status);
    }
}
