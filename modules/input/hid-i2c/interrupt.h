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
 * I2C HID interrupt: the fast handler, the check of the line's trigger, and
 * the setup and teardown of the line.
 *
 * The device holds its pin asserted until every report has been read, and only
 * an I2C read can make it let go. A fast handler can't do an I2C read. So the
 * fast handler touches no device. It counts the interrupt and signals an event
 * descriptor, and the worker reads the device (I10 of docs/acpi-input-design.md).
 * What the worker does depends on the trigger of the line:
 *
 *   Edge line   The line fires once when the pin gets asserted. The worker
 *               reads reports until the device answers "no report" (protocol.c),
 *               as no new edge comes before that. An edge that comes while the
 *               worker still reads is latched by the interrupt controller, the
 *               handler runs and the worker reads once more afterwards.
 *   Level line  The line fires as long as the pin is asserted. It is reserved as
 *               a one-shot line (docs/interrupt-oneshot-design.md): the kernel
 *               masks it at each interrupt and keeps it masked. The worker reads
 *               one report and then tells the kernel that it is done
 *               (I2CHidInterruptDone), which unmasks the line. A device with
 *               another report fires the line again.
 *
 * The bus gives the line of a GpioInt pin as an edge line. An Interrupt
 * descriptor can have either trigger.
 */

#ifndef __I2C_HID_INTERRUPT_H__
#define __I2C_HID_INTERRUPT_H__

#include <ddk/interrupts/interrupt.h>
#include <os/osdefs.h>
#include <stdatomic.h>
#include <stdbool.h>

/**
 * @brief Memory the fast handler shares with the module. The kernel maps it
 * for the handler, so it must stay valid until the interrupt is destroyed.
 * Interrupts counts the interrupts the module has not taken yet. Failures
 * counts event signals that failed in the handler, which cannot log.
 */
typedef struct I2CHidInterruptShared {
    atomic_uint Interrupts;
    atomic_uint Failures;
} I2CHidInterruptShared_t;

/**
 * @brief How far the interrupt setup has come. A failed teardown keeps the
 * state, so it can be tried again.
 * I2C_HID_INTERRUPT_EVENT_READY: the event descriptor is open and in the
 * module's I/O set. The DDK Source tracks a partial reservation from there,
 * and a destroyed interrupt returns here until it is detached.
 * I2C_HID_INTERRUPT_ENABLED: the fast handler is installed and delivery is on.
 */
enum I2CHidInterruptState {
    I2C_HID_INTERRUPT_NONE,
    I2C_HID_INTERRUPT_EVENT_READY,
    I2C_HID_INTERRUPT_ENABLED
};

/**
 * @brief Whether a failure of the event descriptor work has been logged.
 * Only the first is, as the work runs once per interrupt.
 */
enum I2CHidEventLog {
    I2C_HID_EVENT_NOT_LOGGED,
    I2C_HID_EVENT_LOGGED
};

/**
 * @brief The trigger of a device's line, as the bus describes it.
 */
enum I2CHidLineTrigger {
    I2C_HID_LINE_EDGE,
    I2C_HID_LINE_LEVEL
};

/**
 * @brief Whether the kernel keeps a level line masked for the driver.
 * I2C_HID_HOLD_NONE: the next interrupt can come. An edge line is always here.
 * I2C_HID_HOLD_ACTIVE: an interrupt was taken, and the line stays masked until
 * the driver has read the device and says that it is done.
 * I2C_HID_HOLD_FAILED: saying so failed. No interrupt comes any more.
 */
enum I2CHidLineHold {
    I2C_HID_HOLD_NONE,
    I2C_HID_HOLD_ACTIVE,
    I2C_HID_HOLD_FAILED
};

/**
 * @brief The interrupt line of one device. Trigger must be set before
 * I2CHidInterruptSetup. Hold is protected by the module lock (device.c).
 * SignalFailures counts the failed signals of the fast handler that the module
 * has taken. EventLog tells whether a failure of the handler or of the
 * descriptor was logged.
 */
typedef struct I2CHidInterrupt {
    DeviceInterrupt_t         Source;
    I2CHidInterruptShared_t   Shared;
    int                       EventDescriptor;
    enum I2CHidInterruptState State;
    enum I2CHidLineTrigger    Trigger;
    enum I2CHidLineHold       Hold;
    uint32_t                  SignalFailures;
    enum I2CHidEventLog       EventLog;
} I2CHidInterrupt_t;

/**
 * @brief Whether the bus lets other devices share the line.
 */
enum I2CHidLineSharing {
    I2C_HID_LINE_EXCLUSIVE,
    I2C_HID_LINE_SHAREABLE
};

