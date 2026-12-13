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
 * Device Manager
 * - Implementation of the device manager in the operating system.
 *   Keeps track of devices, their loaded drivers and bus management.
 */

//#define __TRACE

#include <ddk/devices/acpi.h>
#include <ddk/devices/platform.h>
#include <ddk/utils.h>
#include <string.h>

#include "drivers-private.h"

// Finds the first name of a firmware list that the manifest list names holds.
// The firmware list is NUL-separated and in preference order: the compatible
// strings of a Device Tree node, or the _HID and then each _CID of an ACPI
// device. The answer is the position of that name, counted from 1, so
// firmware's first entry wins. 0 means no match, or a list that is absent,
// longer than limit, or malformed.
static unsigned int
__MatchFirmwareIds(
    _In_ const list_t*                      names,
    _In_ const struct DriverIdentification* identification,
    _In_ size_t                             limit)
{
    struct DriverCompatible* name;
    const char*              entry;
    const char*              end;
    size_t                   offset = 0;
    size_t                   length;
    unsigned int             rank = 1;
    unsigned int             best = 0;

    // The firmware descriptors have fixed-size arrays. Reject absent, empty,
    // or oversized data before reading from that array.
    if (identification->FirmwareIds == NULL || !identification->FirmwareIdLength ||
        identification->FirmwareIdLength > limit) {
        TRACE("__MatchFirmwareIds: absent or invalid firmware names, length %zu",
              identification->FirmwareIdLength);
        return 0;
    }

    // Validate the whole list even after a match. A malformed later item
    // invalidates the descriptor and must also reject the earlier match.
    while (offset < identification->FirmwareIdLength) {
        entry = identification->FirmwareIds + offset;

        // Bound the search to the remaining descriptor bytes, and reject an
        // unterminated or empty item so malformed data can never match a name.
        end = memchr(entry, 0, identification->FirmwareIdLength - offset);
        if (end == NULL || end == entry) {
            WARNING("__MatchFirmwareIds: malformed firmware name at offset %zu, length %zu",
                    offset, identification->FirmwareIdLength);
            return 0;
        }
        length = (size_t)(end - entry);

        foreach (i, names) {
            name = i->value;

            // Compare lengths before comparing bytes to avoid reading past
            // either string. Keep the earliest match in firmware order.
            if (!best && strlen(name->Name) == length &&
                !memcmp(name->Name, entry, length)) {
                best = rank;
            }
        }
        offset += length + 1;
        rank++;
    }
    return best;
}

static unsigned int
__MatchBusDevice(
    _In_ const struct DriverConfiguration*  configuration,
    _In_ const struct DriverIdentification* identification)
{
    struct DriverVendor*  vendor;
    struct DriverProduct* product;

    // For bus devices, use the driver's numeric IDs even when the driver also
    // lists firmware compatible strings.
    // Vendor ID zero means no vendor identity was supplied, so it cannot
    // establish a vendor/product match. Products are scoped to their vendor.
    if (identification->VendorId) {
        foreach (i, &configuration->Vendors) {
            vendor = i->value;
            if (vendor->Id != identification->VendorId) {
                continue;
            }
            foreach (j, &vendor->Products) {
                product = j->value;
                if (product->Id == identification->ProductId) {
                    return 1;
                }
            }
        }
    }

    // Require at least one class component to be specified. Otherwise default
    // zero values on both sides could incorrectly make unrelated devices match.
    if (!identification->Class && !identification->Subclass) {
        return 0;
    }

    // A class match is less specific than a vendor/product match. Give it a
    // higher score so driver order cannot make it replace an exact match.
    if (identification->Class == configuration->Class &&
        identification->Subclass == configuration->Subclass) {
        return 2;
    }
    return 0;
}

unsigned int
DmDriverMatchScore(
    _In_ const struct DriverConfiguration*  configuration,
    _In_ const struct DriverIdentification* identification)
{
    unsigned int score;

    TRACE("DmDriverMatchScore(kind=%u)", identification->Kind);

    // A device that firmware described is identified by its ordered names
    // alone. The numeric fields are not a fallback, as they may just be zero
    // defaults. An ACPI device is only matched by "acpi-ids", never by
    // "compatibles", as it has no Device Tree properties a driver could read.
    switch (identification->Kind) {
        case DriverIdentityPlatform:
            score = __MatchFirmwareIds(&configuration->Compatibles, identification,
                                       PLATFORM_DEVICE_MAX_COMPATIBLES);
            break;
        case DriverIdentityAcpi:
            score = __MatchFirmwareIds(&configuration->AcpiIds, identification, ACPI_DEVICE_MAX_IDS);
            break;
        case DriverIdentityBus:
            score = __MatchBusDevice(configuration, identification);
            break;
        default:
            WARNING("DmDriverMatchScore: unknown identity kind %u", identification->Kind);
            score = 0;
            break;
    }

    if (score != 0) {
        TRACE("DmDriverMatchScore: matched with score %u", score);
    }
    return score;
}
