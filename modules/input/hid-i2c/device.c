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
 * I2C HID devices: start, stop, and the worker that reads the reports.
 *
 * Start of a device, in this order:
 * 1. Ask the bus for the connections (I4), and have deviced evaluate the
 *    device's HID over I2C _DSM for the HID descriptor register: the
 *    register, the I2C connection with the controller's driver, and the
 *    interrupt line: an Interrupt descriptor, else a GpioInt pin with a
 *    route. A device without a line is refused (I14), and so are a line the
 *    bus shares and an address the contract does not take. Nothing is asked
 *    of the device or the bus before these checks pass, so a refused device
 *    holds nothing.
 * 2. DevicePrepare, then the read buffer.
 * 3. Read and check the HID descriptor. This is the first transfer, so it
 *    is also where a missing device shows (a NACK on the address).
 * 4. Set up the interrupt line. The bus has the GPIO controller's driver
 *    connect the pin here. The line must be on before the RESET, as the
 *    device answers the reset with an interrupt.
 * 5. SET_POWER(ON), RESET and the wait for its length-0 report, then
 *    SET_POWER(ON) once more.
 * 6. Read the report descriptor and give it to the HID core.
 * 7. Log the start line, start the worker, and have it read once right
 *    away, for a report whose interrupt came while the start still ran.
 * Each step either finishes or logs one error line that names the device,
 * the step and the reason. The device is then torn down and forgotten. A
 * stop that comes during the start makes the start end after the transfer
 * it is in, and the start job then tears the device down without a line.
 *
 * Interrupts: the fast handler signals an event descriptor, and the
 * module's event loop calls I2CHidDevicesHandleEvent, which counts the
 * interrupt in Pending and wakes the worker. The event loop also carries the
 * answers of the I2C calls, so it never waits for a transfer, and no
 * transfer is made while the module lock is held.
 *
 * On an edge line the worker reads until the device answers "no report". A
 * round that ends any other way leaves the device's pin asserted without a new
 * edge, so the worker starts more rounds itself, I2C_HID_RETRY_ROUNDS at most,
 * then logs that the device's input has stopped.
 *
 * On a level line the kernel masks the line at each interrupt. The worker reads
 * one report and then has the line unmasked (I2CHidDeviceFinishInterrupt). Only
 * the job that makes the transfers does that, never the event loop.
 *
 * Stop: only the job that marks the teardown as running tears the device
 * down, so two stops never free it twice. The worker leaves after the read
 * it is in, then SET_POWER(SLEEP) when the device was powered, 
 * the interrupt is destroyed, which disconnects the
 * pin, its event descriptor is retired under the module lock, then the
 * buffer, the HID core state and DeviceStop.
 */

#include <ddk/devices/acpi_evaluate.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/device.h>
#include <ddk/devices/resources.h>
#include <os/syslog.h>
#include <errno.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <string.h>

#include "i2c-hid.h"

// The most event descriptors kept open after their device stopped. See
// __RetireDescriptor.
#define __RETIRED_DESCRIPTORS 16

/**
 * @brief What the worker waits for before its next round.
 * __WAIT_INTERRUPT: an interrupt. __WAIT_RETRY: an interrupt, or the time of
 * the next retry round, whichever comes first.
 */
enum __WorkerWait {
    __WAIT_INTERRUPT,
    __WAIT_RETRY
};

static list_t            g_devices = LIST_INIT;
static struct usched_mtx g_lock;
static struct usched_cnd g_changed;
static int               g_retired[__RETIRED_DESCRIPTORS];
static int               g_retiredCount;

// g_lock must be held.
static I2CHidDevice_t*
__FindDevice(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
}

void
I2CHidDevicesInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_changed);
}

/******************************************************************************
 * Retired event descriptors.
 *****************************************************************************/

// Keeps the event descriptor of a stopped device open. The module's event
// loop takes a batch of events from its I/O set and handles them one by
// one, so an event of the descriptor can still be on its way after the
// descriptor left the set. Kept open and known, such an event is swallowed
// here and never reaches the IPC server, and its number can't be given to
// a new descriptor meanwhile. The descriptors are closed when the module
// unloads. Devices stop rarely, so the list holds the oldest few only, and
// a full list closes its oldest. g_lock must be held.
static void
__RetireDescriptor(
    _In_ int    descriptor,
    _In_ uuid_t deviceId)
{
    if (descriptor < 0) {
        return;
    }

    if (g_retiredCount == __RETIRED_DESCRIPTORS) {
        I2CHidInterruptCloseDescriptor(g_retired[0], deviceId);
        memmove(&g_retired[0], &g_retired[1], sizeof(int) * (__RETIRED_DESCRIPTORS - 1));
        g_retiredCount--;
    }
    g_retired[g_retiredCount++] = descriptor;
}

// g_lock must be held.
static int
__IsRetired(
    _In_ int descriptor)
{
    for (int i = 0; i < g_retiredCount; i++) {
        if (g_retired[i] == descriptor) {
            return 1;
        }
    }
    return 0;
}

