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
 * The interrupt of a DesignWare I2C controller: the fast handler, its setup and its
 * teardown.
 *
 * The line is the INTx line of the PCI function. It is a level line, and other functions
 * may share it. The fast handler turns every event of the core off (DW_EVENT_MASK), which
 * makes the line go low, and signals an event descriptor. The module then does the work and
 * turns the events on again (engine.c).
 */

#ifndef __DESIGNWARE_I2C_INTERRUPT_H__
#define __DESIGNWARE_I2C_INTERRUPT_H__

#include <ddk/devices/bus.h>
#include <ddk/interrupts/interrupt.h>
#include <os/osdefs.h>
#include <stdatomic.h>

/**
 * @brief Memory that the fast handler shares with the module. The kernel maps it for the
 * handler, so it must stay valid until the interrupt is released. Failures counts register
 * writes and signals that failed in the handler, which can't log.
 */
typedef struct DesignwareInterruptShared {
    atomic_uint Failures;
} DesignwareInterruptShared_t;

/**
 * @brief How far the setup of the interrupt has come.
 */
enum DesignwareInterruptState {
    DESIGNWARE_INTERRUPT_NONE = 0,
    // The event descriptor is open and in the I/O set of the module. The line may be
    // reserved in part, which Source knows.
    DESIGNWARE_INTERRUPT_EVENT_READY,
    // The handler is installed and the line is delivered.
    DESIGNWARE_INTERRUPT_ENABLED
};

// Lines of DesignwareInterruptTakeEvent that are logged once, as bits of
// DesignwareInterrupt_t.Logged. Each could repeat with every interrupt.
#define DESIGNWARE_INTERRUPT_LOGGED_READ    0x1U
#define DESIGNWARE_INTERRUPT_LOGGED_HANDLER 0x2U

/**
 * @brief The interrupt of one controller. The start job sets it up and the teardown job
 * releases it, both without the module lock. DesignwareInterruptTakeEvent only uses
 * EventDescriptor, Shared and Logged, with the lock held.
 */
typedef struct DesignwareInterrupt {
    DeviceInterrupt_t             Source;
    DesignwareInterruptShared_t   Shared;
    int                           EventDescriptor;
    enum DesignwareInterruptState State;
    uint32_t                      Logged;
} DesignwareInterrupt_t;

/**
 * @brief The fast handler. Runs in the kernel's interrupt path. Resource 0 supplies the
 * registers and the shared memory.
 *
 * The kernel asks the handlers of a shared line one after the other and stops at the first
 * one that answers "handled". So the handler looks at the events that are on (DW_EVENTS).
 * The raw events stay set while the module does its work, and with them the handler would
 * take the interrupts of other functions. Linux looks at the raw events, as it asks every
 * handler of the line.
 *
 * @return IRQSTATUS_HANDLED when an event that is on is pending. IRQSTATUS_NOT_HANDLED when
 *         the core is disabled, when none is pending or when the registers read all ones.
 */
__EXTERN irqstatus_t
DesignwareFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Reserve the INTx line of a function, install the fast handler and turn delivery
 * on. The core must be set up with its events off.
 *
 * @param interrupt Zeroed state.
 * @param device    The PCI function. Must stay valid until the interrupt is released.
 * @param name      Name for the log.
 * @param registers The mapped BAR0, given to the handler.
 * @return OS_EOK, or the error of the step that failed. What was set up stays recorded for
 *         DesignwareInterruptRelease.
 */
__EXTERN oserr_t
DesignwareInterruptSetUp(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    BusDevice_t*           device,
    _In_    const char*            name,
    _In_    DeviceIo_t*            registers);

/**
 * @brief Remove the handler, give the line back and close the event descriptor. Does
 * nothing when nothing was set up.
 *
 * @return OS_EOK, or the error of the release. The state stays then, and so must the shared
 *         memory and the registers.
 */
__EXTERN oserr_t
DesignwareInterruptRelease(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    const char*            name);

/**
 * @brief Reset the event descriptor after a signal, and log what failed in the handler.
 * The caller does the work of the interrupt afterwards, so an interrupt that comes from now
 * on signals again.
 */
__EXTERN void
DesignwareInterruptTakeEvent(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    const char*            name);

#endif //!__DESIGNWARE_I2C_INTERRUPT_H__
