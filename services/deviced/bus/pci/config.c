/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Access to PCI configuration space, declared in config.h. PciRead8, PciRead16
 * and PciRead32 and their write counterparts go through the operations of the
 * host. PciDeviceRead and PciDeviceWrite address one function. PciReadVendorId
 * and the readers after it return single header fields for the bus scan.
 * PciFindCapability walks the standard capability list, and
 * PciFindExtendedCapability walks the PCI Express extended capability list.
 * PciReadExpressPortType reads the PCI Express port type of a bridge.
 */

#include <bus/pci/config.h>
#include <bus/pci/host-private.h>
#include <bus/pci/device.h>
#include <ddk/utils.h>
#include <stddef.h>

static int
__ValidAccess(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    size_t limit = host->IsExtended ? PCI_EXPRESS_CONFIG_SPACE_SIZE : PCI_CONFIG_SPACE_SIZE;

    // Keep invalid locations, out-of-range registers, and misaligned accesses
    // from reaching a host method or crossing its mapped configuration space.
    if (bus < (unsigned int)host->Identification.BusStart ||
        bus > (unsigned int)host->Identification.BusEnd) {
        return 0;
    }
    if (slot >= PCI_DEVICES_PER_BUS || function >= PCI_FUNCTIONS_PER_DEVICE) {
        return 0;
    }
    if (reg >= limit || width > limit - reg) {
        return 0;
    }

    // Callers supply a width of 1, 2, or 4 bytes for this alignment check.
    return (reg & (width - 1)) == 0;
}

static size_t
__PciRead(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ size_t       Width)
{
    if (!__ValidAccess(Io, Bus, Device, Function, Register, Width)) {
        WARNING("__PciRead invalid %u:%u:%u.%u register 0x%llx width %llu",
            Io->Identification.Segment, Bus, Device, Function,
            (unsigned long long)Register, (unsigned long long)Width);
        return (size_t)-1;
    }

    return Io->Operations->Read(Io, Bus, Device, Function, Register, Width);
}

static void
__PciWrite(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ size_t       Value,
    _In_ size_t       Width)
{
    if (!__ValidAccess(Io, Bus, Device, Function, Register, Width)) {
        WARNING("__PciWrite invalid %u:%u:%u.%u register 0x%llx width %llu",
            Io->Identification.Segment, Bus, Device, Function,
            (unsigned long long)Register, (unsigned long long)Width);
        return;
    }

    Io->Operations->Write(Io, Bus, Device, Function, Register, Value, Width);
}

uint32_t
PciRead32(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register)
{
    return (uint32_t)__PciRead(Io, Bus, Device, Function, Register, 4);
}

uint16_t
PciRead16(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register)
{
    return (uint16_t)__PciRead(Io, Bus, Device, Function, Register, 2);
}

uint8_t
PciRead8(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register)
{
    return (uint8_t)__PciRead(Io, Bus, Device, Function, Register, 1);
}

void
PciWrite32(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ uint32_t     Value)
{
    __PciWrite(Io, Bus, Device, Function, Register, Value, 4);
}

void
PciWrite16(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ uint16_t     Value)
{
    __PciWrite(Io, Bus, Device, Function, Register, Value, 2);
}

void
PciWrite8(
    _In_ PciHost_t*   Io,
    _In_ unsigned int Bus,
    _In_ unsigned int Device,
    _In_ unsigned int Function,
    _In_ size_t       Register,
    _In_ uint8_t      Value)
{
    __PciWrite(Io, Bus, Device, Function, Register, Value, 1);
}

/**
 * Which way one access of PciConfigRead or PciConfigWrite goes.
 */
enum __PciConfigDirection {
    __PciConfigDirectionRead,
    __PciConfigDirectionWrite
};

