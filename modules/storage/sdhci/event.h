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
 * SDHCI engine, host events and card detect.
 *
 * Host events (SDHostEvent in host.h) wait in a small queue until the worker
 * delivers them. The worker delivers at most one per step, at the end of the
 * step, after the request processing and the work function of that step have
 * returned. So an event never runs inside a request completion, a work
 * function or a host operation, and events arrive in the order they were
 * queued. Card detect below queues the card events. SDHostEventFailed comes
 * from SDHCIEventMarkFailed, and SDHostEventRetuneWanted from the re-tuning
 * step in tuning.h.
 *
 * Card detect runs only on a slot with SDHCI_BOARD_CARD_DETECT (board.h).
 * The life of one card change:
 *
 *   Watch     Only the change that can happen next is enabled: card removal
 *             while a card is present, card insertion while none is. Some
 *             hosts keep these status bits set for as long as the new state
 *             lasts, so enabling the direction that is already true would
 *             keep the shared line asserted. Both the status enable and the
 *             signal enable hold the bit, also between requests.
 *   Collect   The fast handler takes the bit like any other status bit. At
 *             the start of each worker step, SDHCICardDetectProcess moves
 *             card bits out of the saved interrupt bits. The fence and
 *             SDHCIInterruptTake leave them alone, so a change seen during a
 *             request or a fence is never dropped.
 *   Debounce  Card detect interrupts go off, and scheduled work reads the
 *             present state every SDHCI_CARD_DEBOUNCE_POLL_US. The state has
 *             to stay the same for SDHCI_CARD_DEBOUNCE_US. A different reading
 *             starts that wait again. After SDHCI_CARD_DEBOUNCE_LIMIT_US the
 *             state seen then is taken as it is.
 *   Settle    The settled state is compared with the state the card layer
 *             knows, and the events are queued. Then the next direction is
 *             watched, and the present state is read once more. A change in
 *             the short time without a watch starts a new debounce.
 *
 * A removal is never lost. Once a removal is seen while the card layer knows
 * the card as present (RemovalSeen), it is reported, also when a card is back
 * in the slot when the debounce ends. Then SDHostEventCardRemoved and
 * SDHostEventCardInserted are queued in that order. When card detect fails
 * (SDHCICardDetectFailed), a removal seen so far is reported at once. While
 * requests are not allowed (SDHCICardDetectAllowsRequests: RemovalSeen is
 * set, or the card layer knows no card), Submit refuses every request with
 * OS_ENOENT, and the next worker step ends an accepted request as removed. No
 * request can therefore run on a new card before the card layer has heard of
 * the removal.
 *
 * The completion of a removed request comes before SDHostEventCardRemoved.
 * A removal can first be seen inside the debounce work, at the same read that
 * ends the debounce. That work runs after the request processing of its step,
 * so a settle that finds a request accepted while requests are not allowed
 * waits one step: the debounce work is scheduled again with no delay. The
 * request processing of the next step ends the request, and the settle that
 * follows in the same step queues the event.
 *
 * A change is never doubled. Events come from comparing states, never from
 * counting interrupts. SDHostEventCardRemoved is only queued while Present
 * is true and SDHostEventCardInserted only while it is false, and each one
 * flips Present. Two events of the same kind can never follow each other.
 *
 * Changes made during a full reset are not latched by the host, and neither
 * are changes during tuning, which limits the status enable register to the
 * tuning bit (SDHCIInterruptLimitToTuning). After the reset or the tuning
 * has restored the masks, the engine reads the present state and starts a
 * debounce when it differs from the watched state (SDHCICardDetectRecheck).
 * A removal and an insertion that both happen inside the reset or the tuning
 * are not seen. Tuning takes at most the request's DataTimeoutUs, 2 s for
 * the MMC setup.
 *
 * Polling and card detect never run together. Polling needs the signal enable
 * register at zero, and card detect keeps its bit there. Only the PCI board
 * hooks report card detect on the hosts in scope, and the standard variant
 * never reports a write delay. SDHCICardDetectSetup refuses a slot with card detect
 * on a variant with a write delay.
 *
 * Threading: everything here is worker only, except where a function says
 * otherwise.
 */

#ifndef __SDHCI_EVENT_H__
#define __SDHCI_EVENT_H__

#include <os/osdefs.h>
#include <ddk/sd/host.h>
#include "types.h"

// Number of host events that can wait for delivery. The worker delivers one
// per step and asks for the next step at once, so the queue holds at most
// the two events of one card change, one failure and one re-tuning event
// (SDHostEventRetuneWanted, at most one for each tuning that succeeded).
#define SDHCI_EVENT_QUEUE_SIZE        8U

