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
 * SDHCI engine, interrupt and polled status. A request finds out what the
 * host did from the interrupt status register (SDHCI_INTERRUPT_STATUS).
 * There are two ways to get those bits, and both feed the same completion
 * logic in request.c:
 *
 * - Interrupts, used while the variant reports no write delay for the
 *   current card clock. The fast handler acknowledges the status bits, saves
 *   them in shared memory (SDHCIInterruptShared_t.Pending) and signals an
 *   event. The module's event handler then calls SDHCIInterruptDeferred,
 *   which wakes the worker. The worker takes the bits from Pending itself
 *   (SDHCIInterruptTake). They stay in Pending until then, so there is one
 *   place to look for them.
 * - Polling, used while a write delay applies (BCM2711 at 400 kHz and below).
 *   The signal enable register stays zero, so the line never fires for this
 *   host, and the worker reads and acknowledges the status register itself.
 *
 * Signals are switched on per command: SDHCIInterruptFence and then
 * SDHCIInterruptArm before each command write, and SDHCIInterruptFence again
 * when the request ends. Between requests the signal enable register holds
 * only the watched bits (see Masks below), which are zero on a host without
 * card detect and in polling mode, until a tuning adds the re-tuning event.
 *
 * Masks: the status enable register holds SDHCI_INT_HANDLED plus the
 * watched bits: the card detect bit being watched, and the re-tuning event
 * while it is watched. The signal enable register holds the watched bits at
 * all times, plus SDHCI_INT_HANDLED while a command is armed. Both values
 * are kept in SDHCIInterrupt_t.Masks, so a full reset restores them
 * (SDHCIInterruptRestore). The watched bits pass through the same fast
 * handler and Pending as the request bits, but SDHCIInterruptTake and the
 * fence never take them. Only SDHCIInterruptTakeCardBits and
 * SDHCIInterruptTakeRetuneBit do.
 *
 * Tuning: while a tuning request runs, the request bits are
 * SDHCI_INT_TUNING_BLOCK alone (SDHCIInterruptModeTuning). The status enable
 * register holds only that bit, and the signal enable register holds it
 * while a tuning command is armed and zero otherwise. Card detect changes
 * are not latched meanwhile, see SDHCIInterruptLimitToTuning. Arm, the
 * fence and SDHCIInterruptReadStatus work the same way with the tuning bit.
 * The tuning error bit is never enabled, and the host's re-tuning timer is
 * not used.
 *
 * Re-tuning event: a host that asks for a new tuning with its interrupt
 * (SDHCICapabilities_t.RetuneInterrupt) raises SDHCI_INT_RETUNING. The
 * engine watches that bit only from a tuning that succeeded until the bit
 * arrives or the tuning result is gone. Who switches the watch on and off:
 *
 *   SDHCITuningEnd, after success        on (SDHCIInterruptStartRetuneWatch)
 *   SDHCITuningBegin, before the limit   off (SDHCIInterruptStopRetuneWatch)
 *   SDHCITuningAbort                     stays off
 *   SetBus (SDHCIBusSet)                 off, after the settings are checked
 *   full reset (SDHCIInterruptRestore)   off, the bit leaves the masks
 *   SDHCIEventStop                       off
 *   CMD and DAT line reset               no change, the tuning result stays
 *   the worker takes the bit             off (SDHCITuningProcessRetune)
 *
 * Polling mode has no watch, because the signal enable register must stay
 * zero there. The fast handler takes the bit out of the signal enable
 * register as soon as it sees it (SDHCIFastInterrupt).
 *
 * Setup and teardown: SDHCIControllerStart registers the interrupt
 * (SDHCIInterruptSetup), and SDHCIControllerDestroy releases it
 * (SDHCIInterruptDestroy), see controller.h.
 */

#ifndef __SDHCI_INTERRUPT_H__
#define __SDHCI_INTERRUPT_H__