/**
 * @brief Does one access through the registered host that covers the bus.
 *
 * The caller has no host. The AML thread is one such caller, and it runs
 * next to the PCI code, which can destroy a host (PciHostDestroy, for
 * example while startup is retried). The lookup and the access therefore
 * both run inside the PCI critical section. PciHostDestroy tears a host down
 * and takes it off the list inside the same critical section, so the host
 * stays valid until the access is done. This does not depend on deviced
 * running one execution unit.
 *
 * Holding the critical section here can't deadlock:
 *   - Nothing holds it while it waits for the AML thread. PciAcpiQuery is
 *     only called by the bus scan, discovery and PciHostLoadAcpiRoot, which
 *     run outside of it.
 *   - The ECAM accessor is one load or store and never waits.
 *   - The legacy accessor takes the lock of its port pair, which is never
 *     held while the critical section is taken.
 *
 * @return OS_EOK. OS_ENOENT when no registered host covers the bus.
 *         OS_EINVALPARAMS for a slot, function, width or alignment PCI does
 *         not have. OS_ENOTSUPPORTED for a register the host can't reach,
 *         such as one above 255 on a host without extended configuration
 *         space.
 */
static oserr_t
__PciConfigAccess(
    _In_    unsigned int              segment,
    _In_    unsigned int              bus,
    _In_    unsigned int              slot,
    _In_    unsigned int              function,
    _In_    size_t                    reg,
    _In_    size_t                    width,
    _InOut_ size_t*                   value,
    _In_    enum __PciConfigDirection direction)
{
    PciHost_t* host;
    size_t     limit;

    if (slot >= PCI_DEVICES_PER_BUS || function >= PCI_FUNCTIONS_PER_DEVICE ||
        (width != 1 && width != 2 && width != 4) || (reg & (width - 1)) != 0) {
        return OS_EINVALPARAMS;
    }

    PciCriticalSectionEnter();
    host = PciFindHost(segment, bus);
    if (host == NULL) {
        PciCriticalSectionLeave();
        return OS_ENOENT;
    }

    // Refuse what the host can't reach instead of cutting the register off,
    // which would read or write another register.
    limit = host->IsExtended ? PCI_EXPRESS_CONFIG_SPACE_SIZE : PCI_CONFIG_SPACE_SIZE;
    if (reg >= limit || width > limit - reg) {
        PciCriticalSectionLeave();
        return OS_ENOTSUPPORTED;
    }

    if (direction == __PciConfigDirectionWrite) {
        host->Operations->Write(host, bus, slot, function, reg, *value, width);
    } else {
        *value = host->Operations->Read(host, bus, slot, function, reg, width);
    }
    PciCriticalSectionLeave();
    return OS_EOK;
}

oserr_t
PciConfigRead(
    _In_  unsigned int segment,
    _In_  unsigned int bus,
    _In_  unsigned int slot,
    _In_  unsigned int function,
    _In_  size_t       reg,
    _In_  size_t       width,
    _Out_ size_t*      valueOut)
{
    size_t  value = 0;
    oserr_t status;

    status = __PciConfigAccess(segment, bus, slot, function, reg, width, &value, __PciConfigDirectionRead);
    if (status == OS_EOK) {
        *valueOut = value;
    }
    return status;
}

oserr_t
PciConfigWrite(
    _In_ unsigned int segment,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width,
    _In_ size_t       value)
{
    return __PciConfigAccess(segment, bus, slot, function, reg, width, &value, __PciConfigDirectionWrite);
}

uint32_t
PciDeviceRead(
    _In_ PciDevice_t* Device,
    _In_ size_t       Register,
    _In_ size_t       Length)
{
    if (Length == 1) {
        return (uint32_t)PciRead8(
            Device->Host,
            Device->Bus,
            Device->Slot,
            Device->Function,
            Register
        );
    } else if (Length == 2) {
        return (uint32_t)PciRead16(
            Device->Host,
            Device->Bus,
            Device->Slot,
            Device->Function,
            Register
        );
    } else {
        return PciRead32(Device->Host, Device->Bus, Device->Slot, Device->Function, Register);
    }
}

