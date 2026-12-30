/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Contract Definitions & Structures (Usb-Device Contract)
 * - This header describes the base contract-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __DDK_DEVICES_USB_H__
#define __DDK_DEVICES_USB_H__

#include <ddk/ddkdefs.h>
#include <ddk/devices/device.h>

/**
 * @brief How a driver reaches a USB device: its controller, its hub and its
 * address.
 *
 * ConfigurationIndex is the position of the configuration that usbd selected,
 * counted from 0 in the order the device lists its configurations. It is not
 * bConfigurationValue. ConfigurationLength is the wTotalLength of that
 * configuration, or 0 while it has not been read.
 */
typedef struct UsbDeviceContext {
    uuid_t   ControllerDeviceId;
    uuid_t   ControllerDriverId;
    uuid_t   HubDeviceId;
    uuid_t   HubDriverId;
    uint8_t  HubAddress;
    uint8_t  PortAddress;
    uint8_t  DeviceAddress;
    uint8_t  ConfigurationIndex;
    uint16_t ConfigurationLength;
    uint16_t DeviceMps;
    uint8_t  Speed;
} UsbDeviceContext_t;

typedef struct UsbDevice {
    Device_t           Base;
    UsbDeviceContext_t DeviceContext;
} UsbDevice_t;

#endif //!__DDK_DEVICES_USB_H__
