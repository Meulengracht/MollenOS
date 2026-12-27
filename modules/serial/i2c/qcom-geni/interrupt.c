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
 * GENI I2C interrupt: the fast handler, its setup and its teardown. See
 * interrupt.h.
 */

#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <errno.h>
#include <event.h>
#include <gracht/server.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>

#include "interrupt.h"
#include "registers.h"

extern gracht_server_t* __crt_get_module_server(void);

DDK_IRQ_HANDLER
irqstatus_t
GeniFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    GeniInterruptShared_t*    shared;
    DeviceIo_t*               registers;
    uint32_t                  events;
    uint32_t                  enabled;
    oserr_t                   signalStatus;
    unsigned int              failures = 0;

    // This handler can only reach the resources registered for it. Resource
    // 0 is the register range, and memory resource 0 is the shared state.
    registers = INTERRUPT_IOSPACE(resources, 0);
    shared = (GeniInterruptShared_t*)INTERRUPT_RESOURCE(resources, 0);

    // STATUS shows every event, also those that are off. Only the enabled
    // ones raise the line.
    events = (uint32_t)interruptTable->ReadIoSpace(registers, SE_GENI_M_IRQ_STATUS, GENI_REGISTER_SIZE);
    enabled = (uint32_t)interruptTable->ReadIoSpace(registers, SE_GENI_M_IRQ_EN, GENI_REGISTER_SIZE);
    if ((events & enabled) == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }

    // The FIFO watermark events stay pending until the module moves the
    // bytes, so every event is turned off here or the level line would stay
    // high. The module turns them back on when it is done.
    if (interruptTable->WriteIoSpace(registers, SE_GENI_M_IRQ_EN, 0, GENI_REGISTER_SIZE) != OS_EOK) {
        failures++;
    }

    if (interruptTable->WriteIoSpace(registers, SE_GENI_M_IRQ_CLEAR, events, GENI_REGISTER_SIZE) != OS_EOK) {
        failures++;
    }

    // Reading a register back makes sure the writes reached the engine
    // before the interrupt controller looks at the line again.
    (void)interruptTable->ReadIoSpace(registers, SE_GENI_M_IRQ_EN, GENI_REGISTER_SIZE);

    // EventSignal returns OS_EINCOMPLETE when it raised the event counter,
    // and OS_EOK when an earlier signal already raised it. Both mean the
    // event is signaled.
    atomic_fetch_or(&shared->Events, events);
    signalStatus = interruptTable->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        failures++;
    }

    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }
    return IRQSTATUS_HANDLED;
}

// Tells whether a line of the interrupt is due: true the first time only.
static bool
__FirstTime(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uint32_t         line)
{
    if (interrupt->Logged & line) {
        return false;
    }
    interrupt->Logged |= line;
    return true;
}

