/**
 * MollenOS
 *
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
 *
 * MollenOS PCI Bus Driver 
 * - Enumerates the bus and registers the devices/controllers
 *   available in the system
 */

//#define __TRACE

#include <os/syslog.h>
#include <bus/pci/bars.h>
#include <bus/pci/host-private.h>
#include <bus/pci/config.h>
#include <ddk/devices/bus.h>
#include <string.h>

static uint64_t
__PciValidateBarSize(
    _In_ uint64_t base,
    _In_ uint64_t maxBase,
    _In_ uint64_t mask)
{
    uint64_t encodedSize = mask & maxBase;
    uint64_t size;

    if (!encodedSize) {
        return 0;
    }

    // BAR probing returns an address mask. Isolate its least-significant set
    // bit to obtain the actual power-of-two byte length. I/O resource lengths
    // are counts, so returning size - 1 truncates the final byte and rejects a
    // capability whose range ends exactly at the BAR boundary.
    size = encodedSize & ~(encodedSize - 1);
    if (base == maxBase && ((base | (size - 1)) & mask) != mask) {
        ERROR("__PciValidateBarSize: invalid BAR base 0x%llx, "
            "size mask 0x%llx, address mask 0x%llx",
            (unsigned long long)base, (unsigned long long)maxBase,
            (unsigned long long)mask);
        return 0;
    }
    return size;
}

// Fills in the CPU address and state of a BAR that has a bus address. The
// caller has set the bus address, size, space and attributes, and has checked
// that the size is not zero. Bus address 0 is accepted here.
static void
__DescribeAddressedBar(
    _In_    PciHost_t*     host,
    _InOut_ struct PciBar* bar)
{
    uint32_t space = bar->Space;
    uint32_t attributes = bar->Attributes;
    uint64_t address = bar->BusAddress;
    uint64_t size = bar->Size;
    oserr_t  oserr;

    // The last byte of the bus range must fit in a 64-bit address.
    if (size - 1 > UINT64_MAX - address) {
        ERROR("PciDescribeBar: space %u BAR bus range 0x%llx+0x%llx overflows",
            space, (unsigned long long)address, (unsigned long long)size);
        bar->State = PciBarInvalid;
        return;
    }
    
    bar->CpuAddress = address;
    if (PciHostHasWindows(&host->Resources)) {
        oserr = __PciTranslateWindow(
            host->Resources.Windows,
            host->Resources.Count,
            space,
            attributes,
            address,
            size,
            &bar->CpuAddress
        );
        if (oserr != OS_EOK) {
            // Every host with windows is looked at again before publication.
            // PciAssignHostBars moves such a BAR into a window when it may, and
            // PciFirmwareSetupRecord reports it on an ACPI host.
            TRACE("PciDescribeBar: segment %u space %u BAR at 0x%llx+0x%llx is outside the host windows (%u)",
                host->Identification.Segment, space, (unsigned long long)address,
                (unsigned long long)size, oserr);
            bar->CpuAddress = 0;
            bar->State = PciBarOutsideWindow;
            return;
        }
    }
    
    // Translation must also leave the last byte within the CPU address range.
    if (size - 1 > UINT64_MAX - bar->CpuAddress) {
        ERROR("PciDescribeBar: space %u BAR at bus address 0x%llx "
            "has overflowing CPU range 0x%llx+0x%llx",
            space, (unsigned long long)address, (unsigned long long)bar->CpuAddress,
            (unsigned long long)size);
        bar->State = PciBarInvalid;
        return;
    }
    bar->State = PciBarAssigned;
}

void
PciDescribeBar(
    _In_  PciHost_t*     host,
    _In_  uint32_t       space,
    _In_  uint32_t       attributes,
    _In_  uint64_t       address,
    _In_  uint64_t       size,
    _Out_ struct PciBar* bar)
{
    // A zero-sized BAR stays in the initial, absent state.
    memset(bar, 0, sizeof(*bar));
    bar->BusAddress = address;
    bar->Size = size;
    bar->Space = space;
    bar->Attributes = attributes;

    if (!size) {
        return;
    }

    // A BAR reads 0 after reset, so a probed address of 0 means that nobody
    // has assigned the BAR yet.
    if (!address) {
        TRACE("PciDescribeBar: unassigned BAR in space %u with size 0x%llx",
            space, (unsigned long long)size);
        bar->State = PciBarUnassigned;
        return;
    }
    __DescribeAddressedBar(host, bar);
}

void
PciDescribeAssignedBar(
    _In_  PciHost_t*     host,
    _In_  uint32_t       space,
    _In_  uint32_t       attributes,
    _In_  uint64_t       address,
    _In_  uint64_t       size,
    _Out_ struct PciBar* bar)
{
    // A zero-sized BAR stays in the initial, absent state.
    memset(bar, 0, sizeof(*bar));
    bar->BusAddress = address;
    bar->Size = size;
    bar->Space = space;
    bar->Attributes = attributes;

    if (!size) {
        return;
    }
    __DescribeAddressedBar(host, bar);
}

