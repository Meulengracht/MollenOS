/**
 * Copyright, Philip Meulengracht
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
 *
 * MollenOS MCore - Virtio Driver
 * - Contains the implementation of a shared virtio driver
 *   for all the virtio devices
 * Follows the specification here:
 *   https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html
 */

#define __TRACE
#include "private.h"

#include <ddk/storage-transfer.h>
#include <os/handle.h>
#include <ddk/convert.h>
#include <ddk/utils.h>
#include <errno.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/types/device.h>
#include <stdlib.h>
#include <os/usched/mutex.h>
#include <os/usched/job.h>
#include <time.h>
#include <ctt_driver_service_server.h>
#include <ctt_storage_service_server.h>

extern gracht_server_t* __crt_get_module_server(void);

static list_t g_devices = LIST_INIT;
static list_t g_cleanupDevices = LIST_INIT;
static struct usched_mtx g_lock;
static uuid_t g_cleanupJob;
static uuid_t g_nextDeviceId = 1;

irqstatus_t
OnFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ InterruptResourceTable_t* resourceTable)
{
    VirtioBlkInterruptResource_t* resource =
            (VirtioBlkInterruptResource_t*)INTERRUPT_RESOURCE(resourceTable, 0);
    DeviceIo_t* ioSpace = INTERRUPT_IOSPACE(resourceTable, 0);
    uint8_t status;

    // MSI-X uses one vector for queue and configuration changes, so we must
    // check both on every event. For MSI/INTx, reading the ISR byte also
    // acknowledges the interrupt.
    if (resource->MsixEnabled) {
        status = VIRTIO_ISR_QUEUE_INTERRUPT | VIRTIO_ISR_CONFIG_INTERRUPT;
    } else {
        status = (uint8_t)interruptTable->ReadIoSpace(
            ioSpace,
            resource->IsrOffset,
            sizeof(uint8_t)
        );
    }

    if (status == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }
    // Only the handler's code pages are mapped into kernel space. We cannot
    // access string literals in module rodata here, so log the saved status
    // from OnEvent.
    atomic_fetch_or(&resource->PendingStatus, status);
    interruptTable->EventSignal(resourceTable->HandleResource);
    return IRQSTATUS_HANDLED;
}

static VirtioBlkDevice_t*
__FindStorageDevice(
    _In_ uuid_t deviceId)
{
    // The module stores devices by PCI ID. Storage requests use the logical
    // device ID assigned by this driver, so we must check each descriptor.
    foreach (element, &g_devices) {
        VirtioBlkDevice_t* device = element->value;
        if (device->Descriptor.DeviceID == deviceId) {
            return device;
        }
    }
    return NULL;
}

void
VirtioBlkDeferDestroy(
    _In_ VirtioBlkDevice_t* device)
{
    // The caller must remove the device from public lookup first. Keep it on
    // the cleanup list so the monitor or shutdown can retry the release.
    list_append(&g_cleanupDevices, &device->Header);
}

static void
__RetryCleanup(void)
{
    size_t             count = g_cleanupDevices.count;
    VirtioBlkDevice_t* device;

    // Cleanup can yield. Remove each device before trying to destroy it, and
    // try each device once per pass. The module mutex prevents concurrent
    // cleanup. List operations release their spinlock before DMA calls can yield.
    while (count-- != 0 && g_cleanupDevices.head != NULL) {
        device = g_cleanupDevices.head->value;
        list_remove(&g_cleanupDevices, &device->Header);
        if (VirtioBlkDeviceDestroy(device) != OS_EOK) {
            VirtioBlkDeferDestroy(device);
        }
    }
}

static void
__CleanupMonitor(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    element_t*         element;
    VirtioBlkDevice_t* device;
    _CRT_UNUSED(argument);

    // Cleanup may need a retry after the last interrupt. Use one service job
    // for pending cleanup and leave active requests in the queue.
    while (!usched_is_cancelled(cancellationToken)) {
        // The sleep fails only when the monotonic clock cannot be read. The
        // retry pass then runs at once.
        if (usched_job_sleep_us(USEC_PER_SEC) != 0) {
            WARNING_ONCE(virtio_blk_cleanup_sleep, "virtio-blk: the cleanup job could not sleep: errno %i", errno);
        }
        usched_mtx_lock(&g_lock);
        _foreach(element, &g_devices) {
            device = element->value;
            if (device->CleanupRequests != NULL) {
                (void)VirtioBlkRetryRequests(device);
            }
        }
        __RetryCleanup();
        usched_mtx_unlock(&g_lock);
    }
}

