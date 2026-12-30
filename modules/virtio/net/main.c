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
 * Virtio network device main module.
 * 
 * Handles PCI attachment, protocol advertisement, and interrupt dispatch 
 * for the Virtio network device.
 * 
 */

#include <ddk/convert/device.h>
#include <os/syslog.h>
#include <errno.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <stddef.h>
#include <stdlib.h>

#include <ctt_driver_service_server.h>
#include <sys_device_service_client.h>

#include "virtio-net.h"

// Every device this module drives, protected by the adapter lock. The key is the
// device ID. A device whose setup or teardown failed stays here until the module
// unloads. Clients can't find it, as they look in the list of the common code.
static list_t g_devices = LIST_INIT;

/**
 * @brief Free a bus descriptor made by from_sys_device, which allocates each
 * identification string separately.
 */
static void
__FreeBusDevice(
    _In_ BusDevice_t* busDevice)
{
    free(busDevice->Base.Identification.Description);
    free(busDevice->Base.Identification.Manufacturer);
    free(busDevice->Base.Identification.Product);
    free(busDevice->Base.Identification.Revision);
    free(busDevice->Base.Identification.Serial);
    free(busDevice);
}

/**
 * @brief Take a destroyed device off the list and free it with its bus
 * descriptor. The caller holds the adapter lock.
 */
static void
__ReleaseDevice(
    _In_ VirtioNetDevice_t* device)
{
    list_remove(&g_devices, &device->Header);
    __FreeBusDevice(device->BusDevice);
    free(device);
}

/**
 * @brief Find the device that an interrupt event belongs to.
 *
 * The device can be gone by the time its last event is handled, so the event
 * names the descriptor and not the device. The caller holds the adapter lock.
 *
 * @param descriptor Descriptor that was signaled.
 * @return The device, or NULL if the descriptor belongs to no device.
 */
static VirtioNetDevice_t*
__FindEventDevice(
    _In_ int descriptor)
{
    foreach (element, &g_devices) {
        VirtioNetDevice_t* device = element->value;
        if (device->EventDescriptor >= 0 && device->EventDescriptor == descriptor) {
            return device;
        }
    }
    return NULL;
}

DDK_IRQ_HANDLER
irqstatus_t
OnFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ InterruptResourceTable_t* resourceTable)
{
    VirtioNetInterruptResource_t* resource =
            (VirtioNetInterruptResource_t*)INTERRUPT_RESOURCE(resourceTable, 0);
    DeviceIo_t* ioSpace = INTERRUPT_IOSPACE(resourceTable, 0);
    uint8_t     status;
            
    
    // MSI-X does not supply ISR bits. Our single vector covers both causes,
    // so the module checks configuration and drains its queues on every event.
    if (resource->MsixEnabled) {
        status = VIRTIO_ISR_QUEUE_INTERRUPT | VIRTIO_ISR_CONFIG_INTERRUPT;
    } else {
        status = (uint8_t)interruptTable->ReadIoSpace(
            ioSpace,
            resource->IsrOffset,
            sizeof(uint8_t)
        );
    }
    if (!status) {
        return IRQSTATUS_NOT_HANDLED;
    }
    
    // Kernel-remapped interrupt code may only use the explicitly registered
    // resources.
    atomic_fetch_or(&resource->PendingStatus, status);
    interruptTable->EventSignal(resourceTable->HandleResource);
    return IRQSTATUS_HANDLED;
}

