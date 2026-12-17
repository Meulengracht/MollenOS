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
 * GENI I2C interrupt: the fast handler, its setup and its teardown.
 *
 * The engine's line is a level line: it stays high while an enabled event is
 * pending. The fast handler takes the status, turns every event off
 * (SE_GENI_M_IRQ_EN to zero) and clears what it took, so the line goes low. It then
 * writes the events down and signals an event descriptor. The module moves
 * the bytes in its normal context and turns the events back on while a
 * message still runs (engine.c).
 *
 * Setup comes in two steps. GeniInterruptReserve runs when the controller
 * starts: it opens the event descriptor and reserves the line with the bus,
 * which reads no register. GeniInterruptEnable runs at the first transfer,
 * after the engine's events are off and cleared, as the fast handler reads
 * the engine's registers. So no register is read before the first transfer
 * (I12 of docs/acpi-input-design.md).
 */

#ifndef __GENI_INTERRUPT_H__
#define __GENI_INTERRUPT_H__

#include <ddk/interrupts/interrupt.h>
#include <os/osdefs.h>
#include <stdatomic.h>
#include <stdbool.h>

// Index of the engine's interrupt in the device's _CRS. An engine has one.
#define GENI_INTERRUPT_INDEX 0U

/**
 * @brief Memory the fast handler shares with the module. The kernel makes
 * this range available to the handler, so it must stay valid until the
 * interrupt is destroyed. Events holds the GENI_M_* bits the handler took
 * and the module has not picked up yet. Failures counts register writes and
 * event signals that failed inside the handler, which cannot log.
 */
typedef struct GeniInterruptShared {
    atomic_uint Events;
    atomic_uint Failures;
} GeniInterruptShared_t;

/**
 * @brief How far the interrupt setup has come. A failed teardown keeps the
 * state, so it can be tried again.
 * GENI_INTERRUPT_EVENT_READY: the event descriptor is open and in the
 * module's I/O set. The DDK Source tracks a partial reservation from there.
 * GENI_INTERRUPT_RESERVED: the bus reserved the line, no handler yet.
 * GENI_INTERRUPT_ENABLED: the fast handler is installed and delivery is on.
 */
enum GeniInterruptState {
    GENI_INTERRUPT_NONE,
    GENI_INTERRUPT_EVENT_READY,
    GENI_INTERRUPT_RESERVED,
    GENI_INTERRUPT_ENABLED
};

// Lines of GeniInterruptTakeEvents that are logged once per interrupt, as
// bits of GeniInterrupt_t.Logged. Each could repeat with every event.
#define GENI_INTERRUPT_LOGGED_QUERY   0x1U
#define GENI_INTERRUPT_LOGGED_READ    0x2U
#define GENI_INTERRUPT_LOGGED_HANDLER 0x4U

/**
 * @brief Interrupt resources of one controller. The start job sets it up,
 * the interrupt setup job installs the handler and the teardown job removes
 * it, each without the module lock while no other job uses Source. The event
 * work (GeniInterruptTakeEvents) only uses EventDescriptor, Shared and
 * Logged, under the module lock. Logged holds GENI_INTERRUPT_LOGGED_* bits.
 */
typedef struct GeniInterrupt {
    DeviceInterrupt_t       Source;
    GeniInterruptShared_t   Shared;
    int                     EventDescriptor;
    enum GeniInterruptState State;
    uint32_t                Logged;
} GeniInterrupt_t;

/**
 * @brief Fast handler of an engine. Runs inside the kernel's interrupt
 * handling, so it must stay short. Resource 0 supplies the register range and
 * the shared memory. It takes the whole SE_GENI_M_IRQ_STATUS when an enabled
 * event is pending.
 * @param interruptTable Kernel functions for register access and event signaling.
 * @param context The resource table registered for this handler.
 * @return IRQSTATUS_HANDLED when an enabled event was pending, else
 *         IRQSTATUS_NOT_HANDLED.
 */
__EXTERN irqstatus_t
GeniFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Open the event descriptor and reserve the engine's line with the
 * bus. Reads no register.
 * @param interrupt Zeroed or torn-down interrupt state.
 * @param device    Device the interrupt belongs to.
 * @return OS_EOK, or the error of the step that failed. Partial setup stays
 *         recorded for GeniInterruptRelease.
 */
__EXTERN oserr_t
GeniInterruptReserve(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device);

/**
 * @brief Install the fast handler and turn on delivery. The engine's events
 * must be off and cleared.
 * @param interrupt Reserved interrupt state.
 * @param device    Device the interrupt belongs to.
 * @param registers Mapped register range, given to the fast handler.
 * @return OS_EOK, or the error of the step that failed.
 */
__EXTERN oserr_t
GeniInterruptEnable(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device,
    _In_    DeviceIo_t*      registers);

/**
 * @brief Destroy the interrupt and close the event descriptor. Does nothing
 * when nothing was set up. The engine's events should be off first.
 * @return OS_EOK, or the destroy error. The state is kept on failure, and the
 *         shared memory must then stay valid.
 */
__EXTERN oserr_t
GeniInterruptRelease(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device);

/**
 * @brief Reset the event counter, then take the events the fast handler
 * wrote down. Resetting first means a handler that runs after this point
 * signals again, so its events always get a wake-up. Failures counted by the
 * handler are logged here.
 * @return The GENI_M_* events since the last call.
 */
__EXTERN uint32_t
GeniInterruptTakeEvents(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device);

#endif //!__GENI_INTERRUPT_H__
