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
 * NVMe interrupt vectors, the fast handler and the interrupt event. See
 * nvme.h for the interface, and "Interrupts" in docs/nvme-driver-design.md.
 *
 * NVMe has no interrupt status register. With MSI-X a message only arrives
 * when a queue has new completion entries, and nothing needs acknowledging,
 * so the handler only signals the event. With single-message MSI the handler
 * also masks the message (INTMS), and the event unmasks it (INTMC) after the
 * completion queues were drained. INTx is not used: a handler on a shared
 * line could not tell whether the interrupt was its own.
 */

#define __TRACE
#include <ddk/interrupts/pci.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <event.h>
#include <gracht/server.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>

#include "nvme.h"

extern gracht_server_t* __crt_get_module_server(void);

// Vector 0 serves the admin queue and vector 1 the I/O queue. With one
// vector, or with MSI, both queues share vector 0: the MSI mask (INTMS) the
// handler sets only covers message 0.
#define __VECTORS_MINIMUM 1U
#define __VECTORS_WANTED  2U

// Runs in the kernel's interrupt context. Only the resource table may be
// used: no driver globals, no string literals, no library calls.
DDK_IRQ_HANDLER
irqstatus_t
NvmeInterruptHandler(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ InterruptResourceTable_t* resourceTable)
{
    NvmeInterruptResource_t* resource = (NvmeInterruptResource_t*)INTERRUPT_RESOURCE(resourceTable, 0);
    DeviceIo_t*              registers = INTERRUPT_IOSPACE(resourceTable, 0);

    if (resource->Mode == INTERRUPT_STRATEGY_MSI) {
        interruptTable->WriteIoSpace(registers, NVME_REG_INTMS, NVME_INTERRUPT_VECTOR0, sizeof(uint32_t));
    }
    interruptTable->EventSignal(resourceTable->HandleResource);
    return IRQSTATUS_HANDLED;
}

static oserr_t
__CreateEvent(
    _In_ NvmeController_t* controller)
{
    int enable = 1;
    int status;

    // The fast handler signals this event. The module main loop then calls
    // OnEvent, which drains the completion queues.
    controller->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (controller->EventDescriptor < 0) {
        ERROR("NVMe %u: creating the interrupt event failed", controller->Device->Base.Id);
        return OS_EUNKNOWN;
    }

    status = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_ADD,
        controller->EventDescriptor,
        &(struct ioset_event) {
            .data.context = (void*)(uintptr_t)controller->Device->Base.Id,
            .events = IOSETSYN
        }
    );
    if (status) {
        ERROR("NVMe %u: adding the interrupt event to the I/O set failed: %i", controller->Device->Base.Id, status);
        if (close(controller->EventDescriptor)) {
            WARNING("NVMe %u: closing the interrupt event failed", controller->Device->Base.Id);
        }
        controller->EventDescriptor = -1;
        return OS_EUNKNOWN;
    }

    // OnEvent checks the counter before it reads it, and must never wait.
    status = ioctl(controller->EventDescriptor, FIONBIO, &enable);
    if (status) {
        WARNING("NVMe %u: making the interrupt event non-blocking failed: %i", controller->Device->Base.Id, status);
    }
    return OS_EOK;
}

static oserr_t
__SetupVector(
    _In_ NvmeController_t* controller,
    _In_ uint32_t          vector)
{
    oserr_t status;

    status = DeviceInterruptSetDescriptor(&controller->Interrupt, vector, controller->EventDescriptor);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceInterruptSetHandler(&controller->Interrupt, vector, (InterruptHandler_t)NvmeInterruptHandler);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceInterruptAddIoResource(&controller->Interrupt, vector, &controller->Registers);
    if (status != OS_EOK) {
        return status;
    }

    return DeviceInterruptAddMemoryResource(
        &controller->Interrupt,
        vector,
        (uintptr_t)&controller->InterruptResource,
        sizeof(controller->InterruptResource),
        0
    );
}