#include <ddk/interrupts/interrupt.h>
#include <os/osdefs.h>
#include <stdatomic.h>
#include "registers.h"
#include "types.h"

// Status bits the request engine handles: command and transfer complete,
// every command and data error, Auto CMD and ADMA errors, and current limit.
// No buffer ready bits (there is no PIO path) and no card interrupt. Each of
// these bits is write-one-to-clear.
#define SDHCI_INT_HANDLED        (SDHCI_INT_COMMAND_COMPLETE | SDHCI_INT_TRANSFER_COMPLETE | \
                                  SDHCI_INT_COMMAND_ERRORS | SDHCI_INT_DATA_ERRORS |         \
                                  SDHCI_INT_CURRENT_LIMIT)
// The error bits among them.
#define SDHCI_INT_HANDLED_ERRORS (SDHCI_INT_HANDLED & SDHCI_INT_ERROR_MASK)
// Card insertion and removal, handled by card detect (event.h). At most one of
// them is enabled at a time. Both are write-one-to-clear.
#define SDHCI_INT_CARD_DETECT    (SDHCI_INT_CARD_INSERTION | SDHCI_INT_CARD_REMOVAL)
// The only status bit while tuning runs. During tuning the host does not
// signal command complete or transfer complete. It raises Buffer Read Ready
// once it has received the block of a tuning command and checked it (SD Host
// Controller specification 3.00, "Sampling Clock Tuning"). Write-one-to-clear.
#define SDHCI_INT_TUNING_BLOCK   SDHCI_INT_BUFFER_READ_READY

// Longest wait for a running fast handler to return, in microseconds. A
// handler does two reads, one write and one signal, so on hardware it takes
// microseconds. In a virtual machine the host can stop the virtual CPU in the
// middle of a handler. QEMU did this for more than 10 ms with a second QEMU
// on the same host, and the driver then took a working host for failed. The
// limit is far above that. It costs nothing while handlers return, as the
// wait ends as soon as none is running. A handler that has not returned
// after this long points to a kernel fault.
#define SDHCI_HANDLER_DRAIN_TIMEOUT_US 500000U

/**
 * @brief Memory the fast handler shares with the worker.
 *
 * Registered as memory resource 0 of the interrupt. The kernel maps the same
 * memory for the handler, so it must stay valid until the interrupt object is
 * destroyed. Every field is only accessed with atomic operations.
 */
typedef struct SDHCIInterruptShared {
    // SDHCI_INT_* bits the handler has acknowledged and nobody has taken yet.
    atomic_uint Pending;
    // Number of handler calls that have started and not yet returned. The
    // fence waits for this to reach zero before it discards status, and the
    // worker waits for it before a deadline counts.
    atomic_uint Running;
    // Register writes and event signals that failed inside the handler. The
    // handler cannot log, so the deferred path reports the count.
    atomic_uint Failures;
} SDHCIInterruptShared_t;

/**
 * @brief Interrupt enable values the engine writes after every full reset.
 *
 * Both are zero until SDHCIInterruptSetup sets StatusEnable to
 * SDHCI_INT_HANDLED. On a slot with card detect, both then also hold the
 * watched card detect bit (event.h), and SDHCIInterruptSetCardBits keeps
 * them up to date. Both hold SDHCI_INT_RETUNING while the re-tuning event
 * is watched. SignalEnable never holds the request bits: those are
 * switched on per request (SDHCIInterruptArm), and a full reset only runs
 * while no request is accepted. StatusEnable goes to SDHCI_INTERRUPT_ENABLE
 * and SignalEnable to SDHCI_INTERRUPT_SIGNAL, in the 32-bit layout of
 * registers.h.
 */
typedef struct SDHCIInterruptMasks {
    uint32_t StatusEnable;
    uint32_t SignalEnable;
} SDHCIInterruptMasks_t;

/**
 * Whether the interrupt is set up, and whether the request bits are switched
 * on in the signal enable register.
 */