/******************************************************************************
 * Start step 1: the connections.
 *****************************************************************************/

// Takes the I2C connection. Returns OS_EOK, or OS_ENOTSUPPORTED with one
// error line for a connection the driver can't use.
static oserr_t
__TakeI2cConnection(
    _InOut_ I2CHidDevice_t*                device,
    _In_    const struct DeviceConnection* connection)
{
    if (connection->Flags & DEVICE_CONNECTION_I2C_10BIT) {
        ERROR("HID %u: %s: its I2C address 0x%x has 10 bits, the I2C contract takes 7-bit addresses only, "
              "the device is not used", device->DeviceId, device->Name, connection->Address);
        return OS_ENOTSUPPORTED;
    }

    if (connection->Address < I2C_HID_ADDRESS_FIRST || connection->Address > I2C_HID_ADDRESS_LAST) {
        ERROR("HID %u: %s: its I2C address 0x%x is reserved by the I2C specification (devices use 0x%x to 0x%x), "
              "the device is not used", device->DeviceId, device->Name, connection->Address,
              I2C_HID_ADDRESS_FIRST, I2C_HID_ADDRESS_LAST);
        return OS_ENOTSUPPORTED;
    }

    if (connection->ControllerDriver == UUID_INVALID) {
        ERROR("HID %u: %s: its I2C controller %s has no driver, the device is not used",
              device->DeviceId, device->Name, connection->Controller[0] ? connection->Controller : "(unknown)");
        return OS_ENOTSUPPORTED;
    }

    device->Bus.ControllerId = connection->ControllerId;
    device->Bus.ControllerDriver = connection->ControllerDriver;
    device->Bus.Address = (uint16_t)connection->Address;
    strncpy(device->Bus.Controller, connection->Controller, sizeof(device->Bus.Controller) - 1);
    return OS_EOK;
}

// The HID over I2C _DSM (Microsoft's "HID over I2C protocol specification",
// and i2c_hid_acpi_get_descriptor in Linux): UUID
// 3cdff6f7-4267-4555-ad05-b30a3d8938de, revision 1, function 1 answers the
// register of the HID descriptor. The UUID is written in the byte order of
// ToUUID: the first three groups little endian, the last two as written.
static const uint8_t g_hidDsmUuid[16] = {
    0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45,
    0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE
};
#define __HID_DSM_REVISION 1U
#define __HID_DSM_FUNCTION 1U

// Has deviced evaluate the HID over I2C _DSM of the device and takes the
// register of the HID descriptor from its answer, which must be an integer
// of at most 16 bits. Runs in the start job before any transfer and before
// the interrupt line is reserved. The evaluation may wait up to its deadline
// (5 seconds). A device without a usable answer is refused with one line
// that names the answer: OS_ENOTSUPPORTED for an answer about the _DSM
// itself, the error of the request otherwise.
static oserr_t
__ReadDescriptorRegister(
    _InOut_ I2CHidDevice_t* device)
{
    DeviceAcpiCall_t* call;
    DeviceAcpiValue_t result;
    uint64_t          value;
    oserr_t           status;

    // The request is about 1 KiB, too much for the stack of the start job.
    call = malloc(sizeof(DeviceAcpiCall_t));
    if (call == NULL) {
        ERROR("HID %u: %s: no memory to evaluate its _DSM, the device is not used", device->DeviceId,
              device->Name);
        return OS_EOOM;
    }

    status = DeviceAcpiEvaluateDsm(device->DeviceId, g_hidDsmUuid, __HID_DSM_REVISION, __HID_DSM_FUNCTION, call,
                                   &result);
    switch (status) {
        case OS_EOK:
            break;
        case OS_ENOENT:
            ERROR("HID %u: %s: it has no _DSM, so the register of its HID descriptor is not known, "
                  "the device is not used", device->DeviceId, device->Name);
            free(call);
            return OS_ENOTSUPPORTED;
        case OS_EDEVFAULT:
            ERROR("HID %u: %s: its HID _DSM failed (deviced logs the AML error), so the register of its HID "
                  "descriptor is not known, the device is not used", device->DeviceId, device->Name);
            free(call);
            return OS_ENOTSUPPORTED;
        default:
            ERROR("HID %u: %s: evaluating its HID _DSM failed (%u), the device is not used", device->DeviceId,
                  device->Name, status);
            free(call);
            return status;
    }

    status = DeviceAcpiValueInteger(&result, &value);
    if (status != OS_EOK || value > UINT16_MAX) {
        ERROR("HID %u: %s: its HID _DSM answered no 16-bit register (value type %u), the device is not used",
              device->DeviceId, device->Name, result.Type);
        free(call);
        return OS_ENOTSUPPORTED;
    }
    device->DescriptorRegister = (uint16_t)value;
    free(call);
    return OS_EOK;
}