void
PciDeviceWrite(
    _In_ PciDevice_t* Device,
    _In_ size_t       Register,
    _In_ uint32_t     Value,
    _In_ size_t       Length)
{
    if (Length == 1) {
        PciWrite8(
            Device->Host,
            Device->Bus,
            Device->Slot,
            Device->Function,
            Register,
            (uint8_t)(Value & 0xFF)
        );
    } else if (Length == 2) {
        PciWrite16(
            Device->Host,
            Device->Bus,
            Device->Slot,
            Device->Function,
            Register,
            (uint16_t)(Value & 0xFFFF)
        );
    } else {
        PciWrite32(
            Device->Host,
            Device->Bus,
            Device->Slot,
            Device->Function,
            Register,
            Value
        );
    }
}

uint16_t
PciReadVendorId(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int device,
    _In_ unsigned int function)
{
    return PciRead16(host, bus, device, function, PCI_VENDOR_ID_OFFSET);
}

void
PciReadFunction(
    _InOut_ PciNativeHeader_t* pciHeader,
    _In_    PciHost_t*         host,
    _In_    unsigned int       bus,
    _In_    unsigned int       device,
    _In_    unsigned int       function)
{
    uint16_t vendor;

    vendor = PciReadVendorId(host, bus, device, function);
    if (!vendor || vendor == PCI_VENDOR_ID_NONE) {
        // Leave the caller's header unchanged when the function is absent.
        return;
    }

    // Read the first 64 bytes of configuration space, four dwords per iteration.
    for (size_t i = 0; i < PCI_STANDARD_HEADER_SIZE; i += 16) {
        *(uint32_t*)((size_t)pciHeader + i) = PciRead32(host, bus, device, function, i);
        *(uint32_t*)((size_t)pciHeader + i + 4) = PciRead32(host, bus, device, function, i + 4);
        *(uint32_t*)((size_t)pciHeader + i + 8) = PciRead32(host, bus, device, function, i + 8);
        *(uint32_t*)((size_t)pciHeader + i + 12) = PciRead32(host, bus, device, function, i + 12);
    }
}

uint8_t
PciReadSecondaryBusNumber(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int device,
    _In_ unsigned int function)
{
    uint16_t vendor;
    uint32_t offset;

    vendor = PciReadVendorId(host, bus, device, function);
    if (!vendor || vendor == PCI_VENDOR_ID_NONE) {
        return 0xFF;
    }

    // The caller must select a bridge function for this register layout.
    offset = PciRead32(host, bus, device, function, PCI_BRIDGE_BUS_NUMBERS_OFFSET);
    return (uint8_t)((offset >> PCI_BRIDGE_SECONDARY_BUS_SHIFT) & 0xFF);
}

uint8_t
PciReadHeaderType(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int device,
    _In_ unsigned int function)
{
    uint16_t vendor;
    uint32_t offset;

    vendor = PciReadVendorId(host, bus, device, function);
    if (!vendor || vendor == PCI_VENDOR_ID_NONE) {
        return 0xFF;
    }

    offset = PciRead32(host, bus, device, function, PCI_CACHE_LINE_SIZE_OFFSET);
    return (uint8_t)((offset >> PCI_HEADER_TYPE_DWORD_SHIFT) & 0xFF);
}