enum SDHCIInterruptState {
    // SDHCIInterruptSetup has not finished, or SDHCIInterruptDestroy has
    // started. No request status is latched, so Submit refuses every request.
    SDHCIInterruptNotSetUp,
    // Set up. The signal enable register holds only the watched bits
    // (Masks.SignalEnable), or zero when nothing is watched.
    SDHCIInterruptDisarmed,
    // Set up, and the signal enable register also holds SDHCI_INT_HANDLED,
    // the request bits (SDHCIInterruptArm).
    SDHCIInterruptArmed
};

/**
 * Which status bits the request engine works with.
 */
enum SDHCIInterruptMode {
    // The enable registers follow Masks, and the request bits are
    // SDHCI_INT_HANDLED.
    SDHCIInterruptModeRequests,
    // A tuning request runs (SDHCIInterruptLimitToTuning). The request bits
    // are SDHCI_INT_TUNING_BLOCK, and no card detect bit is enabled. Masks
    // keeps the values SDHCIInterruptEndTuning writes back.
    SDHCIInterruptModeTuning
};

/**
 * @brief Interrupt state of one controller.
 *
 * Object is valid once SDHCI_STAGE_INTERRUPT (controller.h) is set in the
 * controller stages. Masks, State and Mode are worker only, or used by the
 * setup and teardown job while no worker loop runs.
 */
typedef struct SDHCIInterrupt {
    DeviceInterrupt_t        Object;
    SDHCIInterruptShared_t   Shared;
    // Enable values that a full reset restores.
    SDHCIInterruptMasks_t    Masks;
    enum SDHCIInterruptState State;
    enum SDHCIInterruptMode  Mode;
} SDHCIInterrupt_t;

/**
 * @brief Register the interrupt and turn on the status bits the engine uses.
 *
 * SDHCIControllerStart calls it, before DeviceStart. Order: reserve one
 * vector on a line that may be shared (board hooks with
 * SDHCIBoard_t.SelectInterruptSource choose a firmware source first, and
 * without that hook the bus chooses, so a PCI host gets MSI-X, MSI or INTx),
 * give it the event descriptor, the fast handler, the register window as I/O
 * resource 0 and the shared memory as memory resource 0, then write the
 * status enable register with SDHCI_INT_HANDLED, clear the status register
 * with the same mask, keep the signal enable register at zero, turn card
 * detect on when the slot has it (SDHCICardDetectSetup), and enable
 * delivery. The masks are also stored in SDHCIInterrupt_t.Masks, so every
 * full reset restores them.
 *
 * @param controller Configured, not yet started controller.
 * @param eventDescriptor Event descriptor the fast handler signals. The caller
 *                        creates it and adds it to the module's I/O set. It
 *                        must stay open until SDHCIInterruptDestroy succeeds.
 * @return OS_EOK, OS_EINVALPARAMS when the controller is not configured, is
 *         already started or already has an interrupt, or the error of the
 *         failing step (logged). After a failure, SDHCIControllerDestroy
 *         releases what was set up.
 */
__EXTERN oserr_t
SDHCIInterruptSetup(
    _In_ SDHCIController_t* controller,
    _In_ int                eventDescriptor);

/**
 * @brief Release the interrupt object. Safe to call without an interrupt.
 *
 * DeviceInterruptDestroy waits for a running fast handler before it returns,
 * so the shared memory and the event descriptor may be released once this
 * call succeeds. SDHCIControllerDestroy calls it after the full reset that
 * quiesces the host. A failed destroy keeps the object for another attempt.
 *
 * @param controller Controller in any state.
 * @return OS_EOK, or the error from DeviceInterruptDestroy.
 */
__EXTERN oserr_t
SDHCIInterruptDestroy(
    _In_ SDHCIController_t* controller);

