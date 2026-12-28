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
 * The interrupt of a DesignWare I2C controller. See interrupt.h.
 */

#include <ddk/interrupts/pci.h>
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
DesignwareFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
    InterruptResourceTable_t*    resources = context;
    DesignwareInterruptShared_t* shared;
    DeviceIo_t*                  registers;
    uint32_t                     enable;
    uint32_t                     events;
    oserr_t                      signalStatus;
    unsigned int                 failures = 0;

    // The handler can only reach the resources that were registered for it.
    registers = INTERRUPT_IOSPACE(resources, 0);
    shared = (DesignwareInterruptShared_t*)INTERRUPT_RESOURCE(resources, 0);

    enable = (uint32_t)interruptTable->ReadIoSpace(registers, DW_ENABLE, DESIGNWARE_REGISTER_SIZE);
    if (!(enable & DW_ENABLE_ON)) {
        return IRQSTATUS_NOT_HANDLED;
    }

    events = (uint32_t)interruptTable->ReadIoSpace(registers, DW_EVENTS, DESIGNWARE_REGISTER_SIZE);
    if (events == 0 || events == DESIGNWARE_NO_ANSWER) {
        return IRQSTATUS_NOT_HANDLED;
    }

    // The events stay pending until the module has moved the bytes, so they are turned off
    // here. The module clears them, as the source of an abort must be read before.
    if (interruptTable->WriteIoSpace(registers, DW_EVENT_MASK, 0, DESIGNWARE_REGISTER_SIZE) != OS_EOK) {
        failures++;
    }

    // The read makes sure that the write has reached the core before the kernel looks at the
    // line again.
    (void)interruptTable->ReadIoSpace(registers, DW_EVENT_MASK, DESIGNWARE_REGISTER_SIZE);

    // OS_EINCOMPLETE says that this signal raised the event, and OS_EOK that it was raised
    // already.
    signalStatus = interruptTable->EventSignal(resources->HandleResource);
    if (signalStatus != OS_EOK && signalStatus != OS_EINCOMPLETE) {
        failures++;
    }

    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }
    return IRQSTATUS_HANDLED;
}

// Closes the event descriptor. Its number can't be used afterwards, also when the close
// fails, so a failure is only logged.
static void
__CloseDescriptor(
    _In_ const DesignwareInterrupt_t* interrupt,
    _In_ const char*                  name)
{
    if (close(interrupt->EventDescriptor)) {
        WARNING("designware-i2c: %s: closing the interrupt event failed (%i)", name, errno);
    }
}

// Adds the event descriptor to the I/O set of the module's event loop, or removes it.
static int
__UpdateLoop(
    _In_ const DesignwareInterrupt_t* interrupt,
    _In_ int                          operation)
{
    struct ioset_event event = {
        .events = IOSETSYN,
        .data.iod = interrupt->EventDescriptor
    };

    return ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        operation,
        interrupt->EventDescriptor,
        &event
    );
}

static oserr_t
__OpenEvent(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    const char*            name)
{
    int nonBlocking = 1;

    interrupt->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (interrupt->EventDescriptor < 0) {
        ERROR("designware-i2c: %s: creating the interrupt event failed (%i)", name, errno);
        return OS_EUNKNOWN;
    }

    // The module reads the descriptor with its lock held, so a read must never wait.
    if (ioctl(interrupt->EventDescriptor, FIONBIO, &nonBlocking)) {
        ERROR("designware-i2c: %s: making the interrupt event non-blocking failed (%i)", name, errno);
        __CloseDescriptor(interrupt, name);
        return OS_EUNKNOWN;
    }

    if (__UpdateLoop(interrupt, IOSET_ADD)) {
        ERROR("designware-i2c: %s: adding the interrupt event to the I/O set failed (%i)", name, errno);
        __CloseDescriptor(interrupt, name);
        return OS_EUNKNOWN;
    }
    interrupt->State = DESIGNWARE_INTERRUPT_EVENT_READY;
    return OS_EOK;
}

