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
 * I2C HID interrupt: the fast handler, the trigger check and the setup and
 * teardown of the line. See interrupt.h.
 */

#include <ddk/devices/device.h>
#include <ddk/types/interrupt-source.h>
#include <ddk/utils.h>
#include <errno.h>
#include <event.h>
#include <gracht/server.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/device.h>

#include "interrupt.h"

extern gracht_server_t* __crt_get_module_server(void);

DDK_IRQ_HANDLER
irqstatus_t
I2CHidFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    I2CHidInterruptShared_t*  shared;
    oserr_t                   signalStatus;

    // This handler can only reach the resources registered for it. Memory
    // resource 0 is the shared state. The device can only be asked over
    // I2C, which the worker does, so nothing else is touched here.
    shared = (I2CHidInterruptShared_t*)INTERRUPT_RESOURCE(resources, 0);

    // The count is written before the signal, so the module always finds
    // it after the wake-up. EventSignal returns OS_EINCOMPLETE when it
    // raised the event counter and OS_EOK when an earlier signal already
    // raised it. Both mean the event is signaled.
    atomic_fetch_add(&shared->Interrupts, 1);
    signalStatus = interruptTable->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        atomic_fetch_add(&shared->Failures, 1);
    }

    // The handler can't tell whether the device raised the line, as that
    // needs an I2C read. The driver refuses a line that the bus shares, so
    // no other handler waits behind this answer. A level line stays masked
    // after it until the worker has read the device. That also holds after a
    // failed signal, as an unmasked line would fire without end.
    return IRQSTATUS_HANDLED;
}

oserr_t
I2CHidInterruptQueryLine(
    _In_  uuid_t        device,
    _In_  uint32_t      index,
    _Out_ I2CHidLine_t* line)
{
    struct DeviceInterruptSourceQuery query = { .Index = index };
    oserr_t                           status;

    // Every field but Index must be zero, the bus fills them in.
    status = OSDeviceIOCtl(device, OSIOCTLREQUEST_INTERRUPT_QUERY, &query, sizeof(query));
    if (status != OS_EOK) {
        return status;
    }

    line->Gsiv = (uint32_t)query.Line.Line;
    line->Trigger = (query.Line.AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) ?
        I2C_HID_LINE_LEVEL : I2C_HID_LINE_EDGE;
    line->Sharing = (query.Line.AcpiConform & INTERRUPT_ACPICONFORM_SHAREABLE) ?
        I2C_HID_LINE_SHAREABLE : I2C_HID_LINE_EXCLUSIVE;
    return OS_EOK;
}

static oserr_t
__CloseDescriptor(
    _In_ int    descriptor,
    _In_ uuid_t device)
{
    if (close(descriptor)) {
        WARNING("HID %u: closing the event descriptor failed: %i", device, errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__EventOpen(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device,
    _In_    const char*        name)
{
    int nonBlocking = 1;
    int result;

    interrupt->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (interrupt->EventDescriptor < 0) {
        ERROR("HID %u: %s: setting up the interrupt failed: creating the event descriptor failed (%i)",
              device, name, errno);
        return OS_EUNKNOWN;
    }

    // The module's event loop reads the descriptor, and must never block
    // waiting for a signal.
    result = ioctl(interrupt->EventDescriptor, FIONBIO, &nonBlocking);
    if (result) {
        ERROR("HID %u: %s: setting up the interrupt failed: making the event descriptor non-blocking failed (%i)",
              device, name, errno);
        (void)__CloseDescriptor(interrupt->EventDescriptor, device);
        return OS_EUNKNOWN;
    }

    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_ADD,
        interrupt->EventDescriptor,
        &(struct ioset_event) {
            .data.iod = interrupt->EventDescriptor,
            .events = IOSETSYN
        }
    );
    if (result) {
        ERROR("HID %u: %s: setting up the interrupt failed: adding the event descriptor to the I/O set failed (%i)",
              device, name, errno);
        (void)__CloseDescriptor(interrupt->EventDescriptor, device);
        return OS_EUNKNOWN;
    }

    interrupt->State = I2C_HID_INTERRUPT_EVENT_READY;
    return OS_EOK;
}

oserr_t
I2CHidInterruptSetup(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device,
    _In_    const char*        name,
    _In_    uint32_t           index)
{
    // Initialize reads only the ID and the length of the description. An
    // ACPI device is not a PCI function, so the ID is all it needs.
    Device_t description = { .Id = device };
    uint32_t count;
    oserr_t  status;

    atomic_init(&interrupt->Shared.Interrupts, 0);
    atomic_init(&interrupt->Shared.Failures, 0);
    interrupt->Hold = I2C_HID_HOLD_NONE;
    interrupt->SignalFailures = 0;
    interrupt->EventLog = I2C_HID_EVENT_NOT_LOGGED;

    status = __EventOpen(interrupt, device, name);
    if (status != OS_EOK) {
        return status;
    }

    DeviceInterruptInitialize(&interrupt->Source, &description);
    status = DeviceInterruptSelectSource(&interrupt->Source, index);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: setting up interrupt line %u failed: selecting it failed (%u)",
              device, name, index, status);
        return status;
    }

    // The kernel takes only level lines as one-shot lines. The line must not
    // be shared, as it stays masked for as long as a read of the device takes.
    if (interrupt->Trigger == I2C_HID_LINE_LEVEL) {
        interrupt->Source.Flags = INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE;
    }

    // The bus reserves the line with the trigger it chose. For a routed
    // GpioInt pin it first has the GPIO controller's driver connect the pin.
    status = DeviceInterruptAllocate(&interrupt->Source, 1, 1, &count);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: setting up interrupt line %u failed: the bus did not reserve it (%u)",
              device, name, index, status);
        return status;
    }

    // Every setter below refers to vector 0, the only vector of a line.
    status = DeviceInterruptSetDescriptor(&interrupt->Source, 0, interrupt->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: setting up interrupt line %u failed: setting the event descriptor failed (%u)",
              device, name, index, status);
        return status;
    }

    status = DeviceInterruptSetHandler(&interrupt->Source, 0, I2CHidFastInterrupt);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: setting up interrupt line %u failed: setting the fast handler failed (%u)",
              device, name, index, status);
        return status;
    }

    status = DeviceInterruptAddMemoryResource(
        &interrupt->Source,
        0,
        (uintptr_t)&interrupt->Shared,
        sizeof(interrupt->Shared),
        0
    );
    if (status != OS_EOK) {
        ERROR("HID %u: %s: setting up interrupt line %u failed: adding the shared state failed (%u)",
              device, name, index, status);
        return status;
    }

    status = DeviceInterruptEnable(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("HID %u: %s: setting up interrupt line %u failed: enabling delivery failed (%u)",
              device, name, index, status);
        return status;
    }
    interrupt->State = I2C_HID_INTERRUPT_ENABLED;
    return OS_EOK;
}

