/**
 * MollenOS
 *
 * Copyright 2021, Philip Meulengracht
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
 * Service - Usb Manager
 * - Contains the implementation of the usb-manager which keeps track
 *   of all usb-controllers and their devices
 */

#define __TRACE

#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ddk/utils.h>
#include <ds/hashtable.h>
#include "manager.h"
#include <errno.h>
#include <stdlib.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>

#include <ctt_usbhost_service_client.h>

static uint64_t hub_hash(const void* element);
static int      hub_cmp(const void* element1, const void* element2);
static void     __HubFreeEntry(int index, const void* element, void* userContext);

static hashtable_t g_hubs;

// SET_HUB_DEPTH, a class request to a SuperSpeed hub, with the depth in
// wValue (Linux: HUB_SET_DEPTH in include/uapi/linux/usb/ch11.h).
#define USB_HUB_REQUEST_SET_DEPTH 12

// A packet to a SuperSpeed device carries its way as a route string: four
// bits per hub, each naming the port to take. That allows 15 ports per hub
// and five hubs in a row, so the deepest hub has depth 4.
#define USB_HUB_SUPERSPEED_PORTS_MAX 15
#define USB_HUB_DEPTH_MAX            4

// How long usbd waits for the controller driver to configure a hub. The xHCI
// driver waits one second for the command, and it gives a controller up that
// has not completed a command after about 5 seconds
// (XHCI_COMMAND_TIMEOUT_TICKS in xhci.h), so its answer normally comes first.
#define USB_HUB_CONFIGURE_TIMEOUT_MS 5000

void UsbCoreHubsInitialize(void)
{
    hashtable_construct(&g_hubs, 0, sizeof(struct UsbHub), hub_hash, hub_cmp);
}

void UsbCoreHubsCleanup(void)
{
    hashtable_enumerate(&g_hubs, __HubFreeEntry, NULL);
    hashtable_destroy(&g_hubs);
    memset(&g_hubs, 0, sizeof(hashtable_t));
}
oserr_t
UsbCoreHubsRegister(
        _In_ uuid_t  parentHubDeviceId,
        _In_ uuid_t  hubDeviceId,
        _In_ uuid_t  hubDriverId,
        _In_ int     portCount,
        _In_ uint16_t characteristics)
{
    UsbHub_t* parentHub;
    uuid_t    controllerDeviceId = parentHubDeviceId;
    uint8_t   portAddress = 0;
    uint8_t   deviceAddress = 0;
    TRACE("UsbCoreHubsRegister(parentHubDeviceId=%u, hubDeviceId=%u, hubDriverId=%u, portCount=%i)",
          parentHubDeviceId, hubDeviceId, hubDriverId, portCount);

    // Root hubs use the same parent device and driver IDs.
    if (parentHubDeviceId != hubDriverId) {
       parentHub = hashtable_get(&g_hubs, &(struct UsbHub) { .DeviceId = parentHubDeviceId });
       if (parentHub) {
           int i;

           controllerDeviceId = parentHub->ControllerDeviceId;
           for (i = 0; i < USB_MAX_PORTS; i++) {
               if (parentHub->Ports[i] && parentHub->Ports[i]->Device &&
                        parentHub->Ports[i]->Device->DeviceId == hubDeviceId) {
                   // Get the hub's USB device address and its port on the parent hub.
                   deviceAddress = parentHub->Ports[i]->Device->Base.device_address;
                   portAddress   = parentHub->Ports[i]->Address;
                   break;
               }
           }
       }
    }

    hashtable_set(&g_hubs, &(struct UsbHub) {
        .ParentHubDeviceId = parentHubDeviceId,
        .ControllerDeviceId = controllerDeviceId,
        .DeviceId = hubDeviceId,
        .DriverId = hubDriverId,
        .PortCount = portCount,
        .Characteristics = characteristics,
        .DeviceAddress = deviceAddress,
        .PortAddress = portAddress,
        .Ports = { 0 }
    });
    return OS_EOK;
}

