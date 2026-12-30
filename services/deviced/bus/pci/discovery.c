/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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
 * Discovery of the PCI hosts of the system. A host is the bridge between the
 * CPU and a tree of PCI buses. PciRecoverAndRepublish is the entry point. It
 * finishes the cleanup that an earlier call left behind, runs the discovery
 * method that matches the firmware, and retries the scan and the publication
 * of each host.
 *
 * The discovery methods are in discovery-acpi.c, discovery-dt.c and
 * discovery-legacy.c. This file keeps the state of a discovery pass and the
 * steps every method shares (see discovery-private.h): the error of the
 * pass, the list of hosts whose cleanup did not finish, and the attach of a
 * new host. The scan of the buses below a host is in scan.c.
 */

//#define __TRACE

#include <ddk/firmware/acpi.h>
#include <ddk/firmware/firmware.h>
#include <os/syslog.h>

#include <bus/pci/discovery-private.h>
#include <bus/pci/discovery.h>
#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
#include <bus/pci/publish.h>
#include <bus/pci/scan.h>

#include <firmware/tree/tree.h>

// The MSI policy, read once from the ACPI boot flags.
static int        g_msiDisabled;
static int        g_policyInitialized;
// Set once a discovery pass finished without an error that needs a retry.
static int        g_hostsDiscovered;
// Result of the discovery pass that runs now.
static oserr_t    g_discoveryStatus;
// A discovery error that no retry can fix. Later calls return it.
static oserr_t    g_discoveryFailure;
// Hosts whose destruction failed, linked through CleanupNext.
static PciHost_t* g_hostCleanup;

void
PciDiscoveryRecordError(
    _In_ oserr_t status)
{
    DmStartupResult_t result;

    // Retry only errors classified as temporary. Invalid firmware stays invalid
    // across startup attempts.
    __DmStartupFromStatus(status, &result);
    if (result.Outcome != DmStartupRetry) {
        return;
    }
    
    if (g_discoveryStatus == OS_EOK) {
        g_discoveryStatus = status;
    }
}

int
PciDiscoveryHostExists(
    _In_ uint32_t segment,
    _In_ uint8_t  busStart,
    _In_ uint8_t  busEnd)
{
    element_t* element;
    PciHost_t* host;

    _foreach(element, &g_pciRoots) {
        host = ((struct PciDevice*)element->value)->Host;
        if (host->Identification.Segment == segment &&
            host->Identification.BusStart == busStart &&
            host->Identification.BusEnd == busEnd) {
            return 1;
        }
    }
    return 0;
}

void
PciDiscoverySetResult(
    _In_ oserr_t status)
{
    g_discoveryStatus = status;
}

void
PciDiscoveryDiscardHost(
    _In_ PciHost_t*      host,
    _In_ struct FdtTree* tree)
{
    oserr_t status;

    if (host == NULL) {
        return;
    }
    // If construction failed before attachment, keep the firmware tree alive
    // until controller cleanup succeeds.
    if (tree != NULL && host->FirmwareTree == NULL) {
        FdtTreeAddReference(tree);
        host->FirmwareTree = tree;
    }
    status = PciHostDestroy(host);
    if (status != OS_EOK) {
        ERROR("PciDiscoveryDiscardHost: failed to destroy host %u, segment %u, buses %u-%u (%u)",
            host->Identification.HostId, host->Identification.Segment,
            host->Identification.BusStart, host->Identification.BusEnd, status);
        host->CleanupNext = g_hostCleanup;
        g_hostCleanup = host;
        g_discoveryStatus = status;
    }
}

