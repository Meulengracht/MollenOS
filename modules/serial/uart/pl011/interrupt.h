/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * PL011 interrupt: the fast handler, its setup and its teardown. The fast
 * handler turns every cause off (IMSC to zero), writes down which causes were
 * active and signals an event. The module then moves the bytes and turns the
 * wanted causes back on, in its normal context (port.c).
 */

#ifndef __PL011_INTERRUPT_H__
#define __PL011_INTERRUPT_H__

#include <ddk/interrupts/interrupt.h>
#include <os/osdefs.h>
#include <stdatomic.h>
#include <stdbool.h>

// Index of the port's interrupt in the firmware description. A PL011 has one.
#define PL011_INTERRUPT_INDEX 0U

/**
 * @brief Memory the fast handler shares with the module. The kernel makes
 * this range available to the handler, so it must stay valid until the
 * interrupt is destroyed. Causes holds the PL011_INT_* bits the handler saw
 * and the module has not picked up yet. Failures counts register writes and
 * event signals that failed inside the handler, which cannot log.
 */
typedef struct Pl011InterruptShared {
    atomic_uint Causes;
    atomic_uint Failures;
} Pl011InterruptShared_t;

/**
 * @brief How far the interrupt setup has come.
 * PL011_INTERRUPT_EVENT_READY means the event descriptor is open and in the
 * module's I/O set. The DDK Source tracks any partial handler setup from
 * there. PL011_INTERRUPT_ENABLED follows successful delivery setup. A failed
 * teardown keeps the state, so it can be tried again.
 */
enum Pl011InterruptState {
    PL011_INTERRUPT_NONE,
    PL011_INTERRUPT_EVENT_READY,
    PL011_INTERRUPT_ENABLED
};

/**
 * @brief Interrupt resources of one port, protected by the port lock.
 */
typedef struct Pl011Interrupt {
    DeviceInterrupt_t        Source;
    Pl011InterruptShared_t   Shared;
    int                      EventDescriptor;
    enum Pl011InterruptState State;
} Pl011Interrupt_t;

/**
 * @brief Fast handler of a port. Runs inside the kernel's interrupt handling,
 * so it must stay short. Resource 0 supplies the register window and the
 * shared memory.
 * @param interruptTable Kernel functions for register access and event signaling.
 * @param context The resource table registered for this handler.
 * @return IRQSTATUS_HANDLED when a cause was active, else IRQSTATUS_NOT_HANDLED.
 */
__EXTERN irqstatus_t
Pl011FastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Open the event descriptor, reserve the port's interrupt source,
 * install the fast handler and turn on delivery. The port's causes must be
 * masked, so turning on delivery cannot raise an interrupt yet.
 * @param interrupt Zeroed or torn-down interrupt state of the port.
 * @param device Device the interrupt belongs to.
 * @param registers Mapped register window, given to the fast handler.
 * @return OS_EOK, or the error of the step that failed. Partial setup stays
 *         recorded for Pl011InterruptUnregister.
 */
__EXTERN oserr_t
Pl011InterruptRegister(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device,
    _In_    DeviceIo_t*       registers);

/**
 * @brief Destroy the interrupt and close the event descriptor. The port's
 * causes should be masked first. Does nothing when nothing was set up.
 * @param interrupt Interrupt state of the port.
 * @param device Device the interrupt belongs to, for the log.
 * @return OS_EOK, or the destroy error. The state is kept on failure, and
 *         the shared memory must then stay valid.
 */
__EXTERN oserr_t
Pl011InterruptUnregister(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device);

/**
 * @brief Check whether an I/O set event belongs to this interrupt.
 */
__EXTERN bool
Pl011InterruptIsEvent(
    _In_ const Pl011Interrupt_t* interrupt,
    _In_ int                     descriptor);

/**
 * @brief Reset the event counter, then take the causes the fast handler
 * wrote down. Resetting first means a handler that runs after this point
 * signals again, so its causes always get a wake-up. Failures counted by the
 * handler are logged here.
 * @param interrupt Interrupt state of the port.
 * @param device Device the interrupt belongs to, for the log.
 * @return The PL011_INT_* causes since the last call.
 */
__EXTERN uint32_t
Pl011InterruptTakeCauses(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device);

#endif //!__PL011_INTERRUPT_H__