void
UsbCoreHubsUnregister(
        _In_ uuid_t hubDeviceId)
{
    struct UsbHub                  hub = { .DeviceId = hubDeviceId };
    UsbController_t*               controller;
    UsbHub_t*                      parent;
    UsbHub_t*                      hubCopy;
    struct UsbEnumerationRecovery* pending;
    oserr_t                        oserr;

    TRACE("UsbCoreHubsUnregister(hubDeviceId=%u)", hubDeviceId);

    // This calls itself for a hub behind this one, on the small stack of a job. So
    // the copy of the record is also the key of the lookups.
    hubCopy = hashtable_get(&g_hubs, &hub);
    if (!hubCopy) {
        return;
    }

    memcpy(&hub, hubCopy, sizeof(struct UsbHub));
    controller = UsbCoreControllerGet(hub.ControllerDeviceId);
    if (controller == NULL) {
        // The devices cannot be detached without their controller, so the record
        // stays as it is.
        ERROR("UsbCoreHubsUnregister: controller %u of hub %u is not registered",
              hub.ControllerDeviceId, hubDeviceId);
        return;
    }
    pending = &controller->EnumerationRecovery;

    // A device that is a hub itself removes the devices behind it first. This
    // changes the hub table, so only the copy of the record is used from here on.
    for (int i = 0; i < USB_MAX_PORTS; i++) {
        if (hub.Ports[i] && hub.Ports[i]->Device) {
            oserr = UsbCoreDevicesDestroy(controller, hub.Ports[i]);
            if (oserr != OS_EOK) {
                WARNING("USB: removing the device on port %i of hub %u failed (%u)", i, hubDeviceId, oserr);
            }
        }
        free(hub.Ports[i]);
    }

    // Downstream ports may still be enabled after driver removal. If isolation
    // is pending, use the upstream port while the parent is still registered.
    // Recursive removal moves the pending isolation toward the root.
    if (pending->Pending && pending->HubDeviceId == hubDeviceId) {
        parent = UsbCoreHubsGet(hub.ParentHubDeviceId);
        if (parent != NULL && parent->DeviceId != hubDeviceId) {
            pending->HubDeviceId = parent->DeviceId;
            pending->HubDriverId = parent->DriverId;
            pending->PortAddress = hub.PortAddress;
        }
    }

    hashtable_remove(&g_hubs, &hub);
}

UsbPort_t* __CreatePort(
        _In_ uint8_t address)
{
    UsbPort_t* usbPort;

    usbPort = (UsbPort_t*)malloc(sizeof(UsbPort_t));
    if (!usbPort) {
        return NULL;
    }

    memset(usbPort, 0, sizeof(UsbPort_t));
    usbPort->Address = address;
    return usbPort;
}

UsbPort_t*
UsbCoreHubsGetPort(
        _In_ UsbHub_t* hub,
        _In_ uint8_t   portIndex)
{
    if (!hub || portIndex >= USB_MAX_PORTS) {
        return NULL;
    }

    if (!hub->Ports[portIndex]) {
        hub->Ports[portIndex] = __CreatePort(portIndex);
    }
    return hub->Ports[portIndex];
}

UsbHub_t*
UsbCoreHubsGet(
        _In_ uuid_t hubDeviceId)
{
    return hashtable_get(&g_hubs, &(struct UsbHub) { .DeviceId = hubDeviceId });
}

struct __DeviceSearch {
    uuid_t     DeviceId;
    uuid_t     HubDeviceId;
    UsbPort_t* Port;
};

static void
__FindDeviceOnHub(
    _In_ int         index,
    _In_ const void* element,
    _In_ void*       userContext)
{
    const UsbHub_t*        hub = element;
    struct __DeviceSearch* search = userContext;
    _CRT_UNUSED(index);

    for (int i = 0; i < USB_MAX_PORTS; i++) {
        if (hub->Ports[i] && hub->Ports[i]->Device && hub->Ports[i]->Device->DeviceId == search->DeviceId) {
            search->HubDeviceId = hub->DeviceId;
            search->Port = hub->Ports[i];
            return;
        }
    }
}

UsbPort_t*
UsbCoreHubsFindDevice(
        _In_  uuid_t  deviceId,
        _Out_ uuid_t* hubDeviceIdOut)
{
    struct __DeviceSearch search = { .DeviceId = deviceId, .HubDeviceId = UUID_INVALID };

    // A device that was never registered in deviced has no ID of its own.
    if (deviceId != UUID_INVALID) {
        hashtable_enumerate(&g_hubs, __FindDeviceOnHub, &search);
    }
    *hubDeviceIdOut = search.HubDeviceId;
    return search.Port;
}

static void
__HubFreeEntry(
    _In_ int         index,
    _In_ const void* element,
    _In_ void*       userContext)
{
    const UsbHub_t* hub = element;
    _CRT_UNUSED(index);
    _CRT_UNUSED(userContext);

    // Connected devices must already be removed by the controllers. Status
    // queries can create port records on empty hubs, so free those before
    // destroying the table.
    for (int i = 0; i < USB_MAX_PORTS; i++) {
        free(hub->Ports[i]);
    }
}