oserr_t
OnLoad(void)
{
    oserr_t status;

    status = EthernetServiceInitialize();
    if (status != OS_EOK) {
        ERROR("virtio-net: setting up the common Ethernet service failed: %u", status);
        return status;
    }

    if (gracht_server_register_protocol(EthernetServer(), &ctt_driver_server_protocol)) {
        ERROR("virtio-net: registering the driver protocol failed");
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    EthernetLock();
    while (list_count(&g_devices) > 0) {
        VirtioNetDevice_t* device = list_front(&g_devices)->value;
        oserr_t            status;

        // VirtioNetDeviceDestroy logs the step that failed. A device whose
        // earlier teardown failed gets one more attempt here.
        status = VirtioNetDeviceDestroy(device);
        if (status == OS_EOK) {
            __ReleaseDevice(device);
            continue;
        }

        // Unload runs at process exit, so there is no later retry and teardown will
        // reclaim the DMA memory. Stop the device from reaching it over PCI instead.
        // Its structures are not freed, as an interrupt could still use them.
        list_remove(&g_devices, &device->Header);
        status = VirtioPciTransportDisable(&device->Transport);
        if (status != OS_EOK) {
            ERROR("virtio-net device=%u could not be disabled: %u",
                  device->BusDevice->Base.Id, status);
        }
    }
    EthernetUnlock();
}

/**
 * @brief Put the event counter of an interrupt back to zero.
 *
 * The counter is 0 or 1, and only a signal that raises it queues an I/O set
 * event. A handler on another core can raise the counter just before we read it
 * and queue its event just after. We then take its status here, and its event
 * finds the counter at 0, so an empty counter is normal. Only this handler reads
 * the counter, under the adapter lock, and the descriptor is non-blocking.
 */
static void
__ResetEvent(
    _In_ const VirtioNetDevice_t* device)
{
    unsigned int signal;
    int          raised = 0;

    // A raised counter that cannot be read is a fault. libc does not set
    // errno when this read fails, so errno is cleared first.
    if (ioctl(device->EventDescriptor, FIONREAD, &raised)) {
        WARNING("virtio-net device=%u querying the interrupt event failed: %i",
            device->BusDevice->Base.Id, errno);
    } else if (raised > 0) {
        errno = 0;
        if (read(device->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal)) {
            WARNING("virtio-net device=%u taking the raised interrupt event failed: %i",
                device->BusDevice->Base.Id, errno);
        }
    }
}

/**
 * @brief Handle a configuration interrupt: check that the device still works,
 * and read its link again.
 */
static void
__HandleConfigurationChange(
    _In_ VirtioNetDevice_t* device)
{
    uint64_t state;
    oserr_t  status;

    status = VirtioPciRegionRead(
        &device->Transport.Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1],
        offsetof(VirtioPciCommonConfiguration_t, DeviceStatus),
        sizeof(uint8_t),
        &state
    );

    // The device can report the same failure with every interrupt, so it is
    // logged once. The fault stops the session.
    if (status != OS_EOK) {
        WARNING_ONCE(virtio_net_status, "virtio-net device=%u reading the device status failed: %u",
            device->BusDevice->Base.Id, status);
        EthernetFault(&device->Adapter, status);
        return;
    }
    if (state & (VIRTIO_STATUS_DEVICE_NEEDS_RESET | VIRTIO_STATUS_FAILED)) {
        WARNING_ONCE(virtio_net_failed, "virtio-net device=%u reports that it failed, status 0x%x",
            device->BusDevice->Base.Id, (unsigned int)state);
        EthernetFault(&device->Adapter, OS_EDEVFAULT);
        return;
    }

    // A failed read is logged and faults the session by itself.
    (void)EthernetReadConfiguration(&device->Adapter);
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    VirtioNetDevice_t* device;
    uint8_t            pending;

    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // An event that belongs to no device goes on to the gracht server.
    EthernetLock();
    device = __FindEventDevice(event->data.iod);
    if (device == NULL) {
        EthernetUnlock();
        return OS_ENOENT;
    }

    // Take the event counter before the pending status. The fast handler saves
    // its status before it signals. The status is also taken when the counter
    // could not be read.
    __ResetEvent(device);
    pending = (uint8_t)atomic_exchange(&device->InterruptResource.PendingStatus, 0);

    // A device whose setup or teardown failed has no published adapter. The
    // common code then has no state to work with.
    if (EthernetFindDevice(device->BusDevice->Base.Id) != &device->Adapter) {
        EthernetUnlock();
        return OS_EOK;
    }

    if (pending & VIRTIO_ISR_QUEUE_INTERRUPT) {
        EthernetPoll(&device->Adapter);
    }
    if (pending & VIRTIO_ISR_CONFIG_INTERRUPT) {
        __HandleConfigurationChange(device);
    }
    EthernetUnlock();

    // Recognized events stay consumed even on a device error; never hand the
    // interrupt descriptor to Gracht as though it were an IPC link.
    return OS_EOK;
}

/**
 * @brief Set up a device and put it on the list.
 *
 * The bus descriptor belongs to the device afterwards, or is freed on failure.
 * The caller holds the adapter lock.
 */
static void
__AddDevice(
    _In_ BusDevice_t* busDevice)
{
    uuid_t             deviceId = busDevice->Base.Id;
    VirtioNetDevice_t* device;
    oserr_t            status;

    if (list_find(&g_devices, (void*)(uintptr_t)deviceId) != NULL) {
        WARNING("virtio-net device=%u is already registered", deviceId);
        __FreeBusDevice(busDevice);
        return;
    }

    device = calloc(1, sizeof(*device));
    if (device == NULL) {
        ERROR("virtio-net device=%u could not be allocated", deviceId);
        __FreeBusDevice(busDevice);
        return;
    }
    ELEMENT_INIT(&device->Header, (void*)(uintptr_t)deviceId, device);
    list_append(&g_devices, &device->Header);

    status = VirtioNetDeviceCreate(device, busDevice);
    if (status == OS_EOK) {
        return;
    }

    // A failed setup leaves partial state behind, so tear it down right away. If
    // that fails too, the device stays on the list until the module unloads.
    ERROR("virtio-net initialization failed: %u", status);
    status = VirtioNetDeviceDestroy(device);
    if (status == OS_EOK) {
        __ReleaseDevice(device);
    }
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    BusDevice_t* busDevice;
    (void)message;

    // Validate the variable wire array before the shared converter copies it
    // into the fixed PCI BAR array. Only PCI bus devices belong to this module.
    if (description->content_type != SYS_DEVICE_CONTENT_BUS ||
        description->content.bus.ios_count > DEVICEMANAGER_MAX_IOSPACES) {
        return;
    }
    
    busDevice = (BusDevice_t*)from_sys_device(description);
    if (busDevice == NULL) {
        ERROR("virtio-net: converting a bus device description failed");
        return;
    }
    if (busDevice->Base.Length != sizeof(BusDevice_t)) {
        __FreeBusDevice(busDevice);
        return;
    }

    EthernetLock();
    __AddDevice(busDevice);
    EthernetUnlock();
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId)
{
    int result;

    // Only a published adapter offers the netadapter protocol.
    EthernetLock();
    if (EthernetFindDevice(deviceId) != NULL) {
        result = ctt_driver_event_device_protocol_single(
            EthernetServer(),
            message->client,
            deviceId,
            "netadapter",
            SERVICE_CTT_NETADAPTER_ID
        );
        if (result) {
            WARNING("virtio-net device=%u announcing the netadapter protocol failed: %i", deviceId, result);
        }
    }
    EthernetUnlock();
}

void
ctt_driver_ioctl_invocation(
    struct gracht_message* message,
    uuid_t                 deviceId,
    unsigned int           request,
    const uint8_t*         data,
    uint32_t               count)
{
    int result;
    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        WARNING("virtio-net: answering a driver ioctl failed: %i", result);
    }
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The devices of this driver are not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}
