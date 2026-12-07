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
 * Turns the BARs (base address registers) of a PCI function into the I/O
 * resources its driver uses. PciRegisterBars creates one resource for each
 * assigned BAR, and PciDiagnoseBars logs a warning for each BAR that cannot be
 * used. Declared in bars.h, next to the BAR probing in bars.c and the address
 * assignment in bar-assignment.c.
 */

//#define __TRACE

#include <bus/pci/bars.h>
#include <bus/pci/host-private.h>
#include <ddk/devices/bus.h>
#include <ddk/utils.h>
#include <core/io.h>

static void
__CreateBarResource(
    _In_  PciHost_t*           bus,
    _In_  const BusDevice_t*   device,
    _Out_ DeviceIo_t*          resource,
    _In_  const struct PciBar* bar,
    _In_  unsigned int         index)
{
    uint64_t   physical = bar->CpuAddress;
    uint64_t   length = bar->Size;
    DeviceIo_t io = { 0 };
    oserr_t    status;

    if (bar->State != PciBarAssigned) {
        return;
    }

    if (bar->Space == PciAddressIo && bus->IoResourcePolicy == PciIoResourcePorts) {
        // The complete port range must fit before narrowing its base to 16 bits.
        if (length == 0 || physical > UINT16_MAX || length - 1 > UINT16_MAX - physical) {
            WARNING("__CreateBarResource: PCI %u:%u:%u.%u BAR%u port range 0x%llx+0x%llx exceeds 16 bits",
                bus->Identification.Segment, device->Bus, device->Slot, device->Function,
                index, (unsigned long long)physical, (unsigned long long)length);
            return;
        }
        status = DeviceIoCreatePort(&io, (uint16_t)physical, (size_t)length);
        if (status != OS_EOK) {
            ERROR("__CreateBarResource: PCI %u:%u:%u.%u BAR%u failed to register port range 0x%llx+0x%llx (%u)",
                bus->Identification.Segment, device->Bus, device->Slot, device->Function,
                index, (unsigned long long)physical, (unsigned long long)length, status);
            return;
        }
        *resource = io;
    } else {
        // Hosts without port I/O expose PCI I/O ranges through CPU memory addresses.
        status = DmIoCreateMemory(resource, physical, length);
        if (status != OS_EOK) {
            ERROR("__CreateBarResource: PCI %u:%u:%u.%u BAR%u failed to register memory range 0x%llx+0x%llx (%u)",
                bus->Identification.Segment, device->Bus, device->Slot, device->Function,
                index, (unsigned long long)physical, (unsigned long long)length, status);
            return;
        }
    }
}

void
PciRegisterBars(
    _In_ PciHost_t*          host,
    _In_ BusDevice_t*        device,
    _In_ const struct PciBar bars[PCI_BAR_COUNT])
{
    unsigned int i;

    TRACE("PciRegisterBars(%u:%u:%u.%u)", host->Identification.Segment,
        device->Bus, device->Slot, device->Function);

    for (i = 0; i < PCI_BAR_COUNT; i++) {
        __CreateBarResource(
            host,
            device,
            &device->IoSpaces[i],
            &bars[i],
            i
        );
    }
}

void
PciDiagnoseBars(
    _In_ PciHost_t*          host,
    _In_ const BusDevice_t*  device,
    _In_ const struct PciBar bars[PCI_BAR_COUNT])
{
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        // PciAssignHostBars places these BARs on a host whose windows are
        // assignable, such as a BCM2712 host after its PCIe reset, and
        // reports a BAR it can't place.
        if (host->Resources.Policy == PciHostWindowsAssignable && PciBarNeedsAddress(&bars[i])) {
            TRACE("PciDiagnoseBars: PCI %u:%u:%u.%u BAR%u needs an address (state %u)",
                host->Identification.Segment, device->Bus, device->Slot, device->Function,
                i, bars[i].State);
            continue;
        }

        if (bars[i].State == PciBarUnassigned) {
            WARNING("PciDiagnoseBars: PCI %u:%u:%u.%u BAR%u is unassigned (size 0x%llx)",
                host->Identification.Segment, device->Bus, device->Slot, device->Function,
                i, (unsigned long long)bars[i].Size);
        } else if (bars[i].State == PciBarOutsideWindow) {
            WARNING("PciDiagnoseBars: PCI %u:%u:%u.%u BAR%u is outside host windows",
                host->Identification.Segment, device->Bus, device->Slot, device->Function, i);
        } else if (bars[i].State == PciBarInvalid) {
            WARNING("PciDiagnoseBars: PCI %u:%u:%u.%u BAR%u has an invalid encoding or extent",
                host->Identification.Segment, device->Bus, device->Slot, device->Function, i);
        }
    }
}