// Reads one BAR register, reads its size mask after writing all ones, and
// writes the address back. Device and bridge BARs are probed the same way. An
// all-ones read counts as zero.
static void
__ProbeBarRegister(
    _In_  PciHost_t*         bus,
    _In_  const BusDevice_t* device,
    _In_  size_t             offset,
    _Out_ uint32_t*          address,
    _Out_ uint32_t*          size)
{
    uint32_t space32;
    uint32_t size32;

    // Save the address, read the size mask, then restore the address.
    space32 = PciRead32(bus, device->Bus, device->Slot, device->Function, offset);
    PciWrite32(bus, device->Bus, device->Slot, device->Function, offset, PCI_BAR_SIZE_PROBE);
    size32 = PciRead32(bus, device->Bus, device->Slot, device->Function, offset);
    PciWrite32(bus, device->Bus, device->Slot, device->Function, offset, space32);

    // Clear all-ones values before decoding the address and size mask.
    if (size32 == PCI_BAR_READ_FAILED) {
        size32 = 0;
    }
    if (space32 == PCI_BAR_READ_FAILED) {
        space32 = 0;
    }
    *address = space32;
    *size = size32;
}

// Probes the upper register of a 64-bit memory BAR at offset, with the lower
// register right before it. Both halves are put back. space64 holds the lower
// address bits on entry and receives the full address. Returns the full size
// mask, which the caller turns into a byte count.
static uint64_t
__ProbeBarUpper(
    _In_    PciHost_t*         bus,
    _In_    const BusDevice_t* device,
    _In_    size_t             offset,
    _In_    uint32_t           attributes,
    _InOut_ uint64_t*          space64)
{
    uint32_t space32;
    uint32_t size32;
    uint64_t size64;

    // Keep both halves in probe mode before reading either mask.
    PciWrite32(bus, device->Bus, device->Slot, device->Function,
        offset - PCI_BAR_REGISTER_SIZE, PCI_BAR_SIZE_PROBE);

    // Save the upper address bits before probing the complete BAR.
    space32 = PciRead32(bus, device->Bus, device->Slot, device->Function, offset);
    PciWrite32(bus, device->Bus, device->Slot, device->Function, offset, PCI_BAR_SIZE_PROBE);
    size32 = PciRead32(bus, device->Bus, device->Slot, device->Function, offset);
    size64 = PciRead32(
        bus,
        device->Bus,
        device->Slot,
        device->Function,
        offset - PCI_BAR_REGISTER_SIZE
    ) & PCI_BAR_MEMORY_ADDRESS_MASK;
    PciWrite32(bus, device->Bus, device->Slot, device->Function, offset, space32);

    PciWrite32(bus, device->Bus, device->Slot, device->Function,
        offset - PCI_BAR_REGISTER_SIZE, (uint32_t)*space64 | attributes);

    // Combine both halves before converting the mask to a byte count.
    *space64 |= ((uint64_t)space32 << 32);
    size64   |= ((uint64_t)size32 << 32);
    return size64;
}

// Decodes an I/O BAR from its address and size mask. Stores the port address
// in space64 and returns the size in bytes (0 for an invalid mask).
static uint64_t
__DecodeIoBar(
    _In_  uint32_t  space32,
    _In_  uint32_t  size32,
    _Out_ uint64_t* space64)
{
    uint64_t size64;
    uint64_t mask64;

    mask64   = PCI_BAR_IO_ADDRESS_MASK;
    size64   = size32;
    *space64 = space32 & PCI_BAR_IO_ADDRESS_MASK;

    return __PciValidateBarSize(*space64, size64, mask64);
}

// Decodes a 32-bit memory BAR from its address and size mask. Stores the bus
// address in space64 and returns the size in bytes (0 for an invalid mask).
static uint64_t
__DecodeMemory32Bar(
    _In_  uint32_t  space32,
    _In_  uint32_t  size32,
    _Out_ uint64_t* space64)
{
    uint64_t size64;
    uint64_t mask64;

    *space64 = space32 & PCI_BAR_MEMORY_ADDRESS_MASK;
    size64   = size32 & PCI_BAR_MEMORY_ADDRESS_MASK;
    mask64   = PCI_BAR_MEMORY_ADDRESS_MASK;

    return __PciValidateBarSize(*space64, size64, mask64);
}