/**
 * @brief Write both enable registers again after a full reset.
 *
 * The full reset cleared the status enable and the signal enable register.
 * This writes Masks.StatusEnable to SDHCI_INTERRUPT_ENABLE and then
 * Masks.SignalEnable to SDHCI_INTERRUPT_SIGNAL. The request bits are not
 * among them, so an armed interrupt goes back to SDHCIInterruptDisarmed
 * first, to match the register the reset cleared. The reset dropped the
 * tuning result, so SDHCI_INT_RETUNING leaves both masks first and the
 * re-tuning watch ends. The mode goes back to
 * SDHCIInterruptModeRequests. The next SDHCIInterruptArm
 * then writes the request bits again. Called by the full reset (bus.c) after
 * the variant has restored its configuration.
 *
 * @param controller Controller that was reset.
 * @return OS_EOK, or the error of a register write.
 */
__EXTERN oserr_t
SDHCIInterruptRestore(
    _In_ SDHCIController_t* controller);

/**
 * @brief The fast interrupt handler.
 *
 * Runs in kernel interrupt context. It may use only the function table and
 * the registered resources: I/O resource 0 is the register window and memory
 * resource 0 is SDHCIInterruptShared_t. It touches only the 32-bit
 * SDHCI_INTERRUPT_STATUS and SDHCI_INTERRUPT_SIGNAL registers. Steps: count
 * itself in Running, read the signal enable and status registers, return
 * IRQSTATUS_NOT_HANDLED when no enabled bit is set (the line can be shared),
 * otherwise acknowledge exactly the observed bits with one write, take
 * SDHCI_INT_RETUNING out of the signal enable register when it is among
 * them (read again, then written), add them to Pending and signal the event.
 * The last step guards against a re-tuning bit that the acknowledge does not
 * clear. See the comment in the handler for the one worker write it can
 * undo, and why the worker puts that value back.
 *
 * Between the acknowledging write and the save into Pending, the bits are in
 * neither the register nor Pending. Only Running shows that the call is still
 * busy. The fence and the deadline check therefore wait for Running to reach
 * zero before they trust what they found (SDHCIInterruptWaitForHandlers).
 * Saving first would open the opposite gap. The worker could take the bits
 * and write the next command, and the late acknowledge would then clear that
 * command's bit.
 *
 * @param interruptTable Kernel functions for register access and signaling.
 * @param context The translated InterruptResourceTable_t.
 * @return IRQSTATUS_HANDLED when an enabled bit was set.
 */
__EXTERN irqstatus_t
SDHCIFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Deferred interrupt processing. The module's event handler calls it
 * after it has read the event descriptor.
 *
 * Reports the failures the fast handler counted and wakes the worker. The
 * saved status bits stay in Shared.Pending, where the worker takes them
 * (SDHCIInterruptTake). Moving them anywhere else would put them, for a
 * moment, in a place that neither the worker's take nor the fence sees, and
 * a bit found late could then be credited to the next command. Any job may
 * call it. It never touches a register.
 *
 * @param controller Controller whose event fired.
 */
__EXTERN void
SDHCIInterruptDeferred(
    _In_ SDHCIController_t* controller);

/**
 * @brief Take every request status bit the fast handler has saved in
 * Shared.Pending, with one atomic operation. These are SDHCI_INT_HANDLED
 * bits, or SDHCI_INT_TUNING_BLOCK while tuning runs. Card detect bits stay
 * saved for SDHCIInterruptTakeCardBits, and the re-tuning event for
 * SDHCIInterruptTakeRetuneBit. Worker only.
 * @param controller Controller to read.
 * @return SDHCI_INT_* bits without SDHCI_INT_CARD_DETECT and
 *         SDHCI_INT_RETUNING, zero when none are saved.
 */
__EXTERN uint32_t
SDHCIInterruptTake(
    _In_ SDHCIController_t* controller);

/**
 * @brief Take the card detect bits the interrupt path has saved. Worker only.
 * @param controller Controller to read.
 * @return SDHCI_INT_CARD_DETECT bits, zero when none are saved.
 */
__EXTERN uint32_t
SDHCIInterruptTakeCardBits(
    _In_ SDHCIController_t* controller);

