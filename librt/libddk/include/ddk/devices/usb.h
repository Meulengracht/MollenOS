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

#ifndef __DDK_USBDEVICE_H__
#define __DDK_USBDEVICE_H__

#include <ddk/ddkdefs.h>
#include <ddk/devices/device.h>

/**
 * @brief How a driver reaches a USB device: its controller, its hub and its
 * address.
 *
 * configuration_index is the position of the configuration that usbd
 * selected, counted from 0 in the order the device lists its configurations.
 * It is not bConfigurationValue. configuration_length is the wTotalLength of
 * that configuration, or 0 while it has not been read.
 */
typedef struct usb_device_context {
	uuid_t   controller_device_id;
	uuid_t   controller_driver_id;
	uuid_t   hub_device_id;
	uuid_t   hub_driver_id;
    uint8_t  hub_address;
    uint8_t  port_address;
    uint8_t  device_address;
    uint8_t  configuration_index;
    uint16_t configuration_length;
    uint16_t device_mps;
    uint8_t  speed;
} usb_device_context_t;

typedef struct UsbDevice {
    Device_t             Base;
    usb_device_context_t DeviceContext;
} UsbDevice_t;

#endif //!__DDK_USBDEVICE_H__