// Time the present state must stay the same before a card change counts, in
// microseconds.
#define SDHCI_CARD_DEBOUNCE_US        200000U
// Time between two present state reads during the debounce, in microseconds.
#define SDHCI_CARD_DEBOUNCE_POLL_US   10000U
// Longest debounce, in microseconds. A detect signal that keeps changing is
// taken as it is when this time has passed since the debounce started.
#define SDHCI_CARD_DEBOUNCE_LIMIT_US  1000000U

/**
 * @brief Event handler and the queue of events not yet delivered.
 *
 * Queue is a ring: First is the oldest event and Count the number waiting.
 */
typedef struct SDHCIEvents {
    SDHostEventFn    Handler;
    void*            Context;
    enum SDHostEvent Queue[SDHCI_EVENT_QUEUE_SIZE];
    uint32_t         First;
    uint32_t         Count;
} SDHCIEvents_t;

/**
 * Card detect states of one slot.
 */
enum SDHCICardDetectState {
    // No card detect: the slot has none, setup has not run, or
    // teardown has stopped it. No card detect bit is enabled.
    SDHCICardDetectOff,
    // One interrupt bit is enabled, chosen from WatchPresent.
    SDHCICardDetectWatching,
    // Card detect interrupts are off and Work reads the present state.
    SDHCICardDetectDebouncing,
    // A card detect interrupt could not be enabled, or the debounce could not
    // be scheduled. Card changes are no longer followed, and the engine has
    // tried to turn the card detect bits off. A removal seen before the
    // failure, or found in card bits that still arrive, is reported at once.
    // Requests follow the same rule as in the other states with card
    // detect: they are refused while the card layer knows no card or a
    // removal waits to be reported. Only SDHCIEventStop leaves this state.
    SDHCICardDetectFailed
};

/**
 * @brief Card detect state of one slot. Worker only.
 *
 * Present is the card state the card layer knows: the state it read with
 * GetCardState when it set its handler, changed by every card event queued
 * since. WatchPresent is the state the enabled interrupt bit was chosen for.
 * The two differ only for a short time, for example when the card layer
 * reads the state while a change is still on its way.
 *
 * The enabled card detect bit follows from State and WatchPresent:
 * SDHCI_INT_CARD_REMOVAL while watching with WatchPresent true,
 * SDHCI_INT_CARD_INSERTION while watching with WatchPresent false, and none
 * in the other states. SDHCIInterrupt_t.Masks holds the same bit.
 */
typedef struct SDHCICardDetect {
    enum SDHCICardDetectState State;
    bool                      Present;
    // A removal was seen while Present was true, and has not been reported.
    bool                      RemovalSeen;
    bool                      WatchPresent;
    // Last presence the debounce read, and when it first read it.
    bool                      LastSample;
    uint64_t                  StableSinceUs;
    // When the debounce started.
    uint64_t                  StartUs;
    // The debounce step. Context points at the controller.
    SDWork_t                  Work;
} SDHCICardDetect_t;

/**
 * @brief Implements SDHostOperations_t.SetEventHandler. See host.h for the
 * contract.
 *
 * Drops every event that has not been delivered yet, because the new handler
 * starts from the card state it reads itself. On a slot with card detect,
 * Present is set to the state GetCardState returns now.
 *
 * @param controller Controller whose events to report.
 * @param handler Function to call, or NULL to clear it.
 * @param context Passed to the handler.
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL controller.
 */
__EXTERN oserr_t
SDHCIEventSetHandler(
    _In_ SDHCIController_t* controller,
    _In_ SDHostEventFn      handler,
    _In_ void*              context);

/**
 * @brief Queue an event for delivery in a later part of the worker step.
 *
 * Nothing is queued while no handler is set. A failure event is not queued
 * twice in a row, because the card layer only needs to hear once that the
 * host takes no more requests.
 *
 * @param controller Controller that reports the event.
 * @param event Event to queue.
 */
__EXTERN void
SDHCIEventQueue(
    _In_ SDHCIController_t* controller,
    _In_ enum SDHostEvent   event);

/**
 * @brief Move the controller to SDHCIHealthFailed (controller.h).
 *
 * Only a change from working to failed has an effect: it logs one ERROR line
 * with the cause and the status, and queues SDHostEventFailed. A controller
 * that has failed already stays as it is, so each failure sends one event.
 * The step that failed has logged its own details before this call.
 *
 * @param controller Controller that failed.
 * @param cause What failed, for the log line, for example "the full reset
 *              failed".
 * @param status Error of the step that failed.
 */