oserr_t
PciDiscoveryAttachHost(
    _In_ PciHost_t*                host,
    _In_ const struct AcpiPciRoot* acpiRoot,
    _In_ struct FdtTree*           tree)
{
    oserr_t status;

    // The ACPI root holds the CPU address windows of the host. A host takes
    // its windows only while it is not registered, so this comes first.
    if (acpiRoot != NULL) {
        status = PciHostLoadAcpiRoot(host, acpiRoot);
        if (status != OS_EOK) {
            ERROR("PciDiscoveryAttachHost: failed to load the ACPI root of segment %u, buses %u-%u (%u)",
                host->Identification.Segment, host->Identification.BusStart,
                host->Identification.BusEnd, status);
            PciDiscoveryRecordError(status);
            PciDiscoveryDiscardHost(host, tree);
            return status;
        }
    }

    status = PciHostAttach(host, tree);
    if (status != OS_EOK) {
        ERROR("PciDiscoveryAttachHost: failed to attach segment %u, buses %u-%u (%u)",
            host->Identification.Segment, host->Identification.BusStart,
            host->Identification.BusEnd, status);
        PciDiscoveryRecordError(status);
        PciDiscoveryDiscardHost(host, tree);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__FinishHostCleanup(void)
{
    PciHost_t** link = &g_hostCleanup;
    PciHost_t*  host;
    PciHost_t*  next;
    oserr_t     status;
    oserr_t     result = OS_EOK;

    while (*link != NULL) {
        host = *link;
        next = host->CleanupNext;
        status = PciHostDestroy(host);
        if (status != OS_EOK) {
            ERROR("__FinishHostCleanup: failed to destroy host %u, segment %u, buses %u-%u (%u)",
                host->Identification.HostId, host->Identification.Segment,
                host->Identification.BusStart, host->Identification.BusEnd, status);
            result = status;
            link = &host->CleanupNext;
            continue;
        }
        *link = next;
    }
    return result;
}

int
PciIsMsiAvailable(void)
{
    if (g_msiDisabled) {
        return 0;
    }
    return 1;
}

static oserr_t
__InitializeDiscoveryPolicy(void)
{
    AcpiDescriptor_t  acpi = { 0 };
    DmStartupResult_t result;
    oserr_t           status;

    if (g_policyInitialized) {
        return OS_EOK;
    }
    status = AcpiQueryStatus(&acpi);
    __DmStartupFromStatus(status, &result);
    if (result.Outcome == DmStartupRetry) {
        WARNING("__InitializeDiscoveryPolicy: ACPI status query requires a retry (%u)", status);
        return status;
    }
    
    if (status != OS_EOK) {
        TRACE("__InitializeDiscoveryPolicy: ACPI unavailable (%u)", status);
    } else {
        TRACE("__InitializeDiscoveryPolicy: ACPI version 0x%x (BootFlags 0x%x)",
              acpi.Version, acpi.BootFlags);
        g_msiDisabled = (acpi.BootFlags & ACPI_IA_NO_MSI) != 0;
    }

    // Keep the policy fixed once hosts can use it, including discovery retries.
    g_policyInitialized = 1;
    return OS_EOK;
}

static oserr_t
__DiscoverHosts(void)
{
    OSFirmwareInfo_t firmware = { 0 };
    oserr_t          status;

    // Retry only unfinished startup. Registered hosts are skipped before any
    // controller writes, and completed discovery does not rescan for hot-plug.
    if (g_hostsDiscovered) {
        return OS_EOK;
    }

    g_discoveryStatus = OS_EOK;
    status = __InitializeDiscoveryPolicy();
    if (status != OS_EOK) {
        return status;
    }

    status = FirmwareQuery(&firmware);
    if (status != OS_EOK) {
        ERROR("__DiscoverHosts: firmware query failed (%u)", status);
        return status;
    }
    switch (firmware.Primary) {
        case OSFIRMWARE_ACPI:
            PciDiscoverAcpiHosts();
            break;
        case OSFIRMWARE_DEVICETREE:
            PciDiscoverDeviceTreeHosts();
            break;
        default:
            TRACE("__DiscoverHosts: no PCI discovery method for firmware type %u", firmware.Primary);
            break;
    }

#ifdef __OSCONFIG_HAS_LEGACY_PCI
    if (firmware.Primary != OSFIRMWARE_ACPI && g_pciRoots.head == NULL && g_discoveryStatus == OS_EOK) {
        PciDiscoverLegacyHost(NULL);
    }
#endif

    if (g_pciRoots.head == NULL) {
        WARNING("__DiscoverHosts: no usable PCI configuration hosts");
    }
    g_hostsDiscovered = g_discoveryStatus == OS_EOK;
    return g_discoveryStatus;
}

void
PciRecoverAndRepublish(
    _Out_ DmStartupResult_t* result)
{
    element_t*        element;
    PciHost_t*        host;
    oserr_t           status;
    DmStartupResult_t next;

    // Finish releasing failed hosts before another discovery attempt, even if
    // their setup error prevents further startup attempts.
    status = __FinishHostCleanup();
    __DmStartupRetryResult(status, result);
    if (status != OS_EOK) {
        goto recover_hosts;
    }

    if (g_discoveryFailure != OS_EOK) {
        __DmStartupFromStatus(g_discoveryFailure, result);
        goto recover_hosts;
    }

    status = __DiscoverHosts();
    __DmStartupFromStatus(status, result);
    if (g_hostCleanup != NULL) {
        result->Outcome = DmStartupRetry;
    } else if (result->Outcome == DmStartupFailed) {
        g_discoveryFailure = result->Status;
    }

recover_hosts:
    // Continue startup for other hosts after one fails. A host with a permanent
    // startup error must not be restarted on later attempts.
    _foreach(element, &g_pciRoots) {
        host = ((struct PciDevice*)element->value)->Host;
        if (host->Status.State == PciHostFailed ||
            host->Status.State == PciHostConfigurationUnknown) {
            next = (DmStartupResult_t) {
                .Status = host->Status.Error,
                .Outcome = DmStartupFailed
            };
        } else {
            status = PciRecoverScan(host);
            __DmStartupFromStatus(status, &next);
            if (status != OS_EOK) {
                ERROR("PciRecoverAndRepublish: scan recovery failed for host %u, "
                      "segment %u, buses %u-%u (%u)",
                    host->Identification.HostId, host->Identification.Segment,
                    host->Identification.BusStart, host->Identification.BusEnd, status);
            }
            if (next.Outcome == DmStartupComplete) {
                PciPublishDevice(element->value, &next);
                if (next.Outcome != DmStartupComplete) {
                    ERROR("PciRecoverAndRepublish: publication failed for host %u, "
                          "segment %u, buses %u-%u, outcome %u (%u)",
                        host->Identification.HostId, host->Identification.Segment,
                        host->Identification.BusStart, host->Identification.BusEnd,
                        next.Outcome, next.Status);
                }
            }
            
            if (next.Outcome == DmStartupFailed) {
                __PciHostSetState(host, PciHostFailed, next.Status);
            }
        }
        __DmStartupMerge(result, &next);
    }
}
