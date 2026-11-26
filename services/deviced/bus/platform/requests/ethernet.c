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
 * Ethernet MAC rules of the platform bus.
 *
 * The bus cannot drive a PHY reset GPIO yet. A MAC whose firmware node names
 * one is refused before it is prepared, and a PHY reset request for it is
 * answered as unsupported.
 */

#include <ddk/utils.h>
#include <firmware/bindings/ethernet.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/ethernet.h>
#include <bus/platform/requests/prepare.h>

// The MAC whose PHY reset line the bus would have to drive itself.
#define PLATFORM_ETHERNET_GENET_COMPATIBLE "brcm,bcm2711-genet-v5"

oserr_t
PlatformEthernetCheckPrepare(
    _In_ const struct PlatformEntry* entry)
{
    const struct FdtResources*         node = FdtTreeNode(entry->Bus->Tree, entry->Firmware.FirmwareNode);
    struct DeviceEthernetConfiguration config;
    oserr_t                            status;

    if (node == NULL) {
        ERROR("PlatformEthernetCheckPrepare: node %u is not in the firmware tree (%u)",
              entry->Firmware.FirmwareNode, OS_ENOENT);
        return OS_ENOENT;
    }

    if (!FdtCompatible(&node->View, PLATFORM_ETHERNET_GENET_COMPATIBLE)) {
        return OS_EOK;
    }

    status = FdtEthernetConfiguration(
        entry->Bus->Tree,
        entry->Firmware.FirmwareNode,
        &config
    );
    if (status != OS_EOK) {
        ERROR("PlatformEthernetCheckPrepare: node %u Ethernet description could not be decoded (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // Native GENET cannot drive a PHY reset GPIO here. Reject this configuration
    // before enabling dependencies, since the PHY could remain in reset.
    if (config.Reset.GpioPresent) {
        WARNING("PlatformEthernetCheckPrepare: node %u has a PHY reset GPIO, which the bus cannot drive (%u)",
                entry->Firmware.FirmwareNode, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
PlatformEthernetReset(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length)
{
    struct DeviceEthernetConfiguration config;
    oserr_t                            status;

    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {
        WARNING("PlatformEthernetReset: node %u PHY reset request has an invalid argument (length %zu)",
                entry->Firmware.FirmwareNode, length);
        return OS_EINVALPARAMS;
    }

    // DeviceStart validates preparation and the requesting process here. It
    // does not start the native MAC engine or perform another preparation.
    // PlatformDeviceSetStage logs its own failures.
    status = PlatformDeviceSetStage(entry, principal, DeviceStart);
    if (status != OS_EOK) {
        return status;
    }

    status = FdtEthernetConfiguration(entry->Bus->Tree, entry->Firmware.FirmwareNode, &config);
    if (status != OS_EOK) {
        ERROR("PlatformEthernetReset: node %u Ethernet configuration could not be read (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // No reset GPIO needs no action. If firmware specifies one, report it as
    // unsupported until this bus can drive the line.
    if (config.Reset.GpioPresent) {
        WARNING("PlatformEthernetReset: node %u has a PHY reset line, which this bus cannot drive yet",
                entry->Firmware.FirmwareNode);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}
