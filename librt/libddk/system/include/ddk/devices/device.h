/**
 * MollenOS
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
 * Device Definitions & Structures
 * - This header describes the base device-structure, prototypes
 *   and functionality, refer to the individual things for descriptions
 */

#ifndef __DDK_DEVICES_DEVICE_H__
#define __DDK_DEVICES_DEVICE_H__

#include <ddk/ddkdefs.h>

_CODE_BEGIN

#define DEVICE_REGISTER_FLAG_LOADDRIVER 0x00000001

// The bus of the device has ended every transfer of the device, and has no
// mapping of the memory of its driver any more.
#define DEVICE_UNREGISTER_FLAG_DMA_ENDED 0x00000001

/**
 * @brief Why a driver must let a device go (ctt_driver remove_device). The
 * reason tells the driver what it may still do.
 */
enum DeviceRemoveReason {
    // The hardware cannot be reached, and its bus has ended every transfer and
    // mapping it had for the device. The driver sends nothing to the device and
    // frees everything.
    DeviceRemoveGone = 0,
    // The hardware cannot be reached, but its bus could not prove that it let
    // go. The driver keeps every buffer the bus may still write.
    DeviceRemoveGoneBusNotStopped,
    // The hardware is present and the driver must stop it. deviced does not
    // send this reason yet.
    DeviceRemoveLeaving
};

typedef struct DeviceIdentification {
    char* Description;
    char* Manufacturer;
    char* Product;
    char* Revision;
    char* Serial;
} DeviceIdentification_t;

// The kind of a device description: which structure starts with the
// Device_t, and which variant it travels as in the device protocol. Length
// must be the size of that structure.
enum DeviceDescriptionKind {
    DeviceDescriptionBase,      // Device_t
    DeviceDescriptionBus,       // BusDevice_t
    DeviceDescriptionUsb,       // UsbDevice_t
    DeviceDescriptionPlatform,  // PlatformDevice_t
    DeviceDescriptionAcpi       // AcpiDevice_t
};

// Device Information
// This is used both by the devicemanager and by the driver to match
typedef struct Device {
    uuid_t                     Id;
    uuid_t                     ParentId;
    enum DeviceDescriptionKind Kind;
    size_t                     Length;
    DeviceIdentification_t     Identification;

    unsigned int               VendorId;
    unsigned int               ProductId;
    unsigned int               Class;
    unsigned int               Subclass;
} Device_t;

/**
 * @brief Registers a new device in the device manager and optionally queries
 * for a driver for it.
 *
 * @param device      Device description. On success, device->Id is set to the
 *                    assigned ID. Unchanged on failure.
 * @param flags       0, or DEVICE_REGISTER_FLAG_LOADDRIVER.
 * @param deviceIdOut Optional output receiving the assigned ID on success.
 *                    Unchanged on failure.
 * @return OS_EOK on success, or an error from validation, transport, or the
 *         device manager.
 */
DDKDECL(oserr_t,
DeviceRegister(
    _InOut_   Device_t*    device,
    _In_      unsigned int flags,
    _Out_Opt_ uuid_t*      deviceIdOut));

/**
 * @brief Removes a device that this process has registered. The device manager
 * asks the driver of the device to let it go, and drops the device. The driver
 * keeps running and serves its other devices.
 *
 * The call waits at most 20 seconds. The driver has 10 of them to answer.
 *
 * @param deviceId ID that DeviceRegister returned.
 * @param flags 0, or DEVICE_UNREGISTER_FLAG_DMA_ENDED.
 * @return OS_EOK when the driver let the device go, or when it had no driver.
 *         OS_ETIMEOUT when the driver or the device manager did not answer in
 *         time, and OS_EPROTOCOL when the request failed. Otherwise the answer
 *         of the device manager (sys_device unregister in
 *         protocols/device.gr). After any other result than OS_EOK the driver
 *         may still use the device.
 */
DDKDECL(oserr_t,
DeviceUnregister(
    _In_ uuid_t       deviceId,
    _In_ unsigned int flags));

_CODE_END
#endif //!__DDK_DEVICES_DEVICE_H__