oserr_t
OnLoad(void)
{
    TRACE("OnLoad()");
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    g_cleanupJob = usched_job_queue(__CleanupMonitor, NULL);
    if (g_cleanupJob == UUID_INVALID) {
        return OS_EOOM;
    }

    // deviced uses the driver protocol to attach and control PCI devices.
    // filed uses the storage protocol for disk requests.
    gracht_server_register_protocol(
        __crt_get_module_server(),
        &ctt_driver_server_protocol
    );
    gracht_server_register_protocol(
        __crt_get_module_server(),
        &ctt_storage_server_protocol
    );
    return OS_EOK;
}

void
OnUnload(void)
{
    VirtioBlkDevice_t* device;
    int exitCode;

    TRACE("OnUnload()");
    if (g_cleanupJob != UUID_INVALID) {
        usched_job_cancel(g_cleanupJob);
        if (usched_job_join(g_cleanupJob, &exitCode) != 0) {
            ERROR("virtio-blk cleanup worker join failed");
            return;
        }
        g_cleanupJob = UUID_INVALID;
    }

    usched_mtx_lock(&g_lock);
    while (g_devices.head != NULL) {
        device = g_devices.head->value;
        list_remove(&g_devices, &device->Header);
        VirtioBlkDeferDestroy(device);
    }
    __RetryCleanup();
    usched_mtx_unlock(&g_lock);
}

static oserr_t
__OnEvent(
    _In_ struct ioset_event* event)
{
    VirtioBlkDevice_t* device;
    unsigned int signal;
    uint8_t status;
    oserr_t oserr;
    int raised = 0;

    // The device may be removed while this event waits for the module lock.
    // Look it up by the increasing storage ID, so queued events do not need
    // a pointer to the device.
    device = __FindStorageDevice((uuid_t)(uintptr_t)event->data.context);
    if (device == NULL) {
        return OS_ENOENT;
    }

    // Take the event counter before taking the pending ISR bits. The interrupt
    // handler can add new bits while we process this event.
    //
    // The counter is 0 or 1. Only a signal that raises it queues an I/O set
    // event. A handler on another core can raise the counter just before we
    // read it and queue its event just after. We then take its ISR bits here,
    // and its event finds the counter at 0, so an empty counter is normal.
    // Only this handler reads the counter, under g_lock, and the descriptor
    // is non-blocking. A raised counter that cannot be read is a fault. libc
    // does not set errno when this read fails, so errno is cleared first.
    if (ioctl(device->EventDescriptor, FIONREAD, &raised)) {
        WARNING("virtio-blk %u: querying the interrupt event failed: %i",
            device->BusDevice->Base.Id, errno);
    } else if (raised > 0) {
        errno = 0;
        if (read(device->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal)) {
            WARNING("virtio-blk %u: taking the raised interrupt event failed: %i",
                device->BusDevice->Base.Id, errno);
        }
    } else {
        TRACE("virtio-blk %u: interrupt event was taken with an earlier event",
            device->BusDevice->Base.Id);
    }

    // Always process the saved ISR bits, also when the counter could not be
    // read. The fast handler saves its bits before it signals.
    status = (uint8_t)atomic_exchange(
        &device->InterruptResource.PendingStatus,
        0
    );
    TRACE("OnEvent interrupt status=0x%x", status);

    // Process completed requests before configuration changes. If the device
    // needs a reset, we then cancel only the requests that are still pending.
    if (status & VIRTIO_ISR_QUEUE_INTERRUPT) {
        oserr = VirtioBlkDeviceHandleInterrupt(device);
        if (oserr != OS_EOK) {
            ERROR("virtio-blk %u: handling completed requests failed: %u",
                device->BusDevice->Base.Id, oserr);
        }
    }
    if (status & VIRTIO_ISR_CONFIG_INTERRUPT) {
        oserr = VirtioBlkDeviceHandleConfigurationChange(device);
        if (oserr != OS_EOK) {
            ERROR("virtio-blk %u: handling the configuration change failed: %u",
                device->BusDevice->Base.Id, oserr);
        }
    }

    // The event belongs to this device, also when handling it failed. Any
    // other result would make the module loop pass the interrupt descriptor
    // to the IPC server.
    return OS_EOK;
}

