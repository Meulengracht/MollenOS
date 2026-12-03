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
 *
 * In a VALI_RPI5_EARLY_SERIAL build (__OSCONFIG_RPI5_EARLY_SERIAL) the kernel
 * writes its log to a UART that sits behind a PCI host. On the Raspberry Pi 5
 * that is UART0 of the RP1 chip. Starting that host resets its link and takes
 * the UART away from the kernel, so that one host is not started at all.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <string.h>

#include <bus/pci/discovery-private.h>
#include <bus/pci/host-private.h>
#include <bus/pci/scan.h>
#include <bus/pci/hosts/broadcom/bcm.h>

#include <firmware/bindings/pci.h>
#include <firmware/tree/shared-tree.h>
#include <firmware/tree/tree.h>

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
// This alias names RP1 UART0 in the tree. The kernel writes its log to that
// port at the address the build was given (VALI_RPI5_EARLY_SERIAL_ADDRESS),
// and does not read the alias. deviced uses the alias only to know which PCI
// host the port sits behind, so that host is the one it leaves alone.
#define __EARLY_SERIAL_ALIAS "serial0"

// Where the search for the PCI host that carries the kernel's log port stands.
// The search runs once, at the first host that device tree discovery reports,
// and its result is kept for the rest of the run. It only reads the tree.
enum __SerialHostSearch {
    // Not searched yet. The static state starts here.
    __SerialHostNotSearched = 0,
    // g_serialHostNode is the host that carries the log port. That host is
    // never started.
    __SerialHostFound,
    // The alias is missing, malformed, or names a node that is not below any
    // PCI host. Every host starts as usual.
    __SerialHostNone
};

static enum __SerialHostSearch g_serialHostSearch = __SerialHostNotSearched;
// Node offset of the host to leave alone. Valid in __SerialHostFound.
static uint32_t                g_serialHostNode;

/**
 * @brief Finds the PCI host that the kernel's log port sits behind.
 *
 * The rule: a host carries the port when the host's node path, followed by
 * "/", is the start of the path that the alias serial0 names. Take the Pi 5
 * value "/axi/pcie@1000120000/rp1/serial@30000". The paths checked are
 * "/axi", "/axi/pcie@1000120000" and "/axi/pcie@1000120000/rp1". The second one
 * is a PCI host, so that host carries the port. A path is only cut just before
 * a "/", so a host named "pcie@100012" can never match "pcie@1000120000".
 *
 * Only the alias text is compared. Whether the kernel could use the node
 * behind it does not matter here. The host is left alone either way, which
 * never risks taking the port away from the kernel.
 *
 * Sets g_serialHostSearch, and g_serialHostNode when a host is found. Logs one
 * WARNING with the result.
 *
 * @param tree Parsed firmware tree.
 */
static void
__FindSerialConsoleHost(
    _In_ const struct FdtTree* tree)
{
    const struct FdtResources* aliases;
    const struct FdtResources* node;
    enum FdtPciHostType        type;
    const char*                path;
    uint32_t                   length;
    size_t                     end;

    g_serialHostSearch = __SerialHostNone;

    aliases = FdtTreeFindPath(tree, "/aliases", strlen("/aliases"));
    if (aliases == NULL) {
        WARNING("__FindSerialConsoleHost: the tree has no /aliases node, so no PCI host carries "
                "the kernel log port. Every PCI host is started");
        return;
    }

    path = (const char*)FdtProperty(&aliases->View, __EARLY_SERIAL_ALIAS, &length);
    if (path == NULL) {
        WARNING("__FindSerialConsoleHost: the tree has no alias " __EARLY_SERIAL_ALIAS
                ", so no PCI host carries the kernel log port. Every PCI host is started");
        return;
    }

    // The value must be one zero-terminated string that starts at the root.
    if (length < 2 || path[length - 1] != '\0' || strlen(path) != length - 1 || path[0] != '/') {
        WARNING("__FindSerialConsoleHost: alias " __EARLY_SERIAL_ALIAS " of length %u is not a "
                "full node path, so no PCI host carries the kernel log port. Every PCI host is started",
                length);
        return;
    }

    // Look up each leading part of the path that ends just before a "/".
    // The first one that is a PCI host is the host that carries the port.
    for (end = 1; path[end] != '\0'; end++) {
        if (path[end] != '/') {
            continue;
        }

        node = FdtTreeFindPath(tree, path, end);
        if (node == NULL) {
            // A missing node has no children, so no longer part can exist.
            break;
        }

        if (FdtPciHostType(&node->View, &type)) {
            g_serialHostNode = node->NodeOffset;
            g_serialHostSearch = __SerialHostFound;
            // A log line holds at most 255 characters (OSKERNELLOG_MESSAGE_MAX),
            // so the reason is kept short. BUILDING.md explains it in full.
            WARNING("__FindSerialConsoleHost: not starting PCI host %.*s, the kernel log port %s "
                    "is behind it (VALI_RPI5_EARLY_SERIAL). Its devices (RP1 on Pi 5) are missing",
                    (int)end, path, path);
            return;
        }
    }

    WARNING("__FindSerialConsoleHost: alias " __EARLY_SERIAL_ALIAS " names %s, which is not below "
            "a PCI host. Every PCI host is started", path);
}
#endif

/**
 * @brief Starts a Broadcom PCI host, attaches it and scans its buses.
 *
 * A link that does not come up (OS_ENOTCONNECTED) means that no device sits
 * in the slot, like the empty PCIe slot of the Compute Module 5 IO board.
 * That is reported once and is not a startup error, so device startup does
 * not retry the host. The host is started again only when a later discovery
 * pass runs for another reason, as the hardware does not report a device
 * that is plugged in later.
 *
 * @param firmwareHost Host description from the device tree.
 * @param tree Firmware tree that the host keeps a reference on.
 */
static void
__DiscoverBroadcomHost(
    _In_ const struct FdtPciHost* firmwareHost,
    _In_ struct FdtTree*          tree)
{
    PciHost_t* host;
    oserr_t    status;

    status = BcmPciHostCreate(firmwareHost, &host);
    if (status == OS_ENOTCONNECTED) {
        WARNING("__DiscoverBroadcomHost: no device on segment %u, buses %u-%u, the PCIe link did "
                "not come up. The host is not started",
            firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd);
        // The host is only returned when its cleanup failed. The discard
        // keeps it for another cleanup attempt and requests a retry for that.
        PciDiscoveryDiscardHost(host, tree);
        return;
    }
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
    PciNumberPendingBridges(host);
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

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    // Decide before anything is done with the host. Creating a host maps its
    // registers, resets it and brings up its link, and the scan reads its
    // configuration space. None of that may happen to the host that carries
    // the kernel's log port, and nothing is published for it.
    if (g_serialHostSearch == __SerialHostNotSearched) {
        __FindSerialConsoleHost(tree);
    }
    if (g_serialHostSearch == __SerialHostFound && firmwareHost->NodeOffset == g_serialHostNode) {
        TRACE("__OnFdtPciHost: not starting segment %u, buses %u-%u, it carries the kernel log port",
            firmwareHost->Segment, firmwareHost->BusStart, firmwareHost->BusEnd);
        return;
    }
#endif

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