uint8_t
PciFindCapability(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int device,
    _In_ unsigned int function,
    _In_ uint8_t      id)
{
    unsigned int i;
    uint16_t     status;
    uint8_t      headerType;
    uint8_t      capabilityId;
    uint8_t      offset;

    status = PciRead16(host, bus, device, function, PCI_STATUS_OFFSET);
    if (status == 0xFFFF || !(status & PCI_STATUS_CAPABILITIES_LIST)) {
        return 0;
    }

    // Type 0 and type 1 headers keep the list pointer at 0x34. Type 2 (CardBus)
    // uses 0x34 for an I/O limit register instead.
    headerType = PciReadHeaderType(host, bus, device, function) & PCI_HEADER_TYPE_MASK;
    if (headerType != PCI_HEADER_TYPE_NORMAL && headerType != PCI_HEADER_TYPE_BRIDGE) {
        return 0;
    }

    // The low two bits of every capability pointer are reserved and masked off.
    offset = PciRead8(
        host,
        bus,
        device,
        function,
        PCI_CAPABILITY_POINTER_OFFSET
    );
    for (i = 0; i < PCI_CAPABILITY_LIST_MAX_ENTRIES; i++) {
        offset &= (uint8_t)~PCI_CAPABILITY_LIST_ALIGNMENT_MASK;
        if (offset < PCI_CAPABILITY_LIST_MIN_OFFSET) {
            return 0;
        }

        capabilityId = PciRead8(
            host,
            bus,
            device,
            function,
            offset + PCI_CAPABILITY_ID_OFFSET
        );
        if (capabilityId == 0xFF) {
            return 0;
        } else if (capabilityId == id) {
            return offset;
        }

        offset = PciRead8(
            host,
            bus,
            device,
            function,
            offset + PCI_CAPABILITY_NEXT_OFFSET
        );
    }
    return 0;
}

uint16_t
PciFindExtendedCapability(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int device,
    _In_ unsigned int function,
    _In_ uint16_t     id)
{
    unsigned int i;
    uint32_t     header;
    uint16_t     offset;

    // Hosts without extended configuration space only give access to the
    // first 256 bytes, so the list cannot be read there.
    if (!host->IsExtended) {
        return 0;
    }

    // The list always starts at 0x100. A function without extended
    // capabilities reads 0 there, and a function that does not answer reads
    // all ones.
    offset = PCI_EXTENDED_CAPABILITY_START;
    for (i = 0; i < PCI_EXTENDED_CAPABILITY_LIST_MAX_ENTRIES; i++) {
        header = PciRead32(host, bus, device, function, offset);
        if (header == 0 || header == 0xFFFFFFFF) {
            return 0;
        }

        if ((header & PCI_EXTENDED_CAPABILITY_ID_MASK) == id) {
            return offset;
        }

        // The next pointer is 12 bits with the low two bits masked off, so it
        // is always aligned and a 4-byte header at it always fits below 4096.
        // A pointer of 0 ends the list. Any other pointer below 0x100 leads
        // back into the standard configuration space and means the list is
        // broken.
        offset = (uint16_t)((header >> PCI_EXTENDED_CAPABILITY_NEXT_SHIFT) & PCI_EXTENDED_CAPABILITY_NEXT_MASK);
        if (offset < PCI_EXTENDED_CAPABILITY_START) {
            return 0;
        }
    }
    return 0;
}

int
PciReadExpressPortType(
    _In_  PciDevice_t* bridge,
    _Out_ uint8_t*     offsetOut,
    _Out_ uint16_t*    capabilitiesOut)
{
    uint16_t capabilities;
    uint8_t  offset;

    *offsetOut = 0;
    *capabilitiesOut = 0;

    if (bridge->Header == NULL || !bridge->IsBridge) {
        return -1;
    }

    offset = PciFindCapability(
        bridge->Host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        PCI_CAPABILITY_ID_EXPRESS
    );
    if (offset == 0 || offset > PCI_CONFIG_SPACE_SIZE - PCI_EXPRESS_CAPABILITIES_END) {
        return -1;
    }

    capabilities = PciRead16(
        bridge->Host,
        bridge->Bus,
        bridge->Slot,
        bridge->Function,
        offset + PCI_EXPRESS_CAPABILITIES_OFFSET
    );
    if (capabilities == 0xFFFF) {
        return -1;
    }

    *offsetOut = offset;
    *capabilitiesOut = capabilities;
    return (capabilities >> PCI_EXPRESS_TYPE_SHIFT) & PCI_EXPRESS_TYPE_MASK;
}