// Steps:
// 1. The device part: the number of connections and Interrupt descriptors,
//    then the HID descriptor register from the _DSM.
// 2. Each connection in _CRS order. The first I2C connection is the device's
//    bus, later ones are left alone. The first GpioInt pin with a route is
//    noted.
// 3. The first Interrupt descriptor is the interrupt, and without one the
//    noted pin. That is the order of Linux (i2c_acpi_get_irq). Without either,
//    the device is refused (I14).
static oserr_t
__ReadConnections(
    _InOut_ I2CHidDevice_t* device)
{
    struct DeviceConnectionsRequest answer;
    uint32_t                        connections;
    uint32_t                        interrupts;
    uint32_t                        unroutedPins = 0;
    uint32_t                        routedIndex = DEVICE_CONNECTION_NO_INTERRUPT;
    int                             i2cFound = 0;
    oserr_t                         status;

    status = DeviceConnectionsQuery(device->DeviceId, DEVICE_CONNECTIONS_DEVICE, &answer);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: reading its connections from the bus failed (%u), the device is not used",
              device->DeviceId, device->Name, status);
        return status;
    }

    connections = answer.ConnectionCount;
    interrupts = answer.InterruptCount;

    // Logs its own refusal.
    status = __ReadDescriptorRegister(device);
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < connections; i++) {
        status = DeviceConnectionsQuery(device->DeviceId, i, &answer);
        if (status != OS_EOK) {
            ERROR("HID %u: %s: reading connection %u from the bus failed (%u), the device is not used",
                  device->DeviceId, device->Name, i, status);
            return status;
        }

        if (answer.Connection.Kind == DeviceConnectionI2c && !i2cFound) {
            status = __TakeI2cConnection(device, &answer.Connection);
            if (status != OS_EOK) {
                return status;
            }
            i2cFound = 1;
        } else if (answer.Connection.Kind == DeviceConnectionGpioInterrupt) {
            if (answer.Connection.InterruptIndex == DEVICE_CONNECTION_NO_INTERRUPT) {
                unroutedPins++;
            } else if (routedIndex == DEVICE_CONNECTION_NO_INTERRUPT) {
                routedIndex = answer.Connection.InterruptIndex;
            }
        }
    }

    if (!i2cFound) {
        ERROR("HID %u: %s: its _CRS has no I2C connection, the device is not used", device->DeviceId, device->Name);
        return OS_ENOTSUPPORTED;
    }

    if (interrupts != 0) {
        device->InterruptIndex = 0;
    } else if (routedIndex != DEVICE_CONNECTION_NO_INTERRUPT) {
        device->InterruptIndex = routedIndex;
    } else if (unroutedPins != 0) {
        ERROR("HID %u: %s: its GpioInt pin has no interrupt line (the GPIO controller's driver gave it none), "
              "the driver does not poll (I14), the device is not used", device->DeviceId, device->Name);
        return OS_ENOTSUPPORTED;
    } else {
        ERROR("HID %u: %s: its _CRS has no interrupt, the driver does not poll (I14), the device is not used",
              device->DeviceId, device->Name);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Takes the trigger of the line, which decides how the device is read
// (interrupt.h). The fast handler can't tell whether the device raised the
// line, so a shared line is refused, before it is reserved. It then never
// fires for this driver.
static oserr_t
__CheckLine(
    _In_ I2CHidDevice_t* device)
{
    I2CHidLine_t line;
    oserr_t      status;

    status = I2CHidInterruptQueryLine(device->DeviceId, device->InterruptIndex, &line);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: asking the bus about interrupt line %u failed (%u), the device is not used",
              device->DeviceId, device->Name, device->InterruptIndex, status);
        return status;
    }

    if (line.Sharing == I2C_HID_LINE_SHAREABLE) {
        ERROR("HID %u: %s: interrupt line %u (GSIV %u) is shared, the driver can't tell its device's interrupts "
              "from another's without an I2C read, the device is not used", device->DeviceId, device->Name,
              device->InterruptIndex, line.Gsiv);
        return OS_ENOTSUPPORTED;
    }

    device->Interrupt.Trigger = line.Trigger;
    if (line.Trigger == I2C_HID_LINE_LEVEL) {
        DEBUG("HID %u: %s: interrupt line %u (GSIV %u) is level triggered, the driver reads one report per interrupt",
              device->DeviceId, device->Name, device->InterruptIndex, line.Gsiv);
    }
    return OS_EOK;
}

/******************************************************************************
 * Start steps 2 to 7.
 *****************************************************************************/

