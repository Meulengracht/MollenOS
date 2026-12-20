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
 * The reset pulse of a PHY is sent by the dependency layer, on every bus
 * (dependency/consumer/phy-reset.c). The platform bus does not yet hold a
 * MAC back until the GPIO controller of its PHY reset line works, as the RP1
 * bus does. The first PHY reset of the MAC's driver could then find no
 * controller. So a GENET whose firmware node names a reset line is still
 * refused before it is prepared.
 */

#include <ddk/utils.h>
#include <firmware/bindings/ethernet.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/ethernet.h>

// The MAC that is refused when its firmware node names a PHY reset line.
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

    // Nothing holds the MAC back until the controller of the line works.
    // Reject this configuration before enabling dependencies, since the PHY
    // could remain in reset.
    if (config.Reset.GpioPresent) {
        WARNING("PlatformEthernetCheckPrepare: node %u has a PHY reset GPIO, which the bus does not wait for (%u)",
                entry->Firmware.FirmwareNode, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}
