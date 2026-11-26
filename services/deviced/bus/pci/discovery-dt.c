/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * PCI host discovery through the device tree. The PCI binding decoder
 * (firmware/bindings/pci.c) reports each enabled host node, and each one is
 * created here by its type: an ECAM host, or a Broadcom host of the
 * Raspberry Pi 4 (BCM2711) or 5 (BCM2712).
 */

//#define __TRACE

#include <ddk/utils.h>

#include <bus/pci/discovery-private.h>
#include <bus/pci/host-private.h>
#include <bus/pci/scan.h>
#include <bus/pci/hosts/broadcom/bcm.h>

#include <firmware/bindings/pci.h>
#include <firmware/tree/shared-tree.h>

static void
__DiscoverBroadcomHost(
    _In_ const struct FdtPciHost* firmwareHost,
    _In_ struct FdtTree*          tree)
{
    PciHost_t* host;
    oserr_t    status;

    status = BcmPciHostCreate(firmwareHost, &host);
    if (status != OS_EOK) {
        ERROR("__DiscoverBroadcomHost: failed to create segment %u, buses %u-%u, type %u (%u)",
            firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd,
            firmwareHost->Type, status);
        PciDiscoveryRecordError(status);
        PciDiscoveryDiscardHost(host, tree);
        return;
    }

    status = PciDiscoveryAttachHost(host, NULL, tree);
    if (status != OS_EOK) {
        return;
    }

    PciCheckBus(host->RootDevice, firmwareHost->BusStart);
    TRACE("__DiscoverBroadcomHost: initialized and enumerated segment %u, buses %u-%u",
        firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd);
}

static void
__OnFdtPciHost(
    _In_ const struct FdtPciHost* firmwareHost,
    _In_ void*                    context)
{
    struct FdtTree* tree = context;

    TRACE("__OnFdtPciHost(segment=%u, buses=%u-%u, type=%u)",
        firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd, firmwareHost->Type);

    if (PciDiscoveryHostExists(firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd)) {
        TRACE("__OnFdtPciHost: skipping existing segment %u, buses %u-%u",
            firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd);
        return;
    }

    switch (firmwareHost->Type) {
        case FdtPciHostEcam:
            PciDiscoverEcamHost(
                firmwareHost->Segment,
                firmwareHost->BusStart,
                firmwareHost->BusEnd,
                firmwareHost->EcamBase,
                firmwareHost,
                tree,
                NULL
            );
            break;
        case FdtPciHostBcm2711:
        case FdtPciHostBcm2712:
            __DiscoverBroadcomHost(firmwareHost, tree);
            break;
        default:
            WARNING("__OnFdtPciHost: segment %u, buses %u-%u has unsupported host type %u",
                firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd, firmwareHost->Type);
            break;
    }
}

void
PciDiscoverDeviceTreeHosts(void)
{
    struct FdtTree*   tree = FirmwareGetTree();
    DmStartupResult_t result;
    oserr_t           status;

    if (tree == NULL) {
        // Retry only while firmware startup can still produce a usable tree.
        FirmwareGetStartupResult(&result);
        TRACE("PciDiscoverDeviceTreeHosts: firmware tree unavailable, outcome %u (%u)",
            result.Outcome, result.Status);
        if (result.Outcome == DmStartupRetry) {
            PciDiscoveryRecordError(OS_EBUSY);
        }
        return;
    }

    status = FdtEnumeratePciHosts(tree, __OnFdtPciHost, tree);
    if (status != OS_EOK) {
        ERROR("PciDiscoverDeviceTreeHosts: PCI discovery failed (%u)", status);
        PciDiscoveryRecordError(status);
    }
}
