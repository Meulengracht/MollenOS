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
 * Display rules of the platform bus.
 *
 * On a Raspberry Pi the VideoCore firmware drives the display from boot on.
 * The display driver of Vali binds to the scaler (HVS), the first block of
 * the display pipeline, and must tell the firmware to stop before it programs
 * the display hardware itself. Telling the firmware to stop takes the display
 * away from everything that still draws on the firmware's framebuffer, so
 * only the driver of the scaler may ask.
 */

#include <ddk/utils.h>
#include <firmware/tree/reader.h>
#include <firmware/tree/tree.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/firmware.h>
#include <dependency/owners.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/display.h>

// The scalers whose driver may tell the firmware to stop driving the display.
static const char* const g_platformScalerCompatibles[] = {
    // BCM2711: Raspberry Pi 4, Pi 400, Compute Module 4.
    "brcm,bcm2711-hvs",
    // BCM2712: Raspberry Pi 5, Compute Module 5.
    "brcm,bcm2712-hvs"
};

#define __SCALER_COMPATIBLE_COUNT (sizeof(g_platformScalerCompatibles) / sizeof(g_platformScalerCompatibles[0]))

static int
__IsScaler(
    _In_ const struct PlatformEntry* entry)
{
    const struct FdtResources* node = FdtTreeNode(entry->Bus->Tree, entry->Firmware.FirmwareNode);

    if (node == NULL) {
        ERROR("__IsScaler: node %u is not in the firmware tree", entry->Firmware.FirmwareNode);
        return 0;
    }

    for (size_t i = 0; i < __SCALER_COMPATIBLE_COUNT; i++) {
        if (FdtCompatible(&node->View, g_platformScalerCompatibles[i])) {
            return 1;
        }
    }
    return 0;
}

// Steps:
// 1. Check the argument.
// 2. Refuse a device that is not a scaler. No other device may ask, whatever
//    its state.
// 3. Check that the caller prepared the device. A driver that has not
//    prepared its scaler has no business with the display yet.
// 4. Send the request to the firmware driver and wait for its answer.
oserr_t
PlatformDisplayStopFirmware(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length)
{
    oserr_t status;

    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {
        ERROR("PlatformDisplayStopFirmware: node %u has an invalid argument %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (!__IsScaler(entry)) {
        WARNING("PlatformDisplayStopFirmware: node %u is not a display scaler (%u)",
                entry->Firmware.FirmwareNode, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    // DmConsumerRequirePreparedBy logs its own failures.
    status = DmConsumerRequirePreparedBy(&entry->Consumer, principal, "firmware display stop request");
    if (status != OS_EOK) {
        return status;
    }

    // To the scaler's driver, OS_ENOTSUPPORTED means "this device may not
    // ask". A firmware driver that fails the request with that code has
    // failed, so DmOwnerDriverResult reports OS_EDEVFAULT, as for a clock.
    status = DmFirmwareStopDisplay();
    if (status != OS_EOK) {
        status = DmOwnerDriverResult(status);
        WARNING("PlatformDisplayStopFirmware: node %u could not tell the firmware to stop the display (%u)",
                entry->Firmware.FirmwareNode, status);
        return status;
    }

    NOTICE("Platform: %s told the firmware to stop driving the display", entry->Consumer.Name);
    return OS_EOK;
}