static uint64_t hub_hash(const void* element)
{
    const struct UsbHub* hub = element;
    return hub->DeviceId;
}

static int hub_cmp(const void* element1, const void* element2)
{
    const struct UsbHub* hub1 = element1;
    const struct UsbHub* hub2 = element2;
    return hub1->DeviceId == hub2->DeviceId ? 0 : 1;
}

// Finds the USB device that a registered hub is, on the port of its parent
// hub. Returns NULL for a root hub and for a hub whose parent is not known.
static UsbPortDevice_t*
__FindHubDevice(
    _In_ const UsbHub_t* hub)
{
    UsbHub_t* parentHub;

    if (hub->ParentHubDeviceId == hub->DeviceId) {
        return NULL;
    }

    parentHub = hashtable_get(&g_hubs, &(struct UsbHub) { .DeviceId = hub->ParentHubDeviceId });
    if (parentHub == NULL) {
        return NULL;
    }

    for (int i = 0; i < USB_MAX_PORTS; i++) {
        if (parentHub->Ports[i] && parentHub->Ports[i]->Device &&
            parentHub->Ports[i]->Device->DeviceId == hub->DeviceId) {
            return parentHub->Ports[i]->Device;
        }
    }
    return NULL;
}

/**
 * @brief Counts the hubs between a hub and the root port it hangs on. A hub
 * on a root port has depth 0, a hub behind that one depth 1.
 * @return OS_EOK, OS_ENOENT when a hub above is not registered, or
 *         OS_ENOTSUPPORTED when the hub is deeper than a route string can
 *         name.
 */
static oserr_t
__GetHubDepth(
    _In_  const UsbHub_t* hub,
    _Out_ uint8_t*        depthOut)
{
    const UsbHub_t* above;
    uint8_t         depth = 0;

    *depthOut = 0;
    above = hashtable_get(&g_hubs, &(struct UsbHub) { .DeviceId = hub->ParentHubDeviceId });

    // A root hub names itself as its parent.
    while (above != NULL && above->ParentHubDeviceId != above->DeviceId) {
        if (depth == USB_HUB_DEPTH_MAX) {
            return OS_ENOTSUPPORTED;
        }
        depth++;
        above = hashtable_get(&g_hubs, &(struct UsbHub) { .DeviceId = above->ParentHubDeviceId });
    }
    if (above == NULL) {
        return OS_ENOENT;
    }

    *depthOut = depth;
    return OS_EOK;
}

/**
 * @brief Tells a SuperSpeed hub its depth with SET_HUB_DEPTH.
 *
 * The hub uses the depth to find its own four bits in the route string of a
 * packet. Without it a hub that is not on a root port sends packets out of
 * the wrong port. Linux sends the request to every SuperSpeed hub, from its
 * hub driver (hub_activate). Here usbd sends it, as only usbd knows where a
 * hub sits in the tree.
 */
static oserr_t
__SetHubDepth(
    _In_ const UsbHub_t*  hub,
    _In_ UsbPortDevice_t* hubDevice,
    _In_ uint8_t          depth)
{
    enum USBTransferCode transferStatus;

    transferStatus = UsbExecutePacket(&hubDevice->Base, USBPACKET_DIRECTION_CLASS,
                                      USB_HUB_REQUEST_SET_DEPTH, depth, 0, 0, 0, NULL);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        ERROR("USB: SuperSpeed hub %u did not take its depth %u (code %u), the hub is not used",
              hub->DeviceId, depth, transferStatus);
        return OS_EDEVFAULT;
    }

    DEBUG("USB: SuperSpeed hub %u is at depth %u", hub->DeviceId, depth);
    return OS_EOK;
}

/**
 * @brief Waits for the controller driver to answer a configure_hub request.
 *
 * A request without an answer is given up, so the IPC client drops an answer
 * that comes later.
 *
 * @param deviceId The device ID of the hub the request is for.
 * @param context The sent request.
 * @return OS_EOK when the answer can be read, OS_ETIMEOUT when none came within
 *         USB_HUB_CONFIGURE_TIMEOUT_MS, or OS_EUNKNOWN when the wait failed.
 */