oserr_t
NvmeInterruptSetup(
    _In_ NvmeController_t* controller)
{
    oserr_t  status;
    oserr_t  cleanup;
    uint32_t vector;

    status = __CreateEvent(controller);
    if (status != OS_EOK) {
        return status;
    }

    DeviceInterruptInitialize(&controller->Interrupt, &controller->Device->Base);
    status = DeviceInterruptAllocatePci(
        &controller->Interrupt,
        __VECTORS_MINIMUM,
        __VECTORS_WANTED,
        INTERRUPT_STRATEGY_MSIX | INTERRUPT_STRATEGY_MSI,
        &controller->VectorCount
    );
    if (status != OS_EOK) {
        ERROR("NVMe %u: allocating MSI-X or MSI vectors failed: %u", controller->Device->Base.Id, status);
        goto cleanup;
    }
    controller->InterruptResource.Mode = DeviceInterruptGetPciMode(&controller->Interrupt);

    for (vector = 0; vector < controller->VectorCount; vector++) {
        status = __SetupVector(controller, vector);
        if (status != OS_EOK) {
            ERROR("NVMe %u: setting up interrupt vector %u failed: %u", controller->Device->Base.Id, vector, status);
            goto cleanup;
        }
    }

    // The controller is still disabled, so nothing can raise an interrupt
    // before the handlers are in place.
    status = DeviceInterruptEnable(&controller->Interrupt);
    if (status != OS_EOK) {
        ERROR("NVMe %u: enabling the interrupt vectors failed: %u", controller->Device->Base.Id, status);
        goto cleanup;
    }

    controller->IoVector = 0;
    if (controller->InterruptResource.Mode == INTERRUPT_STRATEGY_MSIX && controller->VectorCount >= 2) {
        controller->IoVector = 1;
    }

    NOTICE("NVMe %u: %u %s vector(s), I/O queue on vector %u", controller->Device->Base.Id,
        controller->VectorCount, controller->InterruptResource.Mode == INTERRUPT_STRATEGY_MSIX ? "MSI-X" : "MSI",
        controller->IoVector);
    controller->Setup = NvmeSetupInterrupts;
    return OS_EOK;

cleanup:
    cleanup = NvmeInterruptDestroy(controller);
    if (cleanup != OS_EOK) {
        // The interrupt keeps the event open. The controller is released
        // by the teardown, which tries again.
        controller->Setup = NvmeSetupInterrupts;
    }
    return status;
}

oserr_t
NvmeInterruptDestroy(
    _In_ NvmeController_t* controller)
{
    oserr_t status;
    int     result;

    // Waits for a running handler, so the event and the resources can go.
    status = DeviceInterruptDestroy(&controller->Interrupt);
    if (status != OS_EOK) {
        ERROR("NVMe %u: releasing the interrupt vectors failed, keeping the event: %u",
            controller->Device->Base.Id, status);
        return status;
    }
    controller->VectorCount = 0;

    // A failed removal from the I/O set is only logged. The event is closed
    // either way.
    if (controller->EventDescriptor >= 0) {
        result = ioset_ctrl(
            gracht_server_get_aio_handle(__crt_get_module_server()),
            IOSET_DEL,
            controller->EventDescriptor,
            &(struct ioset_event) {
                .data.context = (void*)(uintptr_t)controller->Device->Base.Id,
                .events = IOSETSYN
            }
        );
        if (result) {
            WARNING("NVMe %u: removing the interrupt event from the I/O set failed: %i",
                controller->Device->Base.Id, result);
        }

        result = close(controller->EventDescriptor);
        if (result) {
            WARNING("NVMe %u: closing the interrupt event failed: %i", controller->Device->Base.Id, result);
        }
        controller->EventDescriptor = -1;
    }
    return OS_EOK;
}

void
NvmeInterruptUnmask(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    if (controller->InterruptResource.Mode != INTERRUPT_STRATEGY_MSI) {
        return;
    }
    
    status = DeviceIoWrite(&controller->Registers, NVME_REG_INTMC, NVME_INTERRUPT_VECTOR0, sizeof(uint32_t));
    if (status != OS_EOK) {
        ERROR("NVMe %u: unmasking the MSI message failed: %u", controller->Device->Base.Id, status);
    }
}
