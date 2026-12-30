/* MollenOS
 *
 * Copyright 2011, Philip Meulengracht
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
 * (Bus) Device Definitions & Structures
 * - This header describes the base device-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __DDK_DEVICES_BUS_H__
#define __DDK_DEVICES_BUS_H__

#include <ddk/ddkdefs.h>
#include <ddk/devices/device.h>
#include <ddk/io.h>

_CODE_BEGIN

#define DEVICEMANAGER_MAX_IOSPACES 6

// Ioctl-Bus Specific Flags
#define DEVICEMANAGER_IOCTL_ENABLE            0x00000001
#define DEVICEMANAGER_IOCTL_IO_ENABLE         0x00000002
#define DEVICEMANAGER_IOCTL_MMIO_ENABLE       0x00000004
#define DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE  0x00000008
#define DEVICEMANAGER_IOCTL_FASTBTB_ENABLE    0x00000010  // Fast Back-To-Back
#define DEVICEMANAGER_IOCTL_MEMWRTINVD_ENABLE 0x00000020

// Ioctl-Ext Specific Flags
#define DEVICEMANAGER_IOCTL_EXT_WRITE        0x00000000
#define DEVICEMANAGER_IOCTL_EXT_READ         0x80000000

// Values match sys.bus_type in the device protocol.
typedef enum BusType {
    BusTypeGeneric = 0, // Bus device without PCI configuration-space identity.
    BusTypePci = 1
} BusType_t;

// Device Bus Information 
// This describes the location on the bus, and these informations
// can be used to control the bus-device
typedef struct BusDevice {
    Device_t     Base;
    DeviceIo_t   IoSpaces[DEVICEMANAGER_MAX_IOSPACES];
    int          InterruptLine;
    int          InterruptPin;
    unsigned int InterruptAcpiConform;
    BusType_t    Type;
    unsigned int Segment;
    unsigned int Bus;
    unsigned int Slot;
    unsigned int Function;
} BusDevice_t;

/**
 * @brief Reads a bus configuration register through the device manager.
 *
 * @param deviceId Target device handle.
 * @param offset   Byte offset of the register within configuration space.
 * @param width    Access width in bytes.
 * @param valueOut Receives the register value on success. Unchanged on failure.
 * @return OS_EOK on success, OS_EINVALPARAMS for a missing output pointer, or
 *         an error from transport or the device manager.
 */
DDKDECL(oserr_t,
DeviceBusReadConfig(
    _In_  uuid_t       deviceId,
    _In_  unsigned int offset,
    _In_  size_t       width,
    _Out_ size_t*      valueOut));

/**
 * @brief Writes a bus configuration register through the device manager.
 *
 * @param deviceId Target device handle.
 * @param offset   Byte offset of the register within configuration space.
 * @param width    Access width in bytes.
 * @param value    Value to write.
 * @return OS_EOK on success, or an error from transport or the device manager.
 */
DDKDECL(oserr_t,
DeviceBusWriteConfig(
    _In_ uuid_t       deviceId,
    _In_ unsigned int offset,
    _In_ size_t       width,
    _In_ size_t       value));

_CODE_END
#endif //!__DDK_DEVICES_BUS_H__