static oserr_t
__AwaitHubConfiguration(
    _In_ uuid_t                         deviceId,
    _In_ struct gracht_message_context* context)
{
    oserr_t osStatus = OS_EUNKNOWN;

    // The wait also returns 0 for a request that failed, so the state of the
    // request is checked as well.
    if (gracht_client_await_timeout(GetGrachtClient(), context, GRACHT_AWAIT_ASYNC,
            USB_HUB_CONFIGURE_TIMEOUT_MS) != 0) {
        if (errno == ETIMEDOUT) {
            osStatus = OS_ETIMEOUT;
            ERROR("USB: the controller driver did not answer in time (%i ms) to configure hub %u",
                  USB_HUB_CONFIGURE_TIMEOUT_MS, deviceId);
        } else {
            ERROR("USB: waiting for the controller driver to configure hub %u failed: errno %i",
                  deviceId, errno);
        }
    } else if (gracht_client_get_status(GetGrachtClient(), context) == GRACHT_MESSAGE_COMPLETED) {
        return OS_EOK;
    } else {
        ERROR("USB: the request to configure hub %u was not answered: errno %i", deviceId, errno);
    }

    if (gracht_client_abandon(GetGrachtClient(), context) != 0) {
        ERROR("USB: giving up the request to configure hub %u failed: errno %i", deviceId, errno);
    }
    return osStatus;
}

oserr_t
UsbCoreHubsRegisterAndConfigure(
    _In_ uuid_t   parentHubDeviceId,
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ int      portCount,
    _In_ uint16_t characteristics)
{
    oserr_t                  osStatus;
    oserr_t                  controllerStatus;
    UsbHub_t*                hub;
    UsbPortDevice_t*         hubDevice;
    UsbController_t*         controller;
    struct vali_link_message msg;
    bool                     isSuperSpeed;
    uint8_t                  depth = 0;

    // The registration reply must follow hardware completion. The hub driver
    // starts its interrupt pipe and port-power requests only after this reply.
    osStatus = UsbCoreHubsRegister(parentHubDeviceId, deviceId, driverId, portCount, characteristics);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    hub = UsbCoreHubsGet(deviceId);
    if (hub == NULL) {
        return OS_ENOENT;
    }
    
    if (hub->DeviceAddress == 0) {
        osStatus = OS_ENOENT;
        goto error;
    }

    // A hub that was enumerated at SuperSpeed or above routes by the route
    // string, which names a port with four bits.
    hubDevice = __FindHubDevice(hub);
    isSuperSpeed = hubDevice != NULL && hubDevice->Base.speed >= USBSPEED_SUPER;
    if (isSuperSpeed && portCount > USB_HUB_SUPERSPEED_PORTS_MAX) {
        ERROR("USB: SuperSpeed hub %u has %i ports, the most is %i, the hub is not used",
              deviceId, portCount, USB_HUB_SUPERSPEED_PORTS_MAX);
        osStatus = OS_ENOTSUPPORTED;
        goto error;
    }

    // The depth is worked out before anything is sent, so a hub that sits
    // too deep is refused without touching it.
    if (isSuperSpeed) {
        osStatus = __GetHubDepth(hub, &depth);
        if (osStatus != OS_EOK) {
            ERROR("USB: the depth of SuperSpeed hub %u cannot be worked out (%u), the hub is not used",
                  deviceId, osStatus);
            goto error;
        }
    }

    controller = UsbCoreControllerGet(hub->ControllerDeviceId);
    if (controller == NULL) {
        osStatus = OS_ENOENT;
        goto error;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(controller->DriverId);
    if (ctt_usbhost_configure_hub(GetGrachtClient(), &msg.base,
            hub->ControllerDeviceId, hub->DeviceAddress, (uint8_t)portCount,
            characteristics) != 0) {
        osStatus = OS_EUNKNOWN;
        goto error;
    }

    osStatus = __AwaitHubConfiguration(deviceId, &msg.base);
    if (osStatus != OS_EOK) {
        goto error;
    }

    if (ctt_usbhost_configure_hub_result(GetGrachtClient(), &msg.base, &controllerStatus) != 0) {
        osStatus = OS_EUNKNOWN;
        goto error;
    }
    
    if (controllerStatus != OS_EOK) {
        osStatus = controllerStatus;
        goto error;
    }

    // The hub driver powers the ports only after this registration has
    // answered, so no device is set up through a hub without its depth.
    if (isSuperSpeed) {
        osStatus = __SetHubDepth(hub, hubDevice, depth);
        if (osStatus != OS_EOK) {
            goto error;
        }
    }
    return OS_EOK;

error:
    // No downstream ports exist yet. Remove only this registration record.
    hashtable_remove(&g_hubs, &(struct UsbHub) { .DeviceId = deviceId });
    WARNING("USB: hub %u configuration failed (%u)", deviceId, osStatus);
    return osStatus;
}