oserr_t
I2CHidInterruptDone(
    _In_ I2CHidInterrupt_t* interrupt)
{
    return DeviceInterruptAcknowledge(&interrupt->Source);
}

oserr_t
I2CHidInterruptDestroy(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device)
{
    oserr_t status;

    if (interrupt->State == I2C_HID_INTERRUPT_NONE) {
        return OS_EOK;
    }

    // Destroy waits for a running handler to finish. The event descriptor
    // and the shared state must stay valid until it succeeds. It also undoes
    // a partial reservation, and the bus has the pin disconnected.
    status = DeviceInterruptDestroy(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("HID %u: releasing the interrupt failed, keeping its resources: %u", device, status);
        return status;
    }
    interrupt->State = I2C_HID_INTERRUPT_EVENT_READY;
    return OS_EOK;
}

int
I2CHidInterruptDetach(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device)
{
    int descriptor = interrupt->EventDescriptor;
    int result;

    if (interrupt->State == I2C_HID_INTERRUPT_NONE) {
        return -1;
    }

    // The interrupt that signaled the descriptor is gone, so a failure here
    // only means the set may still report the descriptor. The event loop
    // still knows it as a retired descriptor until it is closed.
    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_DEL,
        descriptor,
        &(struct ioset_event) {
            .data.iod = descriptor,
            .events = IOSETSYN
        }
    );
    if (result) {
        WARNING("HID %u: removing the event descriptor from the I/O set failed: %i", device, errno);
    }
    interrupt->State = I2C_HID_INTERRUPT_NONE;
    interrupt->EventDescriptor = -1;
    return descriptor;
}

void
I2CHidInterruptCloseDescriptor(
    _In_ int    descriptor,
    _In_ uuid_t device)
{
    (void)__CloseDescriptor(descriptor, device);
}

bool
I2CHidInterruptIsEvent(
    _In_ const I2CHidInterrupt_t* interrupt,
    _In_ int                      descriptor)
{
    return interrupt->State != I2C_HID_INTERRUPT_NONE && interrupt->EventDescriptor == descriptor;
}

uint32_t
I2CHidInterruptTake(
    _InOut_ I2CHidInterrupt_t* interrupt,
    _In_    uuid_t             device)
{
    unsigned int signal;
    unsigned int failures;
    uint32_t     interrupts;
    int          raised = 0;

    // The counter is 0 or 1. A handler on another core can raise it just
    // before we read it and queue its I/O set event just after. We then take
    // its interrupt in this pass, and its I/O set event finds the counter at
    // 0, so an empty counter is normal.
    // This runs once per interrupt, so only the first failure is logged. A
    // failed read leaves the counter raised, which costs one more wake-up.
    if (ioctl(interrupt->EventDescriptor, FIONREAD, &raised)) {
        if (interrupt->EventLog == I2C_HID_EVENT_NOT_LOGGED) {
            WARNING("HID %u: querying the event descriptor failed: %i (later failures are not logged)",
                    device, errno);
            interrupt->EventLog = I2C_HID_EVENT_LOGGED;
        }
    } else if (raised > 0) {
        // libc does not set errno when this read fails, so it is cleared first.
        errno = 0;
        if (read(interrupt->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal) &&
            interrupt->EventLog == I2C_HID_EVENT_NOT_LOGGED) {
            WARNING("HID %u: reading the raised event descriptor failed: %i (later failures are not logged)",
                    device, errno);
            interrupt->EventLog = I2C_HID_EVENT_LOGGED;
        }
    }

    failures = atomic_exchange(&interrupt->Shared.Failures, 0);
    if (failures != 0) {
        if (interrupt->SignalFailures == 0) {
            ERROR("HID %u: the fast handler failed %u event signals, later failures are not logged",
                  device, failures);
        }
        interrupt->SignalFailures += failures;
    }

    interrupts = atomic_exchange(&interrupt->Shared.Interrupts, 0);
    if (interrupts != 0 && interrupt->Trigger == I2C_HID_LINE_LEVEL && interrupt->Hold == I2C_HID_HOLD_NONE) {
        interrupt->Hold = I2C_HID_HOLD_ACTIVE;
    }
    return interrupts;
}