static void
__ctt_driver_register_device_invocation(
    _In_ struct gracht_message* message,
    _In_ const struct sys_device* device)
{
    BusDevice_t* busDevice = (BusDevice_t*)from_sys_device(device);
    VirtioBlkDevice_t* blockDevice;
    TRACE("ctt_driver_register_device_invocation()");

    (void)message;
    if (busDevice == NULL) {
        ERROR("Failed to convert the registered Virtio PCI device");
        return;
    }

    __RetryCleanup();

    // If cleanup failed, the old transport still has mappings for this PCI
    // device. We must finish releasing them before initializing it again.
    if (list_find_value(&g_devices, (void*)(uintptr_t)busDevice->Base.Id) != NULL ||
        list_find_value(&g_cleanupDevices, (void*)(uintptr_t)busDevice->Base.Id) != NULL) {
        WARNING("virtio-blk device %u is already registered or awaiting cleanup", busDevice->Base.Id);
        free(busDevice);
        return;
    }

    // After VirtioBlkDeviceCreate, the caller must not free busDevice, even on failure.
    // Assign the storage ID here so filed can use it throughout the device's life.
    blockDevice = VirtioBlkDeviceCreate(busDevice, g_nextDeviceId++);
    if (blockDevice == NULL) {
        ERROR("failed to initialize virtio block device");
        return;
    }

    // filed can call ctt_storage_stat as soon as the device is registered.
    // Add the initialized device to our list first, so we can find its storage ID.
    list_append(&g_devices, &blockDevice->Header);
    if (VirtioBlkDeviceRegisterStorage(blockDevice) != OS_EOK) {
        list_remove(&g_devices, &blockDevice->Header);
        if (VirtioBlkDeviceDestroy(blockDevice) != OS_EOK) {
            VirtioBlkDeferDestroy(blockDevice);
        }
        ERROR("failed to register virtio block device with filed");
    }
}

static oserr_t
__OnUnregister(
    _In_ Device_t* device)
{
    VirtioBlkDevice_t* blockDevice;
    oserr_t status;
    TRACE("OnUnregister(device=%u)", device->Id);

    blockDevice = list_find_value(
        &g_devices,
        (void*)(uintptr_t)device->Id
    );

    if (blockDevice == NULL) {
        blockDevice = list_find_value(&g_cleanupDevices, (void*)(uintptr_t)device->Id);
        if (blockDevice == NULL) {
            return OS_ENOENT;
        }
        list_remove(&g_cleanupDevices, &blockDevice->Header);
    } else {
        list_remove(&g_devices, &blockDevice->Header);
    }
    
    status = VirtioBlkDeviceDestroy(blockDevice);
    if (status != OS_EOK) {
        VirtioBlkDeferDestroy(blockDevice);
    }
    return status;
}

static void
__ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         out,
    _In_ const uint32_t         outCount)
{
    // Driver requests use the logical storage ID.
    // The device list is indexed by PCI ID, so use the storage ID lookup.
    VirtioBlkDevice_t* device = __FindStorageDevice(deviceId);

    (void)out;
    (void)outCount;
    if (device == NULL) {
        ctt_driver_ioctl_response(message, NULL, 0, OS_ENOENT);
        return;
    }
    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}

