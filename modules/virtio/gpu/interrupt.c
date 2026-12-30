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
 * VirtIO-GPU PCI interrupt registration
 * - Sets up a single PCI MSI-X, MSI, or INTx route using an event descriptor
 *   attached to the module server I/O set.
 */

#include <ddk/interrupts/pci.h>
#include <event.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/syslog.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

oserr_t
VirtioGpuRegisterInterrupt(
    _InOut_ struct VirtioGpuDevice* device)
{
    DeviceIo_t* isrIoSpace;
    uint32_t    count = 0;
    int         enable = 1;
    int         result;
    oserr_t     status;

    isrIoSpace = device->Transport.Regions[VIRTIO_PCI_CAP_ISR_CFG - 1].IoSpace;
    device->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (device->EventDescriptor < 0) {
        ERROR("virtio-gpu %u: creating interrupt event descriptor failed", device->DeviceId);
        return OS_EUNKNOWN;
    }

    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_ADD,
        device->EventDescriptor,
        &(struct ioset_event) {
            .data.context = device,
            .events = IOSETSYN
        }
    );
    if (result != 0) {
        ERROR("virtio-gpu %u: registering interrupt event descriptor failed: %i", device->DeviceId, result);
        close(device->EventDescriptor);
        device->EventDescriptor = -1;
        return OS_EUNKNOWN;
    }
    if (ioctl(device->EventDescriptor, FIONBIO, &enable) != 0) {
        WARNING("virtio-gpu %u: enabling nonblocking mode on interrupt event failed", device->DeviceId);
    }

    device->InterruptResource.IsrOffset = device->Transport.Regions[VIRTIO_PCI_CAP_ISR_CFG - 1].Offset;
    atomic_init(&device->InterruptResource.PendingStatus, 0);
    DeviceInterruptInitialize(&device->Interrupt, &device->BusDevice->Base);
    device->InterruptState = VirtioGpuInterruptRegistered;

    status = DeviceInterruptAllocatePci(
        &device->Interrupt,
        1U,
        1U,
        INTERRUPT_STRATEGY_ANY,
        &count
    );
    if (status != OS_EOK) {
        goto cleanup;
    }

    device->InterruptResource.MsixEnabled =
        (DeviceInterruptGetPciMode(&device->Interrupt) == INTERRUPT_STRATEGY_MSIX);

    status = DeviceInterruptSetDescriptor(&device->Interrupt, 0U, device->EventDescriptor);
    if (status != OS_EOK) {
        goto cleanup;
    }

    status = DeviceInterruptSetHandler(&device->Interrupt, 0U, (InterruptHandler_t)OnFastInterrupt);
    if (status != OS_EOK) {
        goto cleanup;
    }

    status = DeviceInterruptAddIoResource(&device->Interrupt, 0U, isrIoSpace);
    if (status != OS_EOK) {
        goto cleanup;
    }

    status = DeviceInterruptAddMemoryResource(
        &device->Interrupt,
        0U,
        (uintptr_t)&device->InterruptResource,
        sizeof(device->InterruptResource),
        0U
    );
    if (status != OS_EOK) {
        goto cleanup;
    }

    status = DeviceInterruptEnable(&device->Interrupt);
    if (status != OS_EOK) {
        goto cleanup;
    }

    device->Transport.MsixEnabled = device->InterruptResource.MsixEnabled;
    return OS_EOK;

cleanup:
    (void)VirtioGpuUnregisterInterrupt(device);
    return status;
}

oserr_t
VirtioGpuUnregisterInterrupt(
    _InOut_ struct VirtioGpuDevice* device)
{
    oserr_t status;
    int     result;

    if (device->InterruptState == VirtioGpuInterruptRegistered) {
        status = DeviceInterruptDestroy(&device->Interrupt);
        if (status != OS_EOK) {
            ERROR("virtio-gpu %u: releasing interrupt failed: %u", device->DeviceId, status);
            return status;
        }
        device->InterruptState = VirtioGpuInterruptNone;
    }

    if (device->EventDescriptor >= 0) {
        result = ioset_ctrl(
            gracht_server_get_aio_handle(__crt_get_module_server()),
            IOSET_DEL,
            device->EventDescriptor,
            &(struct ioset_event) {
                .data.context = device,
                .events = IOSETSYN
            }
        );
        if (result != 0) {
            WARNING("virtio-gpu %u: removing interrupt event from I/O set failed: %i",
                    device->DeviceId, result);
        }

        result = close(device->EventDescriptor);
        if (result != 0) {
            WARNING("virtio-gpu %u: closing interrupt event descriptor failed: %i",
                    device->DeviceId, result);
        }
        device->EventDescriptor = -1;
    }
    return OS_EOK;
}
