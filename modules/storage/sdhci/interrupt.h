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
 * only the card detect bit (event.h), which is zero on a host without card
 * detect and in polling mode.
 *
 * Masks: the status enable register holds SDHCI_INT_HANDLED plus the card
 * detect bit being watched. The signal enable register holds that card detect
 * bit at all times, plus SDHCI_INT_HANDLED while a command is armed. Both
 * values are kept in SDHCIInterrupt_t.Masks, so a full reset restores them
 * (SDHCIInterruptRestore). Card bits pass through the same fast handler and
 * Pending as the request bits, but SDHCIInterruptTake and the fence never
 * take them. Only SDHCIInterruptTakeCardBits does.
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
 * them up to date. SignalEnable never holds the request bits: those are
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
    // Set up. The signal enable register holds only the watched card detect
    // bit (Masks.SignalEnable), or zero without card detect.
    SDHCIInterruptDisarmed,
    // Set up, and the signal enable register also holds SDHCI_INT_HANDLED,
    // the request bits (SDHCIInterruptArm).
    SDHCIInterruptArmed
};

/**
 * @brief Interrupt state of one controller.
 *
 * Object is valid once SDHCI_STAGE_INTERRUPT (controller.h) is set in the
 * controller stages. Masks and State are worker only, or used by the setup
 * and teardown job while no worker loop runs.
 */
typedef struct SDHCIInterrupt {
    DeviceInterrupt_t        Object;
    SDHCIInterruptShared_t   Shared;
    // Enable values that a full reset restores.
    SDHCIInterruptMasks_t    Masks;
    enum SDHCIInterruptState State;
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
 * first, to match the register the reset cleared. The next SDHCIInterruptArm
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
 * otherwise acknowledge exactly the observed bits with one write, add them to
 * Pending and signal the event.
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
 * Shared.Pending, with one atomic operation. Card detect bits stay saved for
 * SDHCIInterruptTakeCardBits. Worker only.
 * @param controller Controller to read.
 * @return SDHCI_INT_* bits without SDHCI_INT_CARD_DETECT, zero when none are
 *         saved.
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
 * @brief Change the card detect bit that is watched. Worker only.
 *
 * Order, with both masks stored in SDHCIInterrupt_t.Masks first, so the next
 * full reset restores them:
 * 1. Write the signal enable register with the new bit, plus the request bits
 *    while armed. From here on a fast handler call never takes a bit of the
 *    direction that is no longer watched.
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
 * deadline counts. Only SDHCI_INT_HANDLED bits are taken. They are
 * acknowledged with one write of exactly those bits, never with a
 * read-modify-write.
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
 * Writes SDHCI_INT_HANDLED and the watched card detect bit to the signal
 * enable register. Call it only when SDHCIInterruptNeedsPolling returns
 * false, right after a fence.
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
 * Writes the signal enable register with only the watched card detect bit
 * (zero without card detect) and reads it back, so the write has reached the
 * host before the caller goes on. SetBus calls it before a clock change.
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
 * 3. Clear the status register with SDHCI_INT_HANDLED (write-one-to-clear).
 * 4. Discard the request bits in Pending.
 * Card detect is left alone in every step: its signal stays on, its status
 * bits are outside SDHCI_INT_HANDLED, and its saved bits stay saved. A card
 * change that arrives during the fence is therefore taken by the next worker
 * step.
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
