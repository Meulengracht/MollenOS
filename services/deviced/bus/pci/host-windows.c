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
 * Loads the address windows of a PCI host. A window is a range of CPU addresses
 * that the host passes on to the devices on its buses. PciHostLoadAcpiRoot
 * takes the windows from the ACPI description of the host, and
 * PciHostLoadDtWindows takes them from its device tree node. Both are declared
 * in host-private.h.
 */

#include <bus/pci/acpi-query.h>
#include <bus/pci/host-private.h>
#include <firmware/bindings/pci.h>
#include <os/types/acpi_pci.h>
#include <os/syslog.h>
#include <stdlib.h>

oserr_t
PciHostLoadAcpiRoot(
    _In_ PciHost_t*               host,
    _In_ const struct AcpiPciRoot* root)
{
    struct PciAddressWindow* windows = NULL;
    struct AcpiPciQuery      query = { .Type = AcpiPciQueryWindow, .RootId = root->Id };
    union AcpiPciResult      result;
    size_t                   count = root->WindowCount;
    size_t                   used = 0;
    oserr_t                  status;

    if (count > SIZE_MAX / sizeof(struct PciAddressWindow)) {
        ERROR("PciHostLoadAcpiRoot: root %u reports %zu windows, too many to store", root->Id, count);
        return OS_EOVERFLOW;
    }

    if (root->WindowCount) {
        windows = calloc(root->WindowCount, sizeof(struct PciAddressWindow));
        if (!windows) {
            ERROR("PciHostLoadAcpiRoot: root %u window list of %u entries could not be allocated",
                root->Id, root->WindowCount);
            return OS_EOOM;
        }
    }

    for (uint32_t i = 0; i < root->WindowCount; i++) {
        query.Index = i;

        status = PciAcpiQuery(&query, &result);
        if (status != OS_EOK) {
            ERROR("PciHostLoadAcpiRoot: root %u window %u query failed (%u)", root->Id, i, status);
            free(windows);
            return status;
        }
        
        if (!__PciWindowValid(&result.Window)) {
            ERROR("PciHostLoadAcpiRoot: root %u window %u is invalid: space %u bus 0x%llx cpu 0x%llx "
                "length 0x%llx", root->Id, i, result.Window.Space, (unsigned long long)result.Window.BusBase,
                (unsigned long long)result.Window.PhysicalBase, (unsigned long long)result.Window.Length);
            free(windows);
            return OS_EINVALPARAMS;
        }
        
        // The usable windows come first, so both lists fit in one allocation
        // without sorting.
        if (!(result.Window.Attributes & PCI_WINDOW_LEFT_OUT)) {
            if (used != i) {
                ERROR("PciHostLoadAcpiRoot: root %u window %u comes after a range that was left out",
                    root->Id, i);
                free(windows);
                return OS_EINVALPARAMS;
            }
            used++;
        }
        windows[i] = result.Window;
    }

    // Only update the host once every query has succeeded. An empty _CRS window
    // list must still be respected, and means that no BARs can be mapped at all,
    // so we never fall back to identity mapping here. New addresses are only
    // given out when no range was left out (docs/pci-bar-assignment-design.md, M1).
    host->Resources.Windows = windows;
    host->Resources.Count = used;
    host->Resources.LeftOut = windows != NULL ? &windows[used] : NULL;
    host->Resources.LeftOutCount = count - used;
    host->Resources.Policy = used == count ? PciHostWindowsKeepAndFill : PciHostWindowsFixed;
    host->AcpiRootId = root->Id;
    host->AcpiDmaStatus = root->DmaStatus;
    host->AcpiDma = root->Dma;
    return OS_EOK;
}

oserr_t
PciHostLoadDtWindows(
    _In_ PciHost_t* host)
{
    struct PciAddressWindow* windows;
    const struct FdtPciHost* firmware = host->Firmware;

    // A host without firmware data, or with windows loaded already, has
    // nothing to load. This is a normal answer.
    if (!firmware || PciHostHasWindows(&host->Resources)) {
        return OS_EOK;
    }
    
    if (firmware->WindowCount > sizeof(firmware->Windows) / sizeof(firmware->Windows[0])) {
        ERROR("PciHostLoadDtWindows: segment %u reports %u windows, at most %u are supported",
            firmware->Segment, firmware->WindowCount,
            (unsigned)(sizeof(firmware->Windows) / sizeof(firmware->Windows[0])));
        return OS_EINVALPARAMS;
    }
    
    windows = calloc(firmware->WindowCount ? firmware->WindowCount : 1, sizeof(struct PciAddressWindow));
    if (!windows) {
        ERROR("PciHostLoadDtWindows: segment %u window list could not be allocated", firmware->Segment);
        return OS_EOOM;
    }

    for (unsigned int i = 0; i < firmware->WindowCount; i++) {
        windows[i].Space = firmware->Windows[i].Space;
        windows[i].Attributes = firmware->Windows[i].Attributes & PCI_WINDOW_PREFETCHABLE;
        windows[i].BusBase = firmware->Windows[i].BusBase;
        windows[i].PhysicalBase = firmware->Windows[i].PhysicalBase;
        windows[i].Length = firmware->Windows[i].Length;
        if (!__PciWindowValid(&windows[i])) {
            ERROR("PciHostLoadDtWindows: segment %u window %u is invalid: space %u bus 0x%llx cpu 0x%llx "
                "length 0x%llx", firmware->Segment, i, windows[i].Space,
                (unsigned long long)windows[i].BusBase, (unsigned long long)windows[i].PhysicalBase,
                (unsigned long long)windows[i].Length);
            free(windows);
            return OS_EINVALPARAMS;
        }
    }

    // Device-tree hosts keep their existing policy of assigning BARs. We set
    // the policy explicitly, as the common resource code does not assume it is
    // allowed just because Windows is set.
    host->Resources.Windows = windows;
    host->Resources.Count = firmware->WindowCount;
    host->Resources.Policy = PciHostWindowsAssignable;
    return OS_EOK;
}