// Gives the reserved line its event, its handler and what the handler may reach. There is
// one vector, so every index is 0.
static oserr_t
__InstallHandler(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    const char*            name,
    _In_    DeviceIo_t*            registers)
{
    oserr_t status;

    status = DeviceInterruptSetDescriptor(&interrupt->Source, 0, interrupt->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: setting the interrupt event failed: %u", name, status);
        return status;
    }

    status = DeviceInterruptSetHandler(&interrupt->Source, 0, DesignwareFastInterrupt);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: setting the fast handler failed: %u", name, status);
        return status;
    }

    status = DeviceInterruptAddIoResource(&interrupt->Source, 0, registers);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: giving the registers to the fast handler failed: %u", name, status);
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
        ERROR("designware-i2c: %s: giving the shared memory to the fast handler failed: %u", name, status);
    }
    return status;
}

oserr_t
DesignwareInterruptSetUp(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    BusDevice_t*           device,
    _In_    const char*            name,
    _In_    DeviceIo_t*            registers)
{
    uint32_t count;
    oserr_t  status;

    atomic_init(&interrupt->Shared.Failures, 0);
    status = __OpenEvent(interrupt, name);
    if (status != OS_EOK) {
        return status;
    }

    DeviceInterruptInitialize(&interrupt->Source, &device->Base);
    status = DeviceInterruptAllocatePci(&interrupt->Source, 1, 1, INTERRUPT_STRATEGY_INTx, &count);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: reserving the INTx line failed: %u", name, status);
        return status;
    }

    status = __InstallHandler(interrupt, name, registers);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceInterruptEnable(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: enabling the interrupt failed: %u", name, status);
        return status;
    }
    interrupt->State = DESIGNWARE_INTERRUPT_ENABLED;
    return OS_EOK;
}

oserr_t
DesignwareInterruptRelease(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    const char*            name)
{
    oserr_t status;

    if (interrupt->State == DESIGNWARE_INTERRUPT_NONE) {
        return OS_EOK;
    }

    // This waits for a handler that is still running, and also undoes a partial
    // reservation. The event and the shared memory must stay until it has succeeded.
    status = DeviceInterruptDestroy(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: releasing the interrupt failed, its resources stay: %u", name, status);
        return status;
    }

    // Nothing signals the event any more, so a failure is only logged.
    if (__UpdateLoop(interrupt, IOSET_DEL)) {
        WARNING("designware-i2c: %s: removing the interrupt event from the I/O set failed (%i)", name, errno);
    }
    __CloseDescriptor(interrupt, name);
    interrupt->State = DESIGNWARE_INTERRUPT_NONE;
    return OS_EOK;
}

// Resets the event counter when it is raised. An empty counter is normal: a handler on
// another core can raise it just before this read, and its event then comes after it.
static int
__ResetEvent(
    _In_ const DesignwareInterrupt_t* interrupt)
{
    unsigned int signal;
    int          raised = 0;

    if (ioctl(interrupt->EventDescriptor, FIONREAD, &raised)) {
        return -1;
    }
    if (raised <= 0) {
        return 0;
    }
    return read(interrupt->EventDescriptor, &signal, sizeof(signal)) == sizeof(signal) ? 0 : -1;
}

void
DesignwareInterruptTakeEvent(
    _InOut_ DesignwareInterrupt_t* interrupt,
    _In_    const char*            name)
{
    unsigned int failures;

    if (__ResetEvent(interrupt) != 0 && !(interrupt->Logged & DESIGNWARE_INTERRUPT_LOGGED_READ)) {
        WARNING("designware-i2c: %s: reading the interrupt event failed (%i), later failures are not logged", name,
                errno);
        interrupt->Logged |= DESIGNWARE_INTERRUPT_LOGGED_READ;
    }

    failures = atomic_exchange(&interrupt->Shared.Failures, 0);
    if (failures != 0 && !(interrupt->Logged & DESIGNWARE_INTERRUPT_LOGGED_HANDLER)) {
        ERROR("designware-i2c: %s: the fast handler failed %u register writes or signals, later failures are not "
              "logged", name, failures);
        interrupt->Logged |= DESIGNWARE_INTERRUPT_LOGGED_HANDLER;
    }
}