/**
 * @brief A device's line as the bus describes it before it is reserved.
 */
typedef struct I2CHidLine {
    enum I2CHidLineTrigger Trigger;
    enum I2CHidLineSharing Sharing;
    uint32_t               Gsiv;
} I2CHidLine_t;

/**
 * @brief Fast handler of a device. Runs inside the kernel's interrupt
 * handling. It counts the interrupt in the shared memory (memory resource 0)
 * and signals the event descriptor. It reads and writes no register.
 * @param interruptTable Kernel functions, of which only EventSignal is used.
 * @param context The resource table registered for this handler.
 * @return IRQSTATUS_HANDLED, which keeps a level line masked until
 *         I2CHidInterruptDone. The handler can't ask the device whether it
 *         raised the line, so the driver only takes a line the bus does not
 *         share (I2CHidInterruptQueryLine).
 */
__EXTERN irqstatus_t
I2CHidFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context);

/**
 * @brief Ask the bus how a line is triggered and shared, before it is
 * reserved.
 * @param device The device.
 * @param index  The bus's index of the line.
 * @param line   Receives the description.
 * @return OS_EOK, or the error of the query.
 */
__EXTERN oserr_t
I2CHidInterruptQueryLine(
    _In_  uuid_t        device,
    _In_  uint32_t      index,
    _Out_ I2CHidLine_t* line);

/**
 * @brief Open the event descriptor, reserve the line with the bus, install
 * the fast handler and turn delivery on. The bus has the GPIO controller's
 * driver connect the pin when the line is reserved. A level line is reserved
 * as a one-shot line that nobody else can share. It may fire, and be held,
 * before this call returns.
 * @param interrupt Zeroed or torn-down interrupt state, with Trigger set.
 * @param device    Device the interrupt belongs to.
 * @param name      Name of the device in the log line of a failure.
 * @param index     The bus's index of the line.
 * @return OS_EOK, or the error of the step that failed, logged with one
 *         line. Partial setup stays recorded for I2CHidInterruptDestroy.
 */
__EXTERN oserr_t
I2CHidInterruptSetup(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device,
    _In_    const char*        name,
    _In_    uint32_t           index);

/**
 * @brief Tell the kernel that the interrupt of a level line is handled, so it
 * unmasks the line. The caller must be the job that makes the device's
 * transfers. That job is done before the interrupt is destroyed, so the two
 * calls never overlap.
 * @param interrupt Interrupt state after a good I2CHidInterruptSetup.
 * @return OS_EOK, or the error of the DDK. The line then stays masked.
 */
__EXTERN oserr_t
I2CHidInterruptDone(
    _In_ I2CHidInterrupt_t* interrupt);

/**
 * @brief Destroy the interrupt. Waits for a running handler, and the bus has
 * the pin disconnected. The kernel also ends the hold of a level line. The
 * event descriptor stays open and in the I/O set, as the event loop may still
 * read it: I2CHidInterruptDetach removes it.
 * Does nothing when no reservation was made.
 * @return OS_EOK, or the destroy error. The state is kept on failure, and the
 *         shared memory must then stay valid.
 */
__EXTERN oserr_t
I2CHidInterruptDestroy(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device);

/**
 * @brief Take the event descriptor out of the I/O set and forget it. The
 * caller must hold the lock the event loop takes for I2CHidInterruptIsEvent,
 * so the loop never sees the descriptor half removed. The descriptor stays
 * open: an event the loop already took from the set must still find it as a
 * known descriptor, and must not reach the IPC server. The caller closes it
 * with I2CHidInterruptCloseDescriptor once no event can be on its way.
 * @return The descriptor, or -1 when there was none.
 */
__EXTERN int
I2CHidInterruptDetach(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device);

/**
 * @brief Close a descriptor that I2CHidInterruptDetach returned.
 */
__EXTERN void
I2CHidInterruptCloseDescriptor(
    _In_ int    descriptor,
    _In_ uuid_t device);

/**
 * @brief Check whether an I/O set event belongs to this interrupt.
 */
__EXTERN bool
I2CHidInterruptIsEvent(
    _In_ const I2CHidInterrupt_t* interrupt,
    _In_ int                      descriptor);

/**
 * @brief Reset the event counter, then take the interrupts the fast handler
 * counted. Resetting first means a handler that runs after this point
 * signals again, so its interrupt always gets a wake-up. Failures counted by
 * the handler are logged here. An interrupt of a level line sets Hold to
 * I2C_HID_HOLD_ACTIVE. The caller must hold the module lock.
 * @return The number of interrupts since the last call.
 */
__EXTERN uint32_t
I2CHidInterruptTake(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device);

#endif //!__I2C_HID_INTERRUPT_H__