// Steps 2 to 5. Every failure is logged by the step. A stop ends the start
// between two steps with OS_ECANCELLED, without a line.
static oserr_t
__StartDevice(
    _InOut_ I2CHidDevice_t* device)
{
    I2CHidBusResult_t   result;
    enum I2CHidResetEnd resetEnd;
    oserr_t             status;

    status = DeviceSetStage(device->DeviceId, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: preparing the device failed (%u)", device->DeviceId, device->Name, status);
        device->Setup = I2C_HID_SETUP_PREPARE_FAILED;
        return status;
    }
    device->Setup = I2C_HID_SETUP_PREPARED;

    status = I2CHidBusOpen(&device->Bus);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: creating the read buffer failed (%u)", device->DeviceId, device->Name, status);
        return status;
    }
    device->Setup = I2C_HID_SETUP_BUFFER;

    status = I2CHidReadHidDescriptor(device);
    if (status != OS_EOK) {
        return status;
    }
    if (I2CHidDeviceIsStopping(device)) {
        return OS_ECANCELLED;
    }

    status = I2CHidInterruptSetup(&device->Interrupt, device->DeviceId, device->Name, device->InterruptIndex);
    if (status != OS_EOK) {
        return status;
    }

    status = I2CHidSetPower(device, I2C_HID_POWER_ON, &result);
    if (status != OS_EOK) {
        I2CHidLogStepFailure(device, "SET_POWER(ON)", &result);
        return status;
    }
    device->Setup = I2C_HID_SETUP_POWERED;
    if (I2CHidDeviceIsStopping(device)) {
        return OS_ECANCELLED;
    }

    status = I2CHidReset(device, &resetEnd);
    if (status != OS_EOK) {
        return status;
    }

    switch (resetEnd) {
        case I2C_HID_RESET_STOPPED:
            return OS_ECANCELLED;
        case I2C_HID_RESET_BUFFER_LOST:
            ERROR("HID %u: %s: reading the reset report failed: an earlier transfer on %s was never answered",
                  device->DeviceId, device->Name, device->Bus.Controller);
            return OS_EBUSY;
        default:
            break;
    }

    // Linux sends SET_POWER(ON) after every reset ("at least some SIS
    // devices need this after reset").
    status = I2CHidSetPower(device, I2C_HID_POWER_ON, &result);
    if (status != OS_EOK) {
        I2CHidLogStepFailure(device, "SET_POWER(ON) after the reset", &result);
        return status;
    }
    if (I2CHidDeviceIsStopping(device)) {
        return OS_ECANCELLED;
    }
    return OS_EOK;
}

// Step 6: the report descriptor, given to the HID core.
static oserr_t
__ReadReportDescriptor(
    _InOut_ I2CHidDevice_t* device)
{
    const uint8_t* descriptor;
    HIDEvents_t    events;
    oserr_t        status;

    status = I2CHidReadReportDescriptor(device, &descriptor);
    if (status != OS_EOK) {
        return status;
    }

    // The core parses the descriptor straight from the read buffer and
    // keeps its own collection tree.
    I2CHidEventsFor(device, &events);
    HIDStateInitialize(&device->State, device->DeviceId, &events);
    status = HIDStateParseDescriptor(&device->State, descriptor, device->Descriptor.ReportDescriptorLength);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: parsing the report descriptor of %u bytes failed (%u)", device->DeviceId,
              device->Name, device->Descriptor.ReportDescriptorLength, status);
        return status;
    }
    return OS_EOK;
}

/******************************************************************************
 * The worker.
 *****************************************************************************/

// Waits until the worker should start a round: an interrupt came, or the
// time of a retry round has come. g_lock must be held.
// Returns 1 for a round, 0 when the device stops.
static int
__WaitForRound(
    _In_ I2CHidDevice_t*        device,
    _In_ enum __WorkerWait      wait,
    _In_ const struct timespec* retryAt)
{
    while (device->RunState == I2C_HID_RUNNING) {
        if (device->Pending != 0) {
            return 1;
        }

        if (wait == __WAIT_INTERRUPT) {
            usched_cnd_wait(&g_changed, &g_lock);
            continue;
        }

        // A wait that fails for another reason than its time starts the
        // round at once. The rounds in a row are bounded, so that can't
        // spin for long.
        if (usched_cnd_timedwait(&g_changed, &g_lock, retryAt) != 0) {
            if (errno != ETIME) {
                TRACE("HID %u: the wait before a retry round failed (%i)", device->DeviceId, errno);
            }
            return device->RunState == I2C_HID_RUNNING;
        }
    }
    return 0;
}

// Logs, once per device, that the device's input has stopped. g_lock must
// be held.
static void
__LogInputStop(
    _InOut_ I2CHidDevice_t* device,
    _In_    enum I2CHidReadEnd end)
{
    const char* reason;

    device->Faults.InputStops++;
    if (device->Faults.InputStopLog == I2C_HID_FAULT_LOGGED) {
        return;
    }

    switch (end) {
        case I2C_HID_READ_LIMIT:
            reason = "the device still gave reports after 64 reads in each of the last 10 rounds, "
                     "the driver reads again at the device's next interrupt";
            break;
        case I2C_HID_READ_FAILED:
            reason = device->Interrupt.Trigger == I2C_HID_LINE_LEVEL ?
                "the last 10 reads failed on the bus, the driver reads again at the device's next interrupt" :
                "3 reads in a row failed on the bus in each of the last 10 rounds, "
                "the driver reads again at the device's next interrupt";
            break;
        default:
            reason = "an earlier transfer was never answered, so no read can be made any more";
            break;
    }
    ERROR("HID %u: %s: its input has stopped: %s (later stops are only counted)", device->DeviceId,
          device->Name, reason);
    device->Faults.InputStopLog = I2C_HID_FAULT_LOGGED;
}

