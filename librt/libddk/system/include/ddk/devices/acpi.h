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
 * ACPI devices. deviced publishes one for each device of the ACPI namespace
 * that the ACPI device bus lists (docs/acpi-device-bus-design.md, D16). The
 * description holds the identity of the device only. Its resources come
 * from the bus when a driver asks for them.
 */

#ifndef __DDK_DEVICES_ACPI_H__
#define __DDK_DEVICES_ACPI_H__

#include <ddk/devices/device.h>
#include <string.h>

#define ACPI_DEVICE_VERSION 1

// Size limits of the identity, NUL bytes included.
// Ids:  the _HID, then each _CID, each ended by a NUL byte.
// Id:   one entry of Ids. A _HID is 7 or 8 characters, but a _CID can be
//       a longer string. An ID that does not fit is left out, never cut.
// Uid:  the _UID. An integer _UID is written in decimal (at most 20 digits).
// Path: the absolute namespace path with padded segments (\_SB_.USB3). That
//       is 5 characters per level, so 51 levels fit.
#define ACPI_DEVICE_MAX_IDS    256
#define ACPI_DEVICE_MAX_ID     64
#define ACPI_DEVICE_MAX_UID    32
#define ACPI_DEVICE_MAX_PATH   256

// The kernel drives this device (a timer, the interrupt controller or the
// console of the SPCR or DBG2 table). It is published so the log and tools
// can show it, but a driver is never bound to it (D26).
#define ACPI_DEVICE_KERNEL_MANAGED 0x1U
#define ACPI_DEVICE_FLAGS_KNOWN    ACPI_DEVICE_KERNEL_MANAGED

/**
 * @brief The identity of one ACPI namespace device.
 * Status is the value _STA returned, or 0x0F when the device has no _STA.
 * Ids holds IdLength bytes: the _HID first, then each _CID, each a non-empty
 * string ended by a NUL byte. Uid and Path are NUL-terminated strings. Uid is
 * empty when the device has no _UID.
 */
typedef struct AcpiDevice {
    Device_t Base;
    uint32_t Version;
    uint32_t Status;
    uint32_t Flags;
    uint32_t IdLength;
    char     Ids[ACPI_DEVICE_MAX_IDS];
    char     Uid[ACPI_DEVICE_MAX_UID];
    char     Path[ACPI_DEVICE_MAX_PATH];
} AcpiDevice_t;

/**
 * @brief Checks that a description has the layout AcpiDevice_t promises, so a
 * receiver can read its strings without running past them.
 *
 * @param device The description to check.
 * @return 1 when the length, version and flags are known, Ids is a list of
 *         non-empty strings of at most ACPI_DEVICE_MAX_ID bytes each, and Uid
 *         and Path end inside their arrays with Path starting with '\'.
 *         0 otherwise.
 */
static inline bool
AcpiDeviceValidate(
    _In_ const AcpiDevice_t* device)
{
    const char* end;
    size_t      offset = 0;

    if (device->Base.Kind != DeviceDescriptionAcpi ||
        device->Base.Length != sizeof(*device) ||
        device->Version != ACPI_DEVICE_VERSION) {
        return false;
    }

    if (device->Flags & ~ACPI_DEVICE_FLAGS_KNOWN) {
        return false;
    }

    if (!device->IdLength || device->IdLength > ACPI_DEVICE_MAX_IDS) {
        return false;
    }

    // Every entry must be ended by a NUL byte inside IdLength, be non-empty
    // and fit the limit of one ID.
    while (offset < device->IdLength) {
        end = memchr(device->Ids + offset, 0, device->IdLength - offset);
        if (end == NULL || end == device->Ids + offset ||
            (size_t)(end - (device->Ids + offset)) >= ACPI_DEVICE_MAX_ID) {
            return false;
        }
        offset = (size_t)(end - device->Ids) + 1;
    }

    if (memchr(device->Uid, 0, sizeof(device->Uid)) == NULL ||
        memchr(device->Path, 0, sizeof(device->Path)) == NULL ||
        device->Path[0] != '\\') {
        return false;
    }
    return true;
}

/**
 * @brief Tells whether an ACPI device lists an ID, as its _HID or as one of
 * its _CID strings. Drivers use it to tell apart the devices of their
 * manifest's "acpi-ids", for example a keyboard from a mouse.
 *
 * @param device A description that passed AcpiDeviceValidate.
 * @param id     The ID to look for, NUL-terminated. Compared with case.
 * @return true when one entry of Ids equals id, false otherwise.
 */
static inline bool
AcpiDeviceHasId(
    _In_ const AcpiDevice_t* device,
    _In_ const char*         id)
{
    size_t offset = 0;
    size_t length;

    while (offset < device->IdLength) {
        const char* end = memchr(device->Ids + offset, 0, device->IdLength - offset);
        if (end == NULL) {
            return false;
        }
        length = (size_t)(end - (device->Ids + offset));
        if (!strcmp(device->Ids + offset, id)) {
            return true;
        }
        offset += length + 1;
    }
    return false;
}

#endif //!__DDK_DEVICES_ACPI_H__
