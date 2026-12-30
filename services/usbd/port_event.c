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
 * Service - USB Manager
 * Handles USB port connection changes and port errors.
 */

#define __TRACE

#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <os/syslog.h>
#include "manager.h"
#include <stdlib.h>


void
UsbCorePortEvent(
    _In_ uuid_t  hubDeviceId,
    _In_ uint8_t portAddress)
{
    UsbController_t*      controller = NULL;
    USBPortDescriptor_t portDescriptor;
    oserr_t             oserr;
    UsbHub_t*             hub;
    UsbPort_t*            port = NULL;

    TRACE("UsbCorePortEvent(deviceId=%u, portAddress=%u)", hubDeviceId, portAddress);

    // The hub and its controller must still be registered.
    hub = UsbCoreHubsGet(hubDeviceId);
    if (!hub) {
        // The hub was removed while its last reports waited for the worker.
        DEBUG("UsbCorePortEvent hub %u is not registered, port %u is ignored", hubDeviceId, portAddress);
        return;
    }

    controller = UsbCoreControllerGet(hub->ControllerDeviceId);
    if (!controller) {
        ERROR("UsbCorePortEvent controller related to hub was invalid");
        return;
    }

    // Read the port status before comparing it with the saved connection state.
    if (UsbHubQueryPort(hub->DriverId, hubDeviceId, portAddress, &portDescriptor) != OS_EOK) {
        ERROR("UsbCorePortEvent Query port failed");
        return;
    }

    port = UsbCoreHubsGetPort(hub, portAddress);
    if (!port) {
        ERROR("UsbCorePortEvent failed to retrieve port instance");
        return;
    }

    // A device can be pulled and another one plugged in before this event is
    // handled. The port then reads as connected both times. The old device is
    // removed here, and the new one is set up below. An event for a port whose
    // device is still there changes nothing: a plug can bounce, and a
    // controller driver reports connected ports again when it starts.
    if (portDescriptor.Connected == 1 && port->Connected == 1 && port->Device != NULL &&
        UsbCoreDevicesIsReplaced(port, &portDescriptor)) {
        DEBUG("[usb] [%u:%u] the device was replaced", hub->DeviceAddress, portAddress);
        oserr = UsbCoreDevicesDestroy(controller, port);
        if (oserr != OS_EOK) {
            WARNING("USB: port %u event failed (%u)", portAddress, oserr);
        }
        port->Speed     = portDescriptor.Speed;
        port->Enabled   = 0;
        port->Connected = 0;

        // The old device can have been a hub. Removing its record moves other
        // records in the hub table, so the pointer is not valid any more.
        hub = UsbCoreHubsGet(hubDeviceId);
        if (!hub) {
            ERROR("UsbCorePortEvent hub %u is gone after its device on port %u was removed",
                  hubDeviceId, portAddress);
            return;
        }
    }

    // Create or remove a device only when the connection state changes.
    if (portDescriptor.Connected == 1 && port->Connected == 0) {
        // Device setup updates the port status after reset. It logs the step
        // that failed itself, so a failure gives one line on the screen.
        oserr = UsbCoreDevicesCreate(controller, hub, port);
        if (oserr != OS_EOK) {
            TRACE("USB: port %u event failed (%u)", portAddress, oserr);
        }
    } else if (portDescriptor.Connected == 0 && port->Connected == 1) {
        // The device pointer is no longer valid after device removal.
        oserr = UsbCoreDevicesDestroy(controller, port);
        if (oserr != OS_EOK) {
            WARNING("USB: port %u event failed (%u)", portAddress, oserr);
        }

        port->Speed     = portDescriptor.Speed;              // TODO: invalid
        port->Enabled   = portDescriptor.Enabled;            // TODO: invalid
        port->Connected = portDescriptor.Connected;          // TODO: invalid
    } else {
        // Refresh the port status without changing the attached device.
        port->Speed     = portDescriptor.Speed;
        port->Enabled   = portDescriptor.Enabled;
        port->Connected = portDescriptor.Connected;
    }
}