// Decides what follows a round. g_lock must be held.
// Steps:
// 1. "No report": the pin is released, the next report gives an interrupt. The
//    input flows, and the worker waits for an interrupt. A report on a level
//    line is the same, as the line fires again for the next one.
// 2. A stop: nothing follows.
// 3. A lost buffer: no read can ever be made again. The input has stopped.
// 4. The read limit or failed reads: the device may still hold its pin
//    asserted, and no edge will come for it. Another round follows after
//    I2C_HID_RETRY_PAUSE_US, up to I2C_HID_RETRY_ROUNDS rounds in a row.
//    After that the input has stopped, and only an interrupt starts a round.
//    A failed read on a level line is counted the same way, but the worker
//    waits for an interrupt each time, as the line fires again.
static enum __WorkerWait
__AfterRound(
    _InOut_ I2CHidDevice_t*    device,
    _In_    enum I2CHidReadEnd end,
    _InOut_ uint32_t*          rounds,
    _Out_   struct timespec*   retryAt)
{
    switch (end) {
        case I2C_HID_READ_EMPTY:
        case I2C_HID_READ_ONE:
            *rounds = 0;
            device->Input = I2C_HID_INPUT_FLOWING;
            return __WAIT_INTERRUPT;
        case I2C_HID_READ_STOPPED:
            return __WAIT_INTERRUPT;
        case I2C_HID_READ_BUFFER_LOST:
            device->Input = I2C_HID_INPUT_STOPPED;
            __LogInputStop(device, end);
            return __WAIT_INTERRUPT;
        default:
            break;
    }

    (*rounds)++;
    if (*rounds < I2C_HID_RETRY_ROUNDS) {
        if (device->Interrupt.Trigger == I2C_HID_LINE_LEVEL) {
            return __WAIT_INTERRUPT;
        }
        if (usched_deadline_after_us(I2C_HID_RETRY_PAUSE_US, retryAt) == 0) {
            return __WAIT_RETRY;
        }
        // Without a clock there is no pause: the next round comes at once.
        TRACE("HID %u: reading the monotonic clock for a retry failed", device->DeviceId);
        device->Pending++;
        return __WAIT_INTERRUPT;
    }

    *rounds = 0;
    device->Input = I2C_HID_INPUT_STOPPED;
    __LogInputStop(device, end);
    return __WAIT_INTERRUPT;
}

// The worker of a running device: after each interrupt it reads reports
// (I2CHidReadReports), with more rounds when a round on an edge line ends early
// (__AfterRound). Pending is taken before the reads, so an interrupt during the
// reads gives one more round. A level line is unmasked after the round, and its
// next interrupt may come before I2CHidDeviceFinishInterrupt returns.
static void
__Worker(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    I2CHidDevice_t*    device = argument;
    enum __WorkerWait  wait = __WAIT_INTERRUPT;
    enum I2CHidReadEnd end;
    struct timespec    retryAt = { 0 };
    uint32_t           rounds = 0;
    (void)cancellationToken;

    usched_mtx_lock(&g_lock);
    while (__WaitForRound(device, wait, &retryAt)) {
        device->Pending = 0;
        usched_mtx_unlock(&g_lock);
        end = I2CHidReadReports(device, I2C_HID_REPORTS_DELIVER);
        usched_mtx_lock(&g_lock);
        wait = __AfterRound(device, end, &rounds, &retryAt);
        usched_mtx_unlock(&g_lock);
        I2CHidDeviceFinishInterrupt(device, end);
        usched_mtx_lock(&g_lock);
    }
    device->Worker = I2C_HID_WORKER_DONE;
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);
}

