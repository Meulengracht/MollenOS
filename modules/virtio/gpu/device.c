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
 * VirtIO-GPU hardware setup and teardown
 * - Initializes the modern VirtIO PCI transport, negotiates 2D/EDID features,
 *   creates controlq and cursorq, allocates command DMA buffers, and performs
 *   initial display/EDID enumeration.
 */

#include <os/syslog.h>
#include <stddef.h>
#include <stdlib.h>

#include "device.h"

#define VIRTIO_GPU_SUPPORTED_FEATURES \
    (VIRTIO_GPU_F_EDID | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_RING_RESET)

static oserr_t
__AllocateCommandBuffer(
    _In_    struct VirtioGpuDevice* device,
    _In_    size_t                  length,
    _InOut_ struct DMABuffer**      bufferOut)
{
    struct DMARequirements requirements = {
        .Length = length,
        .Alignment = 16U,
        .Contiguous = true
    };
    oserr_t status;

    status = DMAAllocate(device->Transport.DmaContext, &requirements, bufferOut);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: allocating %zu-byte DMA buffer failed: %u",
              device->DeviceId, length, status);
    }
    return status;
}

static void
__DrainAndDestroyQueue(
    _InOut_ VirtioSplitQueue_t** queueSlot)
{
    VirtioQueueCompletion_t completion;
    oserr_t                 status;

    if (*queueSlot == NULL) {
        return;
    }

    for (;;) {
        status = VirtioSplitQueueAbort(*queueSlot, &completion);
        if (status == OS_ENOENT) {
            break;
        }
        if (status != OS_EOK) {
            ERROR("virtio-gpu: aborting queue entry failed: %u", status);
            break;
        }
    }

    status = VirtioSplitQueueDestroy(*queueSlot);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: destroying queue failed: %u", status);
        return;
    }
    *queueSlot = NULL;
}

oserr_t
VirtioGpuHardwareStart(
    _InOut_ struct VirtioGpuDevice* device,
    _In_    BusDevice_t*            busDevice)
{
    const VirtioPciRegion_t* configRegion;
    VirtioGpuConfig_t        config;
    oserr_t                  status;

    device->BusDevice = busDevice;
    device->EventDescriptor = -1;
    device->NextResourceId = 0U;
    device->NextListNumber = 0U;

    status = VirtioPciTransportInitialize(busDevice, &device->Transport);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: PCI transport initialization failed: %u", device->DeviceId, status);
        return status;
    }

    configRegion = &device->Transport.Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1];
    if (configRegion->IoSpace == NULL || configRegion->Length < sizeof(VirtioGpuConfig_t)) {
        ERROR("virtio-gpu %u: missing or short device configuration region (length %u)",
              device->DeviceId, configRegion->Length);
        return OS_ENOTSUPPORTED;
    }

    status = VirtioPciNegotiateFeatures(
        &device->Transport,
        VIRTIO_GPU_SUPPORTED_FEATURES,
        VIRTIO_F_VERSION_1,
        &device->Features
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: feature negotiation failed: %u", device->DeviceId, status);
        return status;
    }
    device->DeviceFeatures = device->Transport.DeviceFeatures;

    status = VirtioGpuRegisterInterrupt(device);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: interrupt registration failed: %u", device->DeviceId, status);
        return status;
    }

    status = VirtioSplitQueueCreate(
        &device->Transport,
        VIRTIO_GPU_CONTROL_QUEUE,
        VIRTIO_GPU_QUEUE_SIZE,
        &device->ControlQueue
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: creating control queue failed: %u", device->DeviceId, status);
        return status;
    }

    status = VirtioSplitQueueCreate(
        &device->Transport,
        VIRTIO_GPU_CURSOR_QUEUE,
        VIRTIO_GPU_QUEUE_SIZE,
        &device->CursorQueue
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: creating cursor queue failed: %u", device->DeviceId, status);
        return status;
    }

    status = __AllocateCommandBuffer(device, VIRTIO_GPU_CONTROL_BUFFER_SIZE, &device->ControlBuffer);
    if (status != OS_EOK) {
        return status;
    }

    status = __AllocateCommandBuffer(device, VIRTIO_GPU_CURSOR_BUFFER_SIZE, &device->CursorBuffer);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioPciFinishInitialization(&device->Transport);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: finishing VirtIO initialization failed: %u", device->DeviceId, status);
        return status;
    }

    status = VirtioGpuReadConfig(device, &config);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: reading device configuration failed: %u", device->DeviceId, status);
        return status;
    }

    device->NumScanouts = config.NumScanouts;
    device->NumCapsets = config.NumCapsets;
    device->OutputCount = config.NumScanouts;
    if (device->OutputCount == 0U) {
        ERROR("virtio-gpu %u: device reports zero scanouts", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }
    if (device->OutputCount > DISPLAY_MAX_OUTPUTS) {
        device->OutputCount = DISPLAY_MAX_OUTPUTS;
    }

    if ((device->DeviceFeatures & VIRTIO_GPU_F_VIRGL) != 0ULL) {
        NOTICE("virtio-gpu %u: device advertises virgl 3D (%u capsets); operating in 2D mode",
               device->DeviceId, device->NumCapsets);
    }

    status = VirtioGpuRefreshOutputs(device, false);
    if (status != OS_EOK) {
        return status;
    }

    NOTICE("virtio-gpu %u: ready (%u/%u scanouts, edid=%s, virgl=%s, %u capsets)",
           device->DeviceId,
           device->OutputCount,
           device->NumScanouts,
           (device->Features & VIRTIO_GPU_F_EDID) != 0ULL ? "yes" : "no",
           (device->DeviceFeatures & VIRTIO_GPU_F_VIRGL) != 0ULL ? "yes" : "no",
           device->NumCapsets);
    return OS_EOK;
}

oserr_t
VirtioGpuHardwareStop(
    _InOut_ struct VirtioGpuDevice* device)
{
    oserr_t status;
    oserr_t firstError = OS_EOK;

    if (device->Transport.Device != NULL && !device->Transport.Closing) {
        status = VirtioPciReset(&device->Transport);
        if (status != OS_EOK) {
            ERROR("virtio-gpu %u: VirtIO reset failed: %u, disabling PCI transport",
                  device->DeviceId, status);
            firstError = status;
            status = VirtioPciTransportDisable(&device->Transport);
            if (status != OS_EOK) {
                ERROR("virtio-gpu %u: disabling PCI transport failed: %u", device->DeviceId, status);
            }
            return firstError;
        }
    }

    __DrainAndDestroyQueue(&device->CursorQueue);
    __DrainAndDestroyQueue(&device->ControlQueue);

    status = VirtioGpuUnregisterInterrupt(device);
    if (status != OS_EOK && firstError == OS_EOK) {
        firstError = status;
    }

    status = DMAFree(&device->CursorBuffer);
    if (status != OS_EOK && firstError == OS_EOK) {
        ERROR("virtio-gpu %u: freeing cursor DMA buffer failed: %u", device->DeviceId, status);
        firstError = status;
    }

    status = DMAFree(&device->ControlBuffer);
    if (status != OS_EOK && firstError == OS_EOK) {
        ERROR("virtio-gpu %u: freeing control DMA buffer failed: %u", device->DeviceId, status);
        firstError = status;
    }

    status = VirtioPciTransportDestroy(&device->Transport);
    if (status != OS_EOK && firstError == OS_EOK) {
        ERROR("virtio-gpu %u: destroying PCI transport failed: %u", device->DeviceId, status);
        firstError = status;
    }

    return firstError;
}