static oserr_t
__CloseDescriptor(
    _In_ int    descriptor,
    _In_ uuid_t device)
{
    if (close(descriptor)) {
        WARNING("geni-i2c %u: closing the event descriptor failed: %i", device, errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__EventOpen(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device)
{
    int nonBlocking = 1;
    int result;

    interrupt->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (interrupt->EventDescriptor < 0) {
        ERROR("geni-i2c %u: creating the event descriptor failed: %i", device, errno);
        return OS_EUNKNOWN;
    }

    // The module reads the descriptor while it holds the module lock, so it
    // must never block waiting for a signal.
    result = ioctl(interrupt->EventDescriptor, FIONBIO, &nonBlocking);
    if (result) {
        ERROR("geni-i2c %u: making the event descriptor non-blocking failed: %i", device, errno);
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
        ERROR("geni-i2c %u: adding the event descriptor to the I/O set failed: %i", device, errno);
        (void)__CloseDescriptor(interrupt->EventDescriptor, device);
        return OS_EUNKNOWN;
    }

    interrupt->State = GENI_INTERRUPT_EVENT_READY;
    return OS_EOK;
}

oserr_t
GeniInterruptReserve(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device)
{
    // Initialize reads only the ID and the length of the description. An
    // ACPI device is not a PCI function, so the ID is all it needs.
    Device_t description = { .Id = device };
    uint32_t count;
    oserr_t  status;

    atomic_init(&interrupt->Shared.Events, 0);
    atomic_init(&interrupt->Shared.Failures, 0);

    status = __EventOpen(interrupt, device);
    if (status != OS_EOK) {
        return status;
    }

    DeviceInterruptInitialize(&interrupt->Source, &description);
    status = DeviceInterruptSelectSource(&interrupt->Source, GENI_INTERRUPT_INDEX);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: selecting interrupt source %u failed: %u", device, GENI_INTERRUPT_INDEX, status);
        return status;
    }

    // The bus reserves the line with its trigger from _CRS (level, high).
    // Delivery stays off until GeniInterruptEnable.
    status = DeviceInterruptAllocate(&interrupt->Source, 1, 1, &count);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: reserving interrupt source %u failed: %u", device, GENI_INTERRUPT_INDEX, status);
        return status;
    }
    interrupt->State = GENI_INTERRUPT_RESERVED;
    return OS_EOK;
}

oserr_t
GeniInterruptEnable(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device,
    _In_    DeviceIo_t*      registers)
{
    oserr_t status;

    // Every setter below refers to vector 0, the only vector of a line.
    status = DeviceInterruptSetDescriptor(&interrupt->Source, 0, interrupt->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: setting the event descriptor failed: %u", device, status);
        return status;
    }

    status = DeviceInterruptSetHandler(&interrupt->Source, 0, GeniFastInterrupt);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: setting the fast handler failed: %u", device, status);
        return status;
    }

    status = DeviceInterruptAddIoResource(&interrupt->Source, 0, registers);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: adding the register range failed: %u", device, status);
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
        ERROR("geni-i2c %u: adding the shared state failed: %u", device, status);
        return status;
    }

    status = DeviceInterruptEnable(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: enabling interrupt delivery failed: %u", device, status);
        return status;
    }
    interrupt->State = GENI_INTERRUPT_ENABLED;
    return OS_EOK;
}

oserr_t
GeniInterruptRelease(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device)
{
    oserr_t status;
    int     result;

    if (interrupt->State == GENI_INTERRUPT_NONE) {
        return OS_EOK;
    }

    // Destroy waits for a running handler to finish. The event descriptor
    // and the shared state must stay valid until it succeeds. It also
    // undoes a partial reservation.
    status = DeviceInterruptDestroy(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("geni-i2c %u: releasing the interrupt failed, keeping its resources: %u", device, status);
        return status;
    }

    // The descriptor cannot be used after this in any case, and the
    // interrupt that signaled it is gone, so failures are only reported.
    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_DEL,
        interrupt->EventDescriptor,
        &(struct ioset_event) {
            .data.iod = interrupt->EventDescriptor,
            .events = IOSETSYN
        }
    );
    if (result) {
        WARNING("geni-i2c %u: removing the event descriptor from the I/O set failed: %i", device, errno);
    }
    (void)__CloseDescriptor(interrupt->EventDescriptor, device);
    interrupt->State = GENI_INTERRUPT_NONE;
    return OS_EOK;
}

uint32_t
GeniInterruptTakeEvents(
    _InOut_ GeniInterrupt_t* interrupt,
    _In_    uuid_t           device)
{
    unsigned int signal;
    unsigned int failures;
    int          raised = 0;

    // The counter is 0 or 1. A handler on another core can raise it just
    // before we read it and queue its I/O set event just after. We then take
    // its events in this pass, and its I/O set event finds the counter at 0,
    // so an empty counter is normal.
    if (ioctl(interrupt->EventDescriptor, FIONREAD, &raised)) {
        if (__FirstTime(interrupt, GENI_INTERRUPT_LOGGED_QUERY)) {
            WARNING("geni-i2c %u: querying the event descriptor failed (%i), later failures are not logged",
                    device, errno);
        }
    } else if (raised > 0) {
        // libc does not set errno when this read fails, so it is cleared first.
        errno = 0;
        if (read(interrupt->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal) &&
            __FirstTime(interrupt, GENI_INTERRUPT_LOGGED_READ)) {
            WARNING("geni-i2c %u: reading the raised event descriptor failed (%i), later failures are not logged",
                    device, errno);
        }
    }

    failures = atomic_exchange(&interrupt->Shared.Failures, 0);
    if (failures != 0 && __FirstTime(interrupt, GENI_INTERRUPT_LOGGED_HANDLER)) {
        ERROR("geni-i2c %u: the fast handler failed %u register writes or signals, later failures are not logged",
              device, failures);
    }
    return atomic_exchange(&interrupt->Shared.Events, 0);
}