// Step 7. The start line names the device by its vendor, product, address
// and controller, then what the report descriptor says it is.
static oserr_t
__RunDevice(
    _InOut_ I2CHidDevice_t* device)
{
    char description[128];

    usched_mtx_lock(&g_lock);
    if (device->RunState != I2C_HID_STARTING) {
        usched_mtx_unlock(&g_lock);
        return OS_ECANCELLED;
    }
    device->RunState = I2C_HID_RUNNING;
    device->Worker = I2C_HID_WORKER_RUNNING;
    // The edge of a report may have come too early, so the worker reads once
    // right away. A level line fires as long as the device has a report.
    if (device->Interrupt.Trigger == I2C_HID_LINE_EDGE) {
        device->Pending++;
    }
    usched_mtx_unlock(&g_lock);

    HIDStateDescribe(&device->State, &description[0], sizeof(description));
    DEBUG("HID %u: i2c %04x:%04x at 0x%x on %s, %s", device->DeviceId, device->Descriptor.VendorId,
          device->Descriptor.ProductId, device->Bus.Address, device->Bus.Controller, &description[0]);

    if (usched_job_queue(__Worker, device) == UUID_INVALID) {
        ERROR("HID %u: %s: starting the worker failed", device->DeviceId, device->Name);
        usched_mtx_lock(&g_lock);
        device->Worker = I2C_HID_WORKER_NONE;
        usched_mtx_unlock(&g_lock);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/******************************************************************************
 * Teardown.
 *****************************************************************************/

// Undoes the start from the step it reached. The caller set the teardown
// running, and the worker is not running. A step that fails keeps its
// state and returns, so a later stop starts from it again.
static oserr_t
__TeardownDevice(
    _InOut_ I2CHidDevice_t* device)
{
    I2CHidBusResult_t result;
    char              reason[192];
    int               descriptor;
    oserr_t           status;

    // A device that is gone or whose controller stops does not answer.
    // That is no reason to keep its resources, so it is only logged.
    if (device->Setup == I2C_HID_SETUP_POWERED) {
        status = I2CHidSetPower(device, I2C_HID_POWER_SLEEP, &result);
        if (status != OS_EOK) {
            I2CHidBusDescribe(&device->Bus, &result, reason, sizeof(reason));
            DEBUG("HID %u: %s: SET_POWER(SLEEP) at stop failed: %s", device->DeviceId, device->Name, reason);
        }
        device->Setup = I2C_HID_SETUP_BUFFER;
    }

    status = I2CHidInterruptDestroy(&device->Interrupt, device->DeviceId);
    if (status != OS_EOK) {
        return status;
    }

    // The event loop reads the interrupt state under the lock, so it sees
    // the descriptor either as the device's or as retired, never half gone.
    usched_mtx_lock(&g_lock);
    descriptor = I2CHidInterruptDetach(&device->Interrupt, device->DeviceId);
    __RetireDescriptor(descriptor, device->DeviceId);
    usched_mtx_unlock(&g_lock);

    if (device->Setup == I2C_HID_SETUP_BUFFER) {
        I2CHidBusClose(&device->Bus);
        device->Setup = I2C_HID_SETUP_PREPARED;
    }
    HIDStateDestroy(&device->State);

    if (device->Setup == I2C_HID_SETUP_PREPARED) {
        status = DeviceSetStage(device->DeviceId, DeviceStop);
        if (status != OS_EOK) {
            ERROR("HID %u: %s: stopping the device failed (%u)", device->DeviceId, device->Name, status);
            return status;
        }
    } else if (device->Setup == I2C_HID_SETUP_PREPARE_FAILED) {
        // deviced may keep part of a failed prepare to undo, and only a
        // DeviceStop from this process retries that.
        status = DeviceSetStage(device->DeviceId, DeviceStop);
        if (status != OS_EOK) {
            WARNING("HID %u: %s: stopping the device after its failed prepare failed (%u)",
                    device->DeviceId, device->Name, status);
        }
    }
    device->Setup = I2C_HID_SETUP_NONE;
    return OS_EOK;
}

// Tears the device down and frees it, or keeps it listed when a step fails.
// The caller set the teardown running, holds no lock, and the worker is not
// running.
static oserr_t
__ReleaseDevice(
    _InOut_ I2CHidDevice_t* device)
{
    oserr_t status;

    status = __TeardownDevice(device);
    usched_mtx_lock(&g_lock);
    if (status != OS_EOK) {
        if (device->Faults.TeardownLog == I2C_HID_FAULT_NOT_LOGGED) {
            WARNING("HID %u: %s: teardown stopped (%u), the device keeps its resources until a later stop",
                    device->DeviceId, device->Name, status);
            device->Faults.TeardownLog = I2C_HID_FAULT_LOGGED;
        }
        device->Teardown = I2C_HID_TEARDOWN_FAILED;
        device->TeardownStatus = status;
        usched_cnd_notify_all(&g_changed);
        usched_mtx_unlock(&g_lock);
        return status;
    }

    list_remove(&g_devices, &device->Header);
    usched_cnd_notify_all(&g_changed);
    usched_mtx_unlock(&g_lock);
    free(device);
    return OS_EOK;
}

/******************************************************************************
 * Module functions.
 *****************************************************************************/

void
I2CHidDeviceRegister(
    _In_ uuid_t      deviceId,
    _In_ const char* path)
{
    I2CHidDevice_t* device;
    oserr_t         status;

    usched_mtx_lock(&g_lock);
    if (__FindDevice(deviceId) != NULL) {
        WARNING("HID %u: %s: the device is already registered", deviceId, path);
        usched_mtx_unlock(&g_lock);
        return;
    }

    device = calloc(1, sizeof(I2CHidDevice_t));
    if (device == NULL) {
        ERROR("HID %u: %s: allocating the device failed", deviceId, path);
        usched_mtx_unlock(&g_lock);
        return;
    }

    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)deviceId, device);
    device->DeviceId = deviceId;
    strncpy(device->Path, path, sizeof(device->Path) - 1);
    strncpy(device->Name, path, sizeof(device->Name) - 1);
    device->RunState = I2C_HID_STARTING;
    device->Interrupt.EventDescriptor = -1;
    list_append(&g_devices, &device->Header);
    usched_mtx_unlock(&g_lock);

    // The start job owns the device until it runs. A stop that comes
    // meanwhile only marks it, and the start ends after the step it is in.
    status = __ReadConnections(device);
    if (status == OS_EOK) {
        status = __CheckLine(device);
    }
    if (status == OS_EOK) {
        status = __StartDevice(device);
    }
    if (status == OS_EOK) {
        status = __ReadReportDescriptor(device);
    }
    if (status == OS_EOK) {
        status = __RunDevice(device);
    }
    if (status == OS_EOK) {
        return;
    }

    // The start job tears the device down itself, also after a stop asked
    // for it. That stop waits for the device to leave the list.
    if (status == OS_ECANCELLED) {
        DEBUG("HID %u: %s: stopped while it started", device->DeviceId, device->Name);
    }
    usched_mtx_lock(&g_lock);
    device->RunState = I2C_HID_STOPPING;
    device->Teardown = I2C_HID_TEARDOWN_RUNNING;
    while (device->Worker == I2C_HID_WORKER_RUNNING) {
        usched_cnd_wait(&g_changed, &g_lock);
    }
    usched_mtx_unlock(&g_lock);
    (void)__ReleaseDevice(device);
}