__EXTERN void
SDHCIEventMarkFailed(
    _In_ SDHCIController_t* controller,
    _In_ const char*        cause,
    _In_ oserr_t            status);

/**
 * @brief Move the controller to SDHCIHealthWorking (controller.h).
 *
 * The full reset calls it after it has finished and restored the host. A
 * change from failed to working is logged with one NOTICE line. The card
 * layer learns of it from the next Submit or SetBus that succeeds.
 *
 * @param controller Controller that was reset.
 */
__EXTERN void
SDHCIEventMarkWorking(
    _In_ SDHCIController_t* controller);

/**
 * @brief Whether the controller has failed and takes no work.
 * @param controller Controller to check.
 * @return true while the health is SDHCIHealthFailed.
 */
__EXTERN bool
SDHCIEventHostFailed(
    _In_ SDHCIController_t* controller);

/**
 * @brief Deliver the oldest queued event. Called by SDHCIWorkerRunOnce at
 * the end of each step.
 *
 * @param controller Controller whose event to deliver.
 */
__EXTERN void
SDHCIEventDeliver(
    _In_ SDHCIController_t* controller);

/**
 * @brief Whether events wait for delivery.
 * @param controller Controller to check.
 * @return true when the worker should run its next step at once.
 */
__EXTERN bool
SDHCIEventPending(
    _In_ SDHCIController_t* controller);

/**
 * @brief Stop event delivery and card detect, for teardown.
 *
 * Clears the handler, drops the queue, ends the re-tuning watch
 * (SDHCIInterruptStopRetuneWatch), removes the debounce work and turns the
 * card detect interrupt bits off. Called when the worker loop has ended,
 * so no event can be delivered afterwards. Calling it again does nothing.
 *
 * @param controller Controller whose worker loop has ended.
 */
__EXTERN void
SDHCIEventStop(
    _In_ SDHCIController_t* controller);

/**
 * @brief Read card presence and write protection from the present state
 * register. Implements SDHostOperations_t.GetCardState. Card detect and
 * request.c read the card the same way.
 *
 * A card counts as present only when it is inserted and the detect signal is
 * stable. The register's write protect bit is set when writes are allowed.
 *
 * @param controller Configured controller.
 * @param stateOut Receives SD_SLOT_SWITCH_* bits. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument or an unconfigured
 *         controller, or OS_ENOTSUPPORTED when the slot has no card detect
 *         (SDHCI_BOARD_CARD_DETECT not set).
 */
__EXTERN oserr_t
SDHCICardDetectGetState(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          stateOut);

/**
 * @brief Turn card detect on, if the slot has it. Called by
 * SDHCIInterruptSetup after it has enabled the request status bits.
 *
 * Reads the present state, takes it as Present, and watches the next
 * direction.
 *
 * @param controller Controller whose interrupt is being set up.
 * @return OS_EOK (also without card detect), OS_ENOTSUPPORTED when the
 *         variant reports a write delay (logged), or the error of a register
 *         write.
 */
__EXTERN oserr_t
SDHCICardDetectSetup(
    _In_ SDHCIController_t* controller);

/**
 * @brief Take the card bits the interrupt path saved, and start or extend a
 * debounce when there are any. Called at the start of each worker step.
 *
 * @param controller Controller to process.
 */
__EXTERN void
SDHCICardDetectProcess(
    _In_ SDHCIController_t* controller);

/**
 * @brief Look for a card change that the host did not latch. Called after a
 * full reset, once the interrupt masks are restored, and at the end of
 * tuning, once SDHCIInterruptEndTuning has restored them. In both cases the
 * status enable register did not hold the card detect bit for a while.
 *
 * Reads the present state while a direction is watched, and starts a
 * debounce when it differs from the watched state. A removal found this way
 * counts as seen at once (see RemovalSeen in SDHCICardDetect_t), so requests
 * are refused from then on.
 *
 * @param controller Controller to check.
 */
__EXTERN void
SDHCICardDetectRecheck(
    _In_ SDHCIController_t* controller);

/**
 * @brief Whether a request may run on the card in the slot.
 *
 * Submit refuses a request with OS_ENOENT while this is false, and the
 * request processing ends an accepted request as removed.
 *
 * @param controller Controller to check.
 * @return false on a slot with card detect while the card layer knows no
 *         card, or while a removal waits to be reported. true otherwise, also
 *         on a slot without card detect.
 */
__EXTERN bool
SDHCICardDetectAllowsRequests(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_EVENT_H__
