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
 * Interrupt of the card: the fast handler, its setup and its teardown. See
 * interrupt.h.
 */

#include <os/syslog.h>
#include <errno.h>
#include <event.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>

#include "e1000e.h"

DDK_IRQ_HANDLER
irqstatus_t
E1000eFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    E1000eInterruptShared_t*  shared = (E1000eInterruptShared_t*)INTERRUPT_RESOURCE(resources, 0);
    DeviceIo_t*               registers = INTERRUPT_IOSPACE(resources, 0);
    unsigned int              failures = 0;
    uint32_t                  causes;
    oserr_t                   status;

    // The read clears the causes on the card.
    causes = (uint32_t)interruptTable->ReadIoSpace(registers, E1000E_ICR, E1000E_REGISTER_SIZE);

    // Other devices can share an INTx line, and INT_ASSERTED says whether this
    // card raised it. A card that is gone reads as all ones. It raised nothing
    // either, and must not keep the interrupt from the other devices. An MSI
    // only comes from this card, so the bit is not checked then, as in Linux
    // (e1000_intr and e1000_intr_msi).
    if (shared->Mode == INTERRUPT_STRATEGY_INTx &&
        (!(causes & E1000E_ICR_INT_ASSERTED) || causes == E1000E_ALL_BITS)) {
        return IRQSTATUS_NOT_HANDLED;
    }

    // Every cause goes off until the service has emptied the rings. A cause
    // that happens meanwhile stays in ICR.
    status = interruptTable->WriteIoSpace(registers, E1000E_IMC, E1000E_ALL_BITS, E1000E_REGISTER_SIZE);
    if (status != OS_EOK) {
        failures++;
    }

    // The write is posted, and a cause that came after the read of ICR keeps
    // the INTx line raised until the write arrives. The read waits for that, so
    // the interrupt does not come again at once.
    if (shared->Mode == INTERRUPT_STRATEGY_INTx) {
        (void)interruptTable->ReadIoSpace(registers, E1000E_STATUS, E1000E_REGISTER_SIZE);
    }

    // INT_ASSERTED is always recorded. It tells the service to switch the
    // causes on again, also if an MSI finds no cause in ICR.
    atomic_fetch_or(&shared->Causes, causes | E1000E_ICR_INT_ASSERTED);

    // OS_EINCOMPLETE says that this signal raised the event, and OS_EOK that it
    // was raised already. After a lost signal the regular pass finds the causes.
    status = interruptTable->EventSignal(resources->HandleResource);
    if (status != OS_EOK && status != OS_EINCOMPLETE) {
        failures++;
    }

    if (failures != 0) {
        atomic_fetch_add(&shared->Failures, failures);
    }
    return IRQSTATUS_HANDLED;
}

/**
 * Close the event descriptor. Its number cannot be used afterwards, also when
 * the close fails, so a failure is only logged.
 */
static void
__CloseDescriptor(
    _In_ E1000eController_t* controller)
{
    if (close(controller->Interrupt.EventDescriptor)) {
        WARNING("e1000e %u: closing the interrupt event failed (errno %i)", controller->Device->Base.Id, errno);
    }
}

/**
 * Add the event descriptor to the I/O set of the module loop, or remove it.
 * The loop passes the descriptor on to OnEvent when the event is signaled.
 * @param operation IOSET_ADD or IOSET_DEL.
 * @return Zero, or the error of ioset_ctrl.
 */
static int
__UpdateLoop(
    _In_ E1000eController_t* controller,
    _In_ int                 operation)
{
    struct ioset_event event = {
        .events = IOSETSYN,
        .data.iod = controller->Interrupt.EventDescriptor
    };

    return ioset_ctrl(
        gracht_server_get_aio_handle(EthernetServer()),
        operation,
        controller->Interrupt.EventDescriptor,
        &event
    );
}

static oserr_t
__OpenEvent(
    _InOut_ E1000eController_t* controller)
{
    E1000eInterrupt_t* interrupt = &controller->Interrupt;
    uuid_t             deviceId = controller->Device->Base.Id;
    int                nonBlocking = 1;
    int                result;

    interrupt->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (interrupt->EventDescriptor < 0) {
        ERROR("e1000e %u: creating the interrupt event failed (errno %i)", deviceId, errno);
        return OS_EUNKNOWN;
    }

    // The service reads the descriptor with the adapter lock held, so a read
    // must never wait for a signal.
    result = ioctl(interrupt->EventDescriptor, FIONBIO, &nonBlocking);
    if (result) {
        ERROR("e1000e %u: making the interrupt event non-blocking failed: %i", deviceId, result);
        __CloseDescriptor(controller);
        return OS_EUNKNOWN;
    }

    result = __UpdateLoop(controller, IOSET_ADD);
    if (result) {
        ERROR("e1000e %u: adding the interrupt event to the I/O set failed: %i", deviceId, result);
        __CloseDescriptor(controller);
        return OS_EUNKNOWN;
    }
    interrupt->State = E1000E_INTERRUPT_EVENT_READY;
    return OS_EOK;
}

/**
 * Give the allocated interrupt its event, its handler and the memory that the
 * handler may reach.
 */