oserr_t
I2CHidDeviceUnregister(
    _In_ uuid_t deviceId)
{
    I2CHidDevice_t* device;
    int             waited = 0;

    // Steps, under the lock:
    // 1. A device that starts is marked stopping, and its start job tears
    //    it down. A device whose teardown runs is torn down by that job.
    //    Either way this call waits until the device has left the list, or
    //    its teardown failed, and returns that result. The device is looked
    //    up again after each wait, as it may be freed meanwhile.
    // 2. Otherwise this call takes the teardown: the worker leaves after its
    //    read, then the device is torn down without the lock.
    usched_mtx_lock(&g_lock);
    while ((device = __FindDevice(deviceId)) != NULL) {
        if (device->RunState == I2C_HID_STARTING) {
            device->RunState = I2C_HID_STOPPING_START;
            usched_cnd_notify_all(&g_changed);
        } else if (device->RunState != I2C_HID_STOPPING_START && device->Teardown != I2C_HID_TEARDOWN_RUNNING) {
            break;
        }
        waited = 1;
        usched_cnd_wait(&g_changed, &g_lock);
    }

    if (device == NULL) {
        usched_mtx_unlock(&g_lock);
        return waited ? OS_EOK : OS_ENOENT;
    }

    if (waited && device->Teardown == I2C_HID_TEARDOWN_FAILED) {
        usched_mtx_unlock(&g_lock);
        return device->TeardownStatus;
    }

    device->Teardown = I2C_HID_TEARDOWN_RUNNING;
    device->RunState = I2C_HID_STOPPING;
    usched_cnd_notify_all(&g_changed);
    while (device->Worker == I2C_HID_WORKER_RUNNING) {
        usched_cnd_wait(&g_changed, &g_lock);
    }
    usched_mtx_unlock(&g_lock);
    return __ReleaseDevice(device);
}

void
I2CHidDevicesReleaseAll(void)
{
    element_t* element;
    uuid_t*    deviceIds;
    size_t     count = 0;
    oserr_t    status;

    // Each device gets one stop, also when the stop of another one fails.
    // The IDs are taken first, as a stop frees its device.
    usched_mtx_lock(&g_lock);
    deviceIds = calloc(g_devices.count != 0 ? g_devices.count : 1, sizeof(uuid_t));
    if (deviceIds == NULL) {
        ERROR("i2c-hid: allocating the list of devices to stop failed, %zu devices keep their resources",
              (size_t)g_devices.count);
        usched_mtx_unlock(&g_lock);
        return;
    }
    _foreach(element, &g_devices) {
        deviceIds[count++] = ((I2CHidDevice_t*)element->value)->DeviceId;
    }
    usched_mtx_unlock(&g_lock);

    for (size_t i = 0; i < count; i++) {
        status = I2CHidDeviceUnregister(deviceIds[i]);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("HID %u: stopping the device at unload failed (%u), it keeps its resources",
                  deviceIds[i], status);
        }
    }
    free(deviceIds);

    // The module unloads, so no event of a retired descriptor can come.
    usched_mtx_lock(&g_lock);
    for (int i = 0; i < g_retiredCount; i++) {
        I2CHidInterruptCloseDescriptor(g_retired[i], UUID_INVALID);
    }
    g_retiredCount = 0;
    usched_mtx_unlock(&g_lock);
}

