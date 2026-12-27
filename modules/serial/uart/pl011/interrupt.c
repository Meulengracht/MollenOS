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
 * PL011 interrupt: the fast handler, its setup and its teardown. See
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
Pl011FastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    Pl011InterruptShared_t*   shared;
    DeviceIo_t*               registers;
    uint32_t                  causes;
    oserr_t                   signalStatus;
    unsigned int              failures = 0;

    // This handler can only reach the resources registered for it. Resource
    // 0 is the register window, and memory resource 0 is the shared state.
    registers = INTERRUPT_IOSPACE(resources, 0);
    shared = (Pl011InterruptShared_t*)INTERRUPT_RESOURCE(resources, 0);

    causes = (uint32_t)interruptTable->ReadIoSpace(registers, PL011_MIS, PL011_REGISTER_SIZE);
    if (causes == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }

    // The receive causes stay active until the FIFO is read, and the
    // transmit cause until the FIFO is written. Only the module does that,
    // so every cause is turned off here or the line would stay raised. The
    // module turns the wanted causes back on when it is done.
    if (interruptTable->WriteIoSpace(registers, PL011_IMSC, 0, PL011_REGISTER_SIZE) != OS_EOK) {
        failures++;
    }

    // Reading a register back makes sure the write reached the port before
    // the interrupt controller looks at the line again.
    (void)interruptTable->ReadIoSpace(registers, PL011_MIS, PL011_REGISTER_SIZE);

    // EventSignal returns OS_EINCOMPLETE when it raised the event counter,
    // and OS_EOK when an earlier signal already raised it. Both mean the
    // event is signaled.
    atomic_fetch_or(&shared->Causes, causes);
    signalStatus = interruptTable->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        failures++;
    }

    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }
    return IRQSTATUS_HANDLED;
}

static oserr_t
__CloseDescriptor(
    _In_ int    descriptor,
    _In_ uuid_t device)
{
    int result;

    result = close(descriptor);
    if (result) {
        WARNING("PL011 %u: closing the event descriptor failed: %i", device, errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__EventOpen(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device)
{
    int nonBlocking = 1;
    int result;

    interrupt->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (interrupt->EventDescriptor < 0) {
        ERROR("PL011 %u: creating the event descriptor failed: %i", device, errno);
        return OS_EUNKNOWN;
    }

    // The module reads the descriptor while it holds the port lock, so it
    // must never block waiting for a signal.
    result = ioctl(interrupt->EventDescriptor, FIONBIO, &nonBlocking);
    if (result) {
        ERROR("PL011 %u: making the event descriptor non-blocking failed: %i", device, errno);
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
        ERROR("PL011 %u: adding the event descriptor to the I/O set failed: %i", device, errno);
        (void)__CloseDescriptor(interrupt->EventDescriptor, device);
        return OS_EUNKNOWN;
    }

    interrupt->State = PL011_INTERRUPT_EVENT_READY;
    return OS_EOK;
}

oserr_t
Pl011InterruptRegister(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device,
    _In_    DeviceIo_t*       registers)
{
    // Initialize reads only the ID and the length of the description. A
    // platform device is not a PCI function, so the ID is all it needs.
    Device_t description = { .Id = device };
    uint32_t count;
    oserr_t  status;

    atomic_init(&interrupt->Shared.Causes, 0);
    atomic_init(&interrupt->Shared.Failures, 0);

    status = __EventOpen(interrupt, device);
    if (status != OS_EOK) {
        return status;
    }

    DeviceInterruptInitialize(&interrupt->Source, &description);
    status = DeviceInterruptSelectSource(&interrupt->Source, PL011_INTERRUPT_INDEX);
    if (status != OS_EOK) {
        ERROR("PL011 %u: selecting interrupt source %u failed: %u", device, PL011_INTERRUPT_INDEX, status);
        return status;
    }

    status = DeviceInterruptAllocate(&interrupt->Source, 1, 1, &count);
    if (status != OS_EOK) {
        ERROR("PL011 %u: reserving interrupt source %u failed: %u", device, PL011_INTERRUPT_INDEX, status);
        return status;
    }

    // Every setter below refers to vector 0, the only vector of a platform
    // interrupt source.
    status = DeviceInterruptSetDescriptor(&interrupt->Source, 0, interrupt->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("PL011 %u: setting the event descriptor failed: %u", device, status);
        return status;
    }

    status = DeviceInterruptSetHandler(&interrupt->Source, 0, Pl011FastInterrupt);
    if (status != OS_EOK) {
        ERROR("PL011 %u: setting the fast handler failed: %u", device, status);
        return status;
    }

    status = DeviceInterruptAddIoResource(&interrupt->Source, 0, registers);
    if (status != OS_EOK) {
        ERROR("PL011 %u: adding the register window failed: %u", device, status);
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
        ERROR("PL011 %u: adding the shared state failed: %u", device, status);
        return status;
    }

    status = DeviceInterruptEnable(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("PL011 %u: enabling interrupt delivery failed: %u", device, status);
        return status;
    }
    interrupt->State = PL011_INTERRUPT_ENABLED;
    return OS_EOK;
}

oserr_t
Pl011InterruptUnregister(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device)
{
    oserr_t status;
    int     result;

    if (interrupt->State == PL011_INTERRUPT_NONE) {
        return OS_EOK;
    }

    // Destroy waits for a running handler to finish. The event descriptor
    // and the shared state must stay valid until it succeeds.
    status = DeviceInterruptDestroy(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("PL011 %u: releasing the interrupt failed, keeping its resources: %u", device, status);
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
        WARNING("PL011 %u: removing the event descriptor from the I/O set failed: %i", device, errno);
    }
    (void)__CloseDescriptor(interrupt->EventDescriptor, device);
    interrupt->State = PL011_INTERRUPT_NONE;
    return OS_EOK;
}

bool
Pl011InterruptIsEvent(
    _In_ const Pl011Interrupt_t* interrupt,
    _In_ int                     descriptor)
{
    return interrupt->State != PL011_INTERRUPT_NONE && interrupt->EventDescriptor == descriptor;
}

uint32_t
Pl011InterruptTakeCauses(
    _InOut_ Pl011Interrupt_t* interrupt,
    _In_    uuid_t            device)
{
    unsigned int signal;
    unsigned int failures;
    int          raised = 0;

    // The counter is 0 or 1. A handler on another core can raise it just
    // before we read it and queue its I/O set event just after. We then take
    // its causes in this pass, and its event finds the counter at 0, so an
    // empty counter is normal.
    if (ioctl(interrupt->EventDescriptor, FIONREAD, &raised)) {
        WARNING("PL011 %u: querying the event descriptor failed: %i", device, errno);
    } else if (raised > 0) {
        // libc does not set errno when this read fails, so it is cleared first.
        errno = 0;
        if (read(interrupt->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal)) {
            WARNING("PL011 %u: reading the raised event descriptor failed: %i", device, errno);
        }
    }

    failures = atomic_exchange(&interrupt->Shared.Failures, 0);
    if (failures != 0) {
        ERROR("PL011 %u: the fast handler failed %u register writes or signals", device, failures);
    }
    return atomic_exchange(&interrupt->Shared.Causes, 0);
}