/**
 * @brief Take the re-tuning event bit (SDHCI_INT_RETUNING) the fast handler
 * has saved. Worker only.
 * @param controller Controller to read.
 * @return true when the bit was saved. It is no longer saved afterwards.
 */
__EXTERN bool
SDHCIInterruptTakeRetuneBit(
    _In_ SDHCIController_t* controller);

/**
 * @brief Whether the re-tuning event is watched: SDHCI_INT_RETUNING is in
 * both masks. Worker only.
 * @param controller Controller to check.
 * @return true from SDHCIInterruptStartRetuneWatch until the watch ends.
 */
__EXTERN bool
SDHCIInterruptWatchesRetune(
    _In_ SDHCIController_t* controller);

/**
 * @brief Start watching the re-tuning event. Worker only.
 *
 * SDHCITuningEnd calls it after a tuning that succeeded, on a host that asks
 * for a new tuning with this interrupt (SDHCICapabilities_t.RetuneInterrupt).
 * Call it in SDHCIInterruptModeRequests, after SDHCIInterruptEndTuning. Does
 * nothing in polling mode (SDHCIInterruptNeedsPolling) and while the
 * interrupt is not set up. Order: add SDHCI_INT_RETUNING to both masks, write
 * the status enable register, so the host latches the event, then the
 * signal enable register, so the event raises the line.
 *
 * @param controller Controller whose host was tuned.
 * @return OS_EOK, or the error of a register write. On failure the masks
 *         hold the bit and the registers may not.
 */
__EXTERN oserr_t
SDHCIInterruptStartRetuneWatch(
    _In_ SDHCIController_t* controller);

/**
 * @brief End the re-tuning watch. Writes nothing when the event is not
 * watched, so it is safe in polling mode. Worker only.
 *
 * Call it between requests, or in SDHCITuningBegin before the enables are
 * limited. Order: remove SDHCI_INT_RETUNING from both masks, write the
 * signal enable register, so the line no longer fires for it, then the
 * status enable register. A bit that a fast handler saved before or during
 * the call stays in Pending. SDHCITuningProcessRetune takes it and drops it,
 * because the watch has ended.
 *
 * @param controller Controller whose tuning result is gone or replaced.
 * @return OS_EOK, or the error of a register write. On failure the masks
 *         no longer hold the bit and the registers may.
 */
__EXTERN oserr_t
SDHCIInterruptStopRetuneWatch(
    _In_ SDHCIController_t* controller);

/**
 * @brief Change the card detect bit that is watched. Worker only.
 *
 * While tuning runs (SDHCIInterruptModeTuning) only the masks change. No
 * register is written and nothing is latched: SDHCIInterruptEndTuning writes
 * the new masks. A watched re-tuning event stays in both masks and both
 * registers.
 *
 * Order, with both masks stored in SDHCIInterrupt_t.Masks first, so the next
 * full reset restores them:
 * 1. Write the signal enable register with the new bit, plus the request bits
 *    while armed and the re-tuning event while it is watched. From here on a
 *    fast handler call never takes a bit of the direction that is no longer
 *    watched.
 * 2. Read the card bits from the status register. This read comes before the
 *    status enable write, because hosts clear the status bit of a direction
 *    whose status enable bit goes to zero (QEMU's model does, and the
 *    standard calls a disabled status masked).
 * 3. Write the status enable register with the new bit.
 * 4. Read the card bits again. A change of the new direction can latch as
 *    soon as step 3 has enabled it.
 * 5. Acknowledge exactly the bits the two reads saw, in one write.
 * A bit that was latched around the change is returned, never dropped: it
 * can be a change that happened just before the old bit was turned off, or a
 * change of the new direction that happened right after it was turned on.
 *
 * @param controller Controller to change.
 * @param bits SDHCI_INT_CARD_INSERTION, SDHCI_INT_CARD_REMOVAL or zero.
 * @param latchedOut Receives the card bits the reads found latched. On
 *                   failure it holds what was read before the failing write,
 *                   so the caller can still note those changes.
 * @return OS_EOK, or the error of a register write.
 */