oserr_t
I2CHidDevicesHandleEvent(
    _In_ int descriptor)
{
    element_t* element;
    uint32_t   interrupts;

    usched_mtx_lock(&g_lock);
    _foreach(element, &g_devices) {
        I2CHidDevice_t* device = element->value;

        if (!I2CHidInterruptIsEvent(&device->Interrupt, descriptor)) {
            continue;
        }

        interrupts = I2CHidInterruptTake(&device->Interrupt, device->DeviceId);
        if (interrupts != 0 && (device->RunState == I2C_HID_STARTING || device->RunState == I2C_HID_RUNNING)) {
            device->Pending += interrupts;
            usched_cnd_notify_all(&g_changed);
        }
        usched_mtx_unlock(&g_lock);
        return OS_EOK;
    }

    // An event of a stopped device's descriptor that was already on its way
    // is ours, and must not reach the IPC server.
    if (__IsRetired(descriptor)) {
        usched_mtx_unlock(&g_lock);
        return OS_EOK;
    }
    usched_mtx_unlock(&g_lock);
    return OS_ENOENT;
}

int
I2CHidDeviceServes(
    _In_ uuid_t deviceId)
{
    I2CHidDevice_t* device;
    int             serves;

    usched_mtx_lock(&g_lock);
    device = __FindDevice(deviceId);
    serves = device != NULL && device->RunState == I2C_HID_RUNNING;
    usched_mtx_unlock(&g_lock);
    return serves;
}

oserr_t
I2CHidDeviceInputTypes(
    _In_  uuid_t             deviceId,
    _Out_ enum HIDInputType* types,
    _In_  size_t             capacity,
    _Out_ size_t*            count)
{
    I2CHidDevice_t* device;
    oserr_t         status = OS_ENOENT;

    *count = 0;
    usched_mtx_lock(&g_lock);
    device = __FindDevice(deviceId);
    if (device != NULL && device->RunState == I2C_HID_RUNNING) {
        if (device->Input == I2C_HID_INPUT_STOPPED) {
            status = OS_EDEVFAULT;
        } else {
            *count = HIDStateInputTypes(&device->State, types, capacity);
            status = OS_EOK;
        }
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

int
I2CHidDeviceIsStopping(
    _In_ I2CHidDevice_t* device)
{
    int stopping;

    usched_mtx_lock(&g_lock);
    stopping = device->RunState == I2C_HID_STOPPING || device->RunState == I2C_HID_STOPPING_START;
    usched_mtx_unlock(&g_lock);
    return stopping;
}

oserr_t
I2CHidDeviceWaitInterrupt(
    _In_ I2CHidDevice_t*        device,
    _In_ const struct timespec* deadline)
{
    oserr_t status = OS_EOK;

    usched_mtx_lock(&g_lock);
    while (device->RunState == I2C_HID_STARTING && device->Pending == 0) {
        if (usched_cnd_timedwait(&g_changed, &g_lock, deadline) != 0) {
            if (errno != ETIME) {
                ERROR("HID %u: %s: waiting for the reset interrupt failed (%i)", device->DeviceId, device->Name,
                      errno);
                status = OS_EUNKNOWN;
            }
            break;
        }
    }

    if (device->RunState != I2C_HID_STARTING) {
        status = OS_ECANCELLED;
    } else if (status == OS_EOK) {
        if (device->Pending == 0) {
            status = OS_ETIMEOUT;
        } else {
            device->Pending = 0;
        }
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

int
I2CHidDeviceClearInterrupts(
    _In_ I2CHidDevice_t* device)
{
    int cleared;

    usched_mtx_lock(&g_lock);
    cleared = device->Pending != 0;
    device->Pending = 0;
    usched_mtx_unlock(&g_lock);
    return cleared;
}

void
I2CHidDeviceFinishInterrupt(
    _In_ I2CHidDevice_t*    device,
    _In_ enum I2CHidReadEnd end)
{
    oserr_t status;

    // An edge line is never held. The hold is ended here before the kernel is
    // told, as the event loop may take the next interrupt before that call
    // returns.
    usched_mtx_lock(&g_lock);
    if (device->Interrupt.Hold != I2C_HID_HOLD_ACTIVE || end == I2C_HID_READ_BUFFER_LOST ||
        (device->RunState != I2C_HID_STARTING && device->RunState != I2C_HID_RUNNING)) {
        usched_mtx_unlock(&g_lock);
        return;
    }
    device->Interrupt.Hold = I2C_HID_HOLD_NONE;
    usched_mtx_unlock(&g_lock);

    if (end == I2C_HID_READ_FAILED && usched_job_sleep_us(I2C_HID_RETRY_PAUSE_US) != 0) {
        TRACE("HID %u: the pause after a failed read failed (%i)", device->DeviceId, errno);
    }

    status = I2CHidInterruptDone(&device->Interrupt);
    if (status != OS_EOK) {
        usched_mtx_lock(&g_lock);
        device->Interrupt.Hold = I2C_HID_HOLD_FAILED;
        device->Input = I2C_HID_INPUT_STOPPED;
        usched_mtx_unlock(&g_lock);
        ERROR("HID %u: %s: interrupt line %u could not be unmasked (%u), its input has stopped",
              device->DeviceId, device->Name, device->InterruptIndex, status);
    }
}