static oserr_t
__InstallHandler(
    _InOut_ E1000eController_t* controller)
{
    E1000eInterrupt_t* interrupt = &controller->Interrupt;
    uuid_t             deviceId = controller->Device->Base.Id;
    oserr_t            status;

    // There is one vector, so every index is zero.
    status = DeviceInterruptSetDescriptor(&interrupt->Source, 0, interrupt->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("e1000e %u: setting the interrupt event failed: %u", deviceId, status);
        return status;
    }

    status = DeviceInterruptSetHandler(&interrupt->Source, 0, E1000eFastInterrupt);
    if (status != OS_EOK) {
        ERROR("e1000e %u: setting the interrupt handler failed: %u", deviceId, status);
        return status;
    }

    status = DeviceInterruptAddIoResource(&interrupt->Source, 0, &controller->Registers);
    if (status != OS_EOK) {
        ERROR("e1000e %u: giving the registers to the interrupt handler failed: %u", deviceId, status);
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
        ERROR("e1000e %u: giving the shared memory to the interrupt handler failed: %u", deviceId, status);
    }
    return status;
}

oserr_t
E1000eInterruptRegister(
    _InOut_ E1000eController_t* controller,
    _In_    uint32_t            modes)
{
    E1000eInterrupt_t* interrupt = &controller->Interrupt;
    uuid_t             deviceId = controller->Device->Base.Id;
    uint32_t           count;
    oserr_t            status;

    atomic_init(&interrupt->Shared.Causes, 0);
    atomic_init(&interrupt->Shared.Failures, 0);
    status = __OpenEvent(controller);
    if (status != OS_EOK) {
        return status;
    }

    DeviceInterruptInitialize(&interrupt->Source, &controller->Device->Base);
    status = DeviceInterruptAllocatePci(&interrupt->Source, 1, 1, modes, &count);
    if (status != OS_EOK) {
        ERROR("e1000e %u: allocating an interrupt failed: %u", deviceId, status);
        return status;
    }
    interrupt->Shared.Mode = DeviceInterruptGetPciMode(&interrupt->Source);

    status = __InstallHandler(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceInterruptEnable(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("e1000e %u: enabling the interrupt failed: %u", deviceId, status);
        return status;
    }
    interrupt->State = E1000E_INTERRUPT_ENABLED;
    NOTICE("e1000e %u: using an %s interrupt", deviceId,
        interrupt->Shared.Mode == INTERRUPT_STRATEGY_MSI ? "MSI" : "INTx");
    return OS_EOK;
}

oserr_t
E1000eInterruptUnregister(
    _InOut_ E1000eController_t* controller)
{
    E1000eInterrupt_t* interrupt = &controller->Interrupt;
    uuid_t             deviceId = controller->Device->Base.Id;
    int                result;
    oserr_t            status;

    if (interrupt->State == E1000E_INTERRUPT_NONE) {
        return OS_EOK;
    }

    // The release waits for a handler that is still running. The event and the
    // shared memory must stay until it has succeeded.
    status = DeviceInterruptDestroy(&interrupt->Source);
    if (status != OS_EOK) {
        ERROR("e1000e %u: releasing the interrupt failed: %u", deviceId, status);
        return status;
    }

    // Nothing signals the event any more, so a failure here is only logged.
    result = __UpdateLoop(controller, IOSET_DEL);
    if (result) {
        WARNING("e1000e %u: removing the interrupt event from the I/O set failed: %i", deviceId, result);
    }
    __CloseDescriptor(controller);
    interrupt->State = E1000E_INTERRUPT_NONE;
    return OS_EOK;
}

bool
E1000eInterruptIsEvent(
    _In_ const E1000eController_t* controller,
    _In_ int                       descriptor)
{
    return controller->Interrupt.State != E1000E_INTERRUPT_NONE &&
           controller->Interrupt.EventDescriptor == descriptor;
}

void
E1000eInterruptResetEvent(
    _In_ E1000eController_t* controller)
{
    int          descriptor = controller->Interrupt.EventDescriptor;
    int          raised = 0;
    unsigned int signal;

    // The event can be back at zero already. A regular pass takes the causes
    // without the event, and a handler can signal while this function runs. The
    // wake-up of that signal then finds nothing to read.
    if (ioctl(descriptor, FIONREAD, &raised)) {
        WARNING("e1000e %u: querying the interrupt event failed (errno %i)", controller->Device->Base.Id, errno);
        return;
    }
    if (raised <= 0) {
        return;
    }

    // libc does not set errno when this read fails, so it is cleared first.
    errno = 0;
    if (read(descriptor, &signal, sizeof(signal)) != sizeof(signal)) {
        WARNING("e1000e %u: reading the interrupt event failed (errno %i)", controller->Device->Base.Id, errno);
    }
}

uint32_t
E1000eInterruptTakeCauses(
    _InOut_ E1000eController_t* controller)
{
    E1000eInterrupt_t* interrupt = &controller->Interrupt;
    unsigned int       failures;

    if (interrupt->State != E1000E_INTERRUPT_ENABLED) {
        if (controller->Queues.State != E1000E_QUEUES_RUNNING || controller->Link.State == E1000E_LINK_LOST) {
            return 0;
        }

        // INT_ASSERTED can be set here too, but no handler switched the causes
        // off.
        return E1000eRegisterRead(&controller->Registers, E1000E_ICR) & ~E1000E_ICR_INT_ASSERTED;
    }

    failures = atomic_exchange(&interrupt->Shared.Failures, 0);
    if (failures != 0) {
        ERROR("e1000e %u: %u register writes or event signals failed in the interrupt handler",
            controller->Device->Base.Id, failures);
    }
    return atomic_exchange(&interrupt->Shared.Causes, 0);
}

oserr_t
E1000eInterruptEnableCauses(
    _In_ E1000eController_t* controller)
{
    if (controller->Interrupt.State != E1000E_INTERRUPT_ENABLED ||
        controller->Queues.State != E1000E_QUEUES_RUNNING) {
        return OS_EOK;
    }
    return E1000eMacWrite(controller, E1000E_IMS, E1000E_INTERRUPT_CAUSES | controller->Family->ExtraCauses);
}