// Marks a 64-bit BAR in the last register as invalid, because its upper
// address bits have no register to live in.
static void
__MarkMissingUpper(
    _In_  PciHost_t*         bus,
    _In_  const BusDevice_t* device,
    _In_  int                index,
    _In_  size_t             offset,
    _In_  uint32_t           attributes,
    _Out_ struct PciBar*     bar)
{
    ERROR("__MarkMissingUpper: %u:%u:%u.%u BAR%u at register 0x%x "
        "has no upper register for a 64-bit BAR",
        bus->Identification.Segment, device->Bus, device->Slot,
        device->Function, (unsigned)index, (unsigned)offset);
    bar->State = PciBarInvalid;
    bar->Attributes = attributes;
    bar->Space = PciAddressMemory64;
}

static int
__BarCount(
    _In_ uint32_t headerType)
{
    if ((headerType & PCI_HEADER_TYPE_MASK) == PCI_HEADER_TYPE_CARDBUS) {
        return PCI_CARDBUS_BAR_COUNT;
    }
    if ((headerType & PCI_HEADER_TYPE_BRIDGE) == PCI_HEADER_TYPE_BRIDGE) {
        return PCI_BRIDGE_BAR_COUNT;
    }
    return PCI_BAR_COUNT;
}

void
PciProbeBars(
    _In_  PciHost_t*         bus,
    _In_  const BusDevice_t* device,
    _In_  uint32_t           headerType,
    _Out_ struct PciBar*     bars)
{
    int      count = __BarCount(headerType);
    int      isHostBridge = device->Base.Class == PCI_CLASS_BRIDGE &&
        device->Base.Subclass == PCI_BRIDGE_SUBCLASS_HOST;
    uint16_t command = 0;

    TRACE("PciProbeBars(%u:%u:%u.%u, header=0x%x)", bus->Identification.Segment,
        device->Bus, device->Slot, device->Function, headerType);

    memset(bars, 0, sizeof(struct PciBar) * PCI_BAR_COUNT);

    // AML on its own thread must not see a size mask, and its writes to the
    // command register must not be lost when the old value is put back.
    PciCriticalSectionEnter();

    // Size probing temporarily writes address bits. Disable decoding so those
    // transient addresses cannot redirect a real access to another resource.
    // A host bridge keeps decoding, as turning it off can cut the CPU off from
    // more than the BARs. Linux does the same (quirk_mmio_always_on).
    if (!isHostBridge) {
        command = PciRead16(bus, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
        PciWrite16(bus, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET,
            command & ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO));
    }

    for (int i = 0; i < count; i++) {
        uint32_t space32, size32;
        uint64_t space64, size64, mask64;
        int      barIndex = i;
        uint32_t memorySpace = 0;
        uint32_t attributes;
        size_t   offset = PCI_BAR_OFFSET(i);

        __ProbeBarRegister(bus, device, offset, &space32, &size32);

        attributes = space32 & ((space32 & PCI_BAR_IO_SPACE) ? PCI_BAR_IO_FLAGS_MASK : PCI_BAR_MEMORY_FLAGS_MASK);

        // Bit 0 selects port I/O space.
        if (space32 & PCI_BAR_IO_SPACE) {
            size64 = __DecodeIoBar(space32, size32, &space64);
        }
        // Bit 2 selects a 64-bit memory BAR, which uses two registers.
        else if (space32 & PCI_BAR_MEMORY_TYPE_64) {
            if (i + 1 >= count) {
                __MarkMissingUpper(bus, device, i, offset, attributes, &bars[i]);
                break;
            }
            memorySpace = PciAddressMemory64;
            space64 = space32 & PCI_BAR_MEMORY_ADDRESS_MASK;
            size64  = size32 & PCI_BAR_MEMORY_ADDRESS_MASK;
            mask64  = PCI_BAR_MEMORY64_ADDRESS_MASK;
            
            // The next BAR register stores the upper address bits.
            i++;
            offset = PCI_BAR_OFFSET(i);
            size64 = __ProbeBarUpper(bus, device, offset, attributes, &space64);
            size64 = __PciValidateBarSize(space64, size64, mask64);
        } else {
            memorySpace = PciAddressMemory32;
            size64 = __DecodeMemory32Bar(space32, size32, &space64);
        }
        
        PciDescribeBar(
            bus,
            memorySpace ? memorySpace : PciAddressIo,
            attributes,
            space64,
            size64,
            &bars[barIndex]
        );
        TRACE("PciProbeBars BAR%u space=%u bus=0x%llx cpu=0x%llx size=0x%llx state=%u",
            (unsigned)barIndex, bars[barIndex].Space, (unsigned long long)space64,
            (unsigned long long)bars[barIndex].CpuAddress, (unsigned long long)size64,
            bars[barIndex].State);
    }

    if (!isHostBridge) {
        PciWrite16(bus, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
    }
    PciCriticalSectionLeave();
}