__EXTERN oserr_t
SDHCIInterruptSetCardBits(
    _In_  SDHCIController_t* controller,
    _In_  uint32_t           bits,
    _Out_ uint32_t*          latchedOut);

/**
 * @brief Read the interrupt status register and acknowledge what it shows.
 *
 * Used by polled completion and by the direct read at a deadline, before the
 * deadline counts. Only the request bits are taken: SDHCI_INT_HANDLED, or
 * SDHCI_INT_TUNING_BLOCK while tuning runs. They are acknowledged with one
 * write of exactly those bits, never with a read-modify-write.
 *
 * @param controller Controller to read.
 * @param bitsOut Receives the bits that were set. Valid on failure too.
 * @return OS_EOK, or the error of the acknowledge write.
 */
__EXTERN oserr_t
SDHCIInterruptReadStatus(
    _In_  SDHCIController_t* controller,
    _Out_ uint32_t*          bitsOut);

/**
 * @brief Whether requests on this controller must complete by polling right
 * now.
 *
 * True while the variant reports a nonzero write delay for the current
 * card clock.
 *
 * @param controller Controller to check.
 * @return true for polled completion.
 */
__EXTERN bool
SDHCIInterruptNeedsPolling(
    _In_ SDHCIController_t* controller);

/**
 * @brief Switch interrupt signals on for the request about to start.
 *
 * Writes SDHCI_INT_HANDLED and the watched bits to the signal enable
 * register, or SDHCI_INT_TUNING_BLOCK alone while tuning runs. Call
 * it only when SDHCIInterruptNeedsPolling returns false, right after a
 * fence.
 *
 * @param controller Controller to arm.
 * @return OS_EOK, or the error of the register write.
 */
__EXTERN oserr_t
SDHCIInterruptArm(
    _In_ SDHCIController_t* controller);

/**
 * @brief Switch the request signals off. Writes nothing when they are off.
 *
 * Writes the signal enable register with only the watched bits (zero when
 * nothing is watched and while tuning runs) and reads it back, so
 * the write has reached the host before the caller goes on. SetBus calls it
 * before a clock change.
 *
 * @param controller Controller to disarm.
 * @return OS_EOK, or the error of the register write.
 */
__EXTERN oserr_t
SDHCIInterruptDisarm(
    _In_ SDHCIController_t* controller);

/**
 * @brief Drop all interrupt state of earlier commands, so nothing they left
 * behind can be credited to the next one. Runs before every command write and
 * when a request ends.
 *
 * Order, and why it matters:
 * 1. Disarm. From here on a new fast handler call sees no request bit enabled
 *    and credits none.
 * 2. Wait until Running is zero. A handler that read the signal enable before
 *    step 1 has then stored its bits in Pending.
 * 3. Clear the request bits in the status register (write-one-to-clear):
 *    SDHCI_INT_HANDLED, or SDHCI_INT_TUNING_BLOCK while tuning runs.
 * 4. Discard the request bits in Pending.
 * The watched bits (card detect and the re-tuning event) are left alone in
 * every step: their signal stays on, their status bits are outside
 * SDHCI_INT_HANDLED, and their saved bits stay saved. A card change or a
 * re-tuning event that arrives during the fence is therefore taken by a
 * later worker step.
 * A software sequence number could not do this, because a late handler cannot
 * tell which command raised the bits it reads. The fence instead makes sure
 * that no such handler and no such bits exist when the next request arms.
 *
 * @param controller Controller to fence.
 * @return OS_EOK, OS_ETIMEOUT when a handler did not return within
 *         SDHCI_HANDLER_DRAIN_TIMEOUT_US, the error of the busy wait in step
 *         2, or a register write error. Every failure is logged, and the
 *         caller marks the controller failed.
 */
__EXTERN oserr_t
SDHCIInterruptFence(
    _In_ SDHCIController_t* controller);