// Removes the device of a port and treats the port as empty from then on. A later
// port event that finds a device there sets it up as a new one.
static void
__EmptyPort(
    _In_ UsbController_t* controller,
    _In_ UsbPort_t*       port)
{
    oserr_t oserr;

    if (port->Device) {
        oserr = UsbCoreDevicesDestroy(controller, port);
        if (oserr != OS_EOK) {
            WARNING("USB: removing the device on port %u failed (%u)", port->Address, oserr);
        }
    }
    port->Enabled   = 0;
    port->Connected = 0;
}

void
UsbCorePortError(
    _In_ uuid_t  hubDeviceId,
    _In_ uint8_t portAddress)
{
    UsbController_t* controller;
    UsbHub_t*        hub;
    UsbPort_t*       port;

    TRACE("UsbCorePortError(deviceId=%u, portAddress=%u)", hubDeviceId, portAddress);

    // The hub and its controller must still be registered.
    hub = UsbCoreHubsGet(hubDeviceId);
    if (!hub) {
        // The hub was removed while its last reports waited for the worker.
        DEBUG("UsbCorePortError hub %u is not registered, port %u is ignored", hubDeviceId, portAddress);
        return;
    }

    controller = UsbCoreControllerGet(hub->ControllerDeviceId);
    if (!controller) {
        ERROR("UsbCorePortError controller related to hub was invalid");
        return;
    }

    port = UsbCoreHubsGetPort(hub, portAddress);
    if (!port) {
        ERROR("UsbCorePortError failed to retrieve port instance");
        return;
    }

    // The hub gave the port up, so nothing is attached to it as far as the
    // USB stack knows.
    __EmptyPort(controller, port);
}

void
UsbCoreDriverEnded(
    _In_ uuid_t deviceId)
{
    UsbController_t* controller;
    UsbHub_t*        hub;
    UsbPort_t*       port;
    uuid_t           hubDeviceId;
    uint8_t          speed;

    TRACE("UsbCoreDriverEnded(deviceId=%u)", deviceId);

    // The device can have been pulled meanwhile, or it went with the hub it was
    // behind. deviced never gives an ID out twice, so this is no other device.
    port = UsbCoreHubsFindDevice(deviceId, &hubDeviceId);
    if (!port) {
        DEBUG("[usb] the driver of device %u has ended, the device is gone already", deviceId);
        return;
    }

    hub = UsbCoreHubsGet(hubDeviceId);
    if (!hub) {
        ERROR("UsbCoreDriverEnded hub %u of device %u is not registered", hubDeviceId, deviceId);
        return;
    }

    controller = UsbCoreControllerGet(hub->ControllerDeviceId);
    if (!controller) {
        ERROR("UsbCoreDriverEnded controller %u of device %u is not registered",
              hub->ControllerDeviceId, deviceId);
        return;
    }

    DEBUG("[usb] [%u:%u] the driver of device %u has ended, the device is taken off the bus",
          hub->DeviceAddress, port->Address, deviceId);

    // deviced does not start the driver again, so the device cannot be used. The
    // records of the hubs move while devices are removed, the port does not.
    speed = port->Device->Base.Speed;
    __EmptyPort(controller, port);

    // A SuperSpeed port stays on. Its packets go to one port only, so an address
    // that is used twice does no harm. A SuperSpeed root port that was disabled may
    // not report the next plug.
    if (speed >= USBSPEED_SUPER) {
        return;
    }

    hub = UsbCoreHubsGet(hubDeviceId);
    if (!hub) {
        ERROR("UsbCoreDriverEnded hub %u is gone after its device on port %u was removed",
              hubDeviceId, port->Address);
        return;
    }

    // This must stay in the same command as the removal. The address of the device
    // is free now, and the next command can set up another device.
    UsbCoreDevicesDisablePort(controller, hub, port);
}
