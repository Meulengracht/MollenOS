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
 * Interrupt of the card. A small fast handler reads which causes happened,
 * switches all of them off and wakes the module loop. This file sets the
 * interrupt up, takes it down, and gives the recorded causes to the service
 * code in process.h, which empties the rings and switches the causes on again.
 * Without an interrupt the driver polls, and the causes are read from the card.
 */

#ifndef __E1000E_INTERRUPT_H__
#define __E1000E_INTERRUPT_H__

#include <ddk/interrupts/pci.h>
#include <os/osdefs.h>
#include <stdatomic.h>
#include <stdbool.h>

#include "registers.h"

DECL_STRUCT(E1000eController);

// Kinds of interrupt the driver asks for, as INTERRUPT_STRATEGY_* bits. MSI
// is a message the card writes to memory, and is tried first. INTx is a line
// that the card can share with other devices. A test image sets this in
// CMakeLists.txt. Zero means that the driver only polls.
#ifndef E1000E_INTERRUPT_MODES
#define E1000E_INTERRUPT_MODES (INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx)
#endif

// Causes the driver enables while the queues run: a received frame, few free
// receive descriptors, a receive error, a lost received frame, a sent frame
// and a link change. Linux enables the same ones except RXO (IMS_ENABLE_MASK).
// The family can add more (E1000eFamily_t.ExtraCauses).
#define E1000E_INTERRUPT_CAUSES \
    (E1000E_ICR_RXT0 | E1000E_ICR_RXDMT0 | E1000E_ICR_RXSEQ | E1000E_ICR_RXO | \
     E1000E_ICR_TXDW | E1000E_ICR_LSC)

/**
 * @brief Memory the fast handler shares with the module. The kernel maps this
 * range for the handler, so it must stay valid until the interrupt is
 * destroyed.
 * Causes holds the E1000E_ICR_* bits the handler has read and the module has
 * not picked up yet. E1000E_ICR_INT_ASSERTED among them says that the handler
 * has switched the causes off. Failures counts register writes and event
 * signals that failed inside the handler. The handler cannot log, so the module
 * reports the count for it. Mode is the INTERRUPT_STRATEGY_* bit of the
 * interrupt. It is set before the handler can run and does not change after.
 */
typedef struct E1000eInterruptShared {
    atomic_uint Causes;
    atomic_uint Failures;
    uint32_t    Mode;
} E1000eInterruptShared_t;

/**
 * Lifetime of the interrupt. A failed destroy keeps the state for another
 * attempt.
 */
enum E1000eInterruptState {
    // There is no interrupt, and the driver polls.
    E1000E_INTERRUPT_NONE,
    // The event descriptor is open and in the I/O set of the module. The rest
    // of the setup may be partial, which Source keeps track of.
    E1000E_INTERRUPT_EVENT_READY,
    // The handler is installed and interrupts are delivered to it.
    E1000E_INTERRUPT_ENABLED
};

/**
 * @brief Interrupt of one controller, protected by the adapter lock.
 * Source is the interrupt in the driver library. Shared is the memory of the
 * fast handler. EventDescriptor is signaled by the handler, and only valid
 * when State is not E1000E_INTERRUPT_NONE.
 */
typedef struct E1000eInterrupt {
    DeviceInterrupt_t         Source;
    E1000eInterruptShared_t   Shared;
    int                       EventDescriptor;
    enum E1000eInterruptState State;
} E1000eInterrupt_t;

/**
 * @brief Fast handler. Runs inside the kernel's interrupt handling, so it must
 * stay short, and it can only reach the resources in its table: the register
 * window (I/O resource 0) and E1000eInterruptShared_t (memory resource 0).
 * Reads ICR, which clears the causes on the card, and switches every cause off.
 * It then passes the causes on through the shared memory and the event.
 * @param interruptTable Kernel functions for register access and event signaling.
 * @param context Resource table prepared for this handler.
 * @return IRQSTATUS_HANDLED, or IRQSTATUS_NOT_HANDLED when the interrupt on an
 *         INTx line came from another device.
 */
__EXTERN irqstatus_t
E1000eFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Set up the interrupt and start delivering it to the module loop. The
 * causes of the card stay off until the queues run. If a step fails, the
 * failure is logged, and whatever was set up is left for
 * E1000eInterruptUnregister.
 * @param controller State with mapped registers and a reset card, protected by
 *                   the adapter lock.
 * @param modes INTERRUPT_STRATEGY_* bits of the kinds to try, MSI before INTx.
 *              Must not be zero.
 * @return OS_EOK, or the error of the step that failed.
 */
__EXTERN oserr_t
E1000eInterruptRegister(
    _InOut_ E1000eController_t* controller,
    _In_    uint32_t            modes);

/**
 * @brief Stop delivery and release the interrupt. Does nothing when nothing
 * was set up. The causes must be off, which they are after a reset. Call it
 * before the registers are unmapped.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK and E1000E_INTERRUPT_NONE. Otherwise the error of the release,
 *         and the call can be repeated.
 */
__EXTERN oserr_t
E1000eInterruptUnregister(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Check if an event of the module's I/O set belongs to the interrupt.
 * @param controller State protected by the adapter lock.
 * @param descriptor Descriptor reported by the I/O set.
 * @return true if it is the event descriptor of this controller.
 */
__EXTERN bool
E1000eInterruptIsEvent(
    _In_ const E1000eController_t* controller,
    _In_ int                       descriptor);

/**
 * @brief Set the event descriptor back to "not signaled" after a wake-up. Call
 * it before E1000eInterruptTakeCauses. A handler that runs in between signals
 * again, so its causes always get a wake-up. A failure is only logged, because
 * the causes are picked up either way.
 * @param controller State with an open event descriptor, protected by the
 *                   adapter lock.
 */
__EXTERN void
E1000eInterruptResetEvent(
    _In_ E1000eController_t* controller);

/**
 * @brief Get the causes that happened since the last call. With an interrupt
 * these are the ones the fast handler recorded, and the card is not read. A
 * read would clear causes the handler has not seen. Without an interrupt they
 * are read from the card, while its queues run and it still answers.
 * Also logs the register writes and event signals that failed in the handler.
 * @param controller State protected by the adapter lock.
 * @return E1000E_ICR_* bits. INT_ASSERTED among them says that the handler has
 *         switched the causes off. All other bits are set when the card did not
 *         answer.
 */
__EXTERN uint32_t
E1000eInterruptTakeCauses(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Switch the causes on. A cause that happened while they were off
 * raises an interrupt at once. Does nothing without an interrupt, or while the
 * queues do not run. A failed write is logged.
 * @param controller State protected by the adapter lock.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eInterruptEnableCauses(
    _In_ E1000eController_t* controller);

#endif //!__E1000E_INTERRUPT_H__