/**
 * @brief Limit the interrupt enables to the tuning bit, for a tuning
 * request. Worker only.
 *
 * Linux's sdhci_start_tuning does the same, with this reason: the standard
 * says that the host raises no status but Buffer Read Ready while it tunes,
 * and enabling only that bit also keeps a host that does not follow the
 * standard from raising others. Call it between two commands, with the
 * request bits off. Order:
 * 1. Mode becomes SDHCIInterruptModeTuning, so the masks stay as they are
 *    and SDHCIInterruptSetCardBits no longer writes the registers.
 * 2. Write zero to the signal enable register. The watched card detect bit
 *    goes off. Arming a tuning command adds SDHCI_INT_TUNING_BLOCK.
 * 3. Read the card detect bits in the status register. The next write makes
 *    the host drop them, as SDHCIInterruptSetCardBits describes.
 * 4. Write SDHCI_INT_TUNING_BLOCK to the status enable register.
 * 5. Put card bits found in step 3 into Shared.Pending, where the next
 *    worker step takes them (SDHCICardDetectProcess), and acknowledge them.
 *
 * From here on the host latches no card change. SDHCIInterruptEndTuning
 * ends that, and SDHCICardDetectRecheck then looks for a change that was
 * missed.
 *
 * @param controller Controller whose tuning starts.
 * @return OS_EOK, or the error of a register write. A failure leaves the
 *         mode at SDHCIInterruptModeTuning, and SDHCIInterruptEndTuning
 *         still restores the registers.
 */
__EXTERN oserr_t
SDHCIInterruptLimitToTuning(
    _In_ SDHCIController_t* controller);

/**
 * @brief Write the interrupt enables back after tuning. Worker only.
 *
 * The counterpart of SDHCIInterruptLimitToTuning, as Linux's
 * sdhci_end_tuning is of sdhci_start_tuning. Mode goes back to
 * SDHCIInterruptModeRequests, then Masks.SignalEnable is written to the
 * signal enable register and Masks.StatusEnable to the status enable
 * register. The request bits stay off until the next SDHCIInterruptArm,
 * so an armed state goes back to SDHCIInterruptDisarmed. A tuning bit that
 * is still latched can no longer raise the line or reach a request: neither
 * enable register holds it and SDHCIInterruptReadStatus no longer takes it.
 * One that a fast handler saves late is discarded by the next fence. Call
 * SDHCICardDetectRecheck afterwards.
 *
 * @param controller Controller whose tuning ended.
 * @return OS_EOK, or the error of a register write.
 */
__EXTERN oserr_t
SDHCIInterruptEndTuning(
    _In_ SDHCIController_t* controller);

/**
 * @brief Wait until no fast handler call is running. Worker only.
 *
 * Reads Shared.Running every SDHCI_REGISTER_POLL_US (access.h) microseconds
 * with a busy wait, for at most SDHCI_HANDLER_DRAIN_TIMEOUT_US. Once Running
 * is zero, every handler call that started before the wait has saved its
 * bits in Pending. Two callers use it:
 * - SDHCIInterruptFence, before it discards status (step 2 above).
 * - The deadline check in request.c, after its direct read of the status
 *   register and before its last SDHCIInterruptTake. A handler counts itself
 *   in Running before it reads the register. So a handler that acknowledged
 *   bits before the worker's read is either still counted, and the wait
 *   covers it, or has saved its bits already, and the take finds them.
 *
 * @param controller Controller whose handler calls are waited for.
 * @return OS_EOK when Running is zero, OS_ETIMEOUT when a handler did not
 *         return within SDHCI_HANDLER_DRAIN_TIMEOUT_US, or the error of the
 *         busy wait. Both failures are logged here. The deadline check logs
 *         one more line that names its command.
 */
__EXTERN oserr_t
SDHCIInterruptWaitForHandlers(
    _In_ SDHCIController_t* controller);

#endif //!__SDHCI_INTERRUPT_H__