static void
__ctt_storage_transfer_invocation(
    _In_ struct gracht_message*            message,
    _In_ const uuid_t                      deviceId,
    _In_ const enum sys_transfer_direction direction,
    _In_ const unsigned int                sectorLow,
    _In_ const unsigned int                sectorHigh,
    _In_ const struct sys_shm_transfer*    buffer,
    _In_ const size_t                      sectorCount)
{
    OSHandle_t         attachment = { 0 };
    size_t             offset;
    VirtioBlkDevice_t* device = __FindStorageDevice(deviceId);
    UInteger64_t       sector;
    oserr_t            oserr;

    if (device == NULL) {
        ctt_storage_transfer_response(message, OS_ENOENT, 0);
        return;
    }

    if (direction != SYS_TRANSFER_DIRECTION_READ &&
        direction != SYS_TRANSFER_DIRECTION_WRITE) {
        ctt_storage_transfer_response(message, OS_EINVALPARAMS, 0);
        return;
    }

    sector.u.LowPart = sectorLow;
    sector.u.HighPart = sectorHigh;

    oserr = StorageAttachTransfer(
        buffer,
        device->Descriptor.SectorSize,
        sectorCount,
        direction == SYS_TRANSFER_DIRECTION_WRITE,
        &attachment,
        &offset
    );
    if (oserr != OS_EOK) {
        ctt_storage_transfer_response(message, oserr, 0);
        return;
    }

    // If the request is queued, we send the response after it completes.
    // Respond here only if validation or setup fails.
    oserr = VirtioBlkDeviceTransfer(
        device,
        message,
        direction == SYS_TRANSFER_DIRECTION_READ ?
            STORAGE_OPERATION_READ : STORAGE_OPERATION_WRITE,
        sector.QuadPart,
        attachment.ID,
        offset,
        sectorCount
    );
    OSHandleDestroy(&attachment);
    if (oserr != OS_EOK) {
        ctt_storage_transfer_response(message, oserr, 0);
    }
}

static void
__ctt_storage_flush_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    VirtioBlkDevice_t* device = __FindStorageDevice(deviceId);
    oserr_t            oserr;

    if (device == NULL) {
        ctt_storage_flush_response(message, OS_ENOENT);
        return;
    }

    // Without VIRTIO_BLK_F_FLUSH the device writes through, so every write
    // it has completed is already stored.
    if (!(device->Features & VIRTIO_BLK_F_FLUSH)) {
        ctt_storage_flush_response(message, OS_EOK);
        return;
    }

    // If the flush is queued, we send the response after it completes.
    // Respond here only if setup fails.
    oserr = VirtioBlkDeviceFlush(device, message);
    if (oserr != OS_EOK) {
        ERROR("Failed to start the flush of Virtio storage device %u: %u", deviceId, oserr);
        ctt_storage_flush_response(message, oserr);
    }
}

static void
__ctt_storage_stat_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    struct sys_disk_descriptor descriptor = { 0 };
    VirtioBlkDevice_t* device = __FindStorageDevice(deviceId);
    oserr_t oserr = OS_ENOENT;

    if (device != NULL) {
        to_sys_disk_descriptor_ddk(&device->Descriptor, &descriptor);
        oserr = OS_EOK;
    }
    ctt_storage_stat_response(message, oserr, &descriptor);
}

void ctt_driver_get_device_protocols_invocation(
    struct gracht_message* message,
    const uuid_t           deviceId)
{
    (void)message;
    (void)deviceId;
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    oserr_t status;

    // IPC events must reach gracht without waiting for the device lock. A
    // job holding that lock may be waiting for a reply from the event loop.
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    status = __OnEvent(event);
    usched_mtx_unlock(&g_lock);
    return status;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    oserr_t status;

    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    status = __OnUnregister(device);
    usched_mtx_unlock(&g_lock);
    return status;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message* message,
    _In_ const struct sys_device* device)
{
    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    __ctt_driver_register_device_invocation(message, device);
    usched_mtx_unlock(&g_lock);
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         out,
    _In_ const uint32_t         outCount)
{
    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    __ctt_driver_ioctl_invocation(message, deviceId, request, out, outCount);
    usched_mtx_unlock(&g_lock);
}

void
ctt_storage_transfer_invocation(
    _In_ struct gracht_message*            message,
    _In_ const uuid_t                      deviceId,
    _In_ const enum sys_transfer_direction direction,
    _In_ const unsigned int                sectorLow,
    _In_ const unsigned int                sectorHigh,
    _In_ const struct sys_shm_transfer*    buffer,
    _In_ const size_t                      sectorCount)
{
    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    __ctt_storage_transfer_invocation(message, deviceId, direction, sectorLow, sectorHigh, buffer, sectorCount);
    usched_mtx_unlock(&g_lock);
}

void
ctt_storage_flush_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    __ctt_storage_flush_invocation(message, deviceId);
    usched_mtx_unlock(&g_lock);
}

void
ctt_storage_stat_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // Service calls can yield. Keep the device and DMA state locked until done.
    usched_mtx_lock(&g_lock);
    __ctt_storage_stat_invocation(message, deviceId);
    usched_mtx_unlock(&g_lock);
}
