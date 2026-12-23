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
 * Assigns addresses to the BARs (base address registers) that firmware left
 * without one or placed outside the host windows, from the address windows of
 * the host (PciAssignHostBars). It runs after the host has been scanned and
 * before anything on it is published. Declared in bars.h.
 *
 * Bus address 0 is a valid place for a BAR. A BAR also reads 0 after reset, so
 * only the BAR state (enum PciBarState) tells whether it was assigned.
 *
 * A BAR that gets no address is given up on (__GiveUpBar): its function loses
 * the decoding of that kind, and everything else goes on.
 */

#include <bus/pci/bars.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#include <ddk/utils.h>

struct __PciAddressRange {
    uint64_t Base;
    uint64_t Limit;
};

// A range whose base lies above its limit holds no addresses.
#define PCI_ADDRESS_RANGE_EMPTY ((struct __PciAddressRange){ .Base = 1, .Limit = 0 })

// What the search for used ranges found for one candidate address range.
// Limit is the highest last address of the ranges that overlap the candidate,
// and is only valid when Found is set. The candidate can start at bus address
// 0, so Limit can't use "one below the candidate" to mean "nothing found".
struct __PciOverlap {
    int      Found;
    uint64_t Limit;
};

// The three forwarding windows of a PCI-to-PCI bridge.
enum __PciBridgeWindow {
    __PciBridgeWindowIo = 0,
    __PciBridgeWindowMemory = 1,
    __PciBridgeWindowPrefetchable = 2,
    __PciBridgeWindowCount
};

static struct __PciAddressRange
__BridgeRange(
    _In_ PciDevice_t*           bridge,
    _In_ enum __PciBridgeWindow kind)
{
    struct __PciAddressRange range;
    PciHost_t*               host = bridge->Host;
    uint32_t                 value;

    if (kind == __PciBridgeWindowIo) {
        value = PciRead16(host, bridge->Bus, bridge->Slot, bridge->Function, PCI_BRIDGE_IO_BASE_OFFSET);
        
        range.Base = (value & PCI_BRIDGE_IO_BASE_MASK) << PCI_BRIDGE_IO_BASE_SHIFT;
        range.Limit = (value & PCI_BRIDGE_IO_LIMIT_MASK) | PCI_BRIDGE_IO_LIMIT_LOW_BITS;
        
        if ((value & PCI_BRIDGE_IO_TYPE_MASK) == PCI_BRIDGE_IO_TYPE_32BIT) {
            value = PciRead32(host, bridge->Bus, bridge->Slot, bridge->Function, PCI_BRIDGE_IO_UPPER_OFFSET);
            range.Base |= (uint64_t)(value & PCI_BRIDGE_IO_UPPER_BASE_MASK) << PCI_BRIDGE_IO_UPPER_SHIFT;
            range.Limit |= value & PCI_BRIDGE_IO_UPPER_LIMIT_MASK;
        } else if (value & PCI_BRIDGE_IO_TYPE_MASK) {
            range = PCI_ADDRESS_RANGE_EMPTY;
        }
    } else {
        value = PciRead32(
            host,
            bridge->Bus,
            bridge->Slot,
            bridge->Function,
            kind == __PciBridgeWindowMemory ? PCI_BRIDGE_MEMORY_BASE_OFFSET : PCI_BRIDGE_PREFETCH_BASE_OFFSET
        );
        
        range.Base = (uint64_t)(value & PCI_BRIDGE_MEMORY_BASE_MASK) << PCI_BRIDGE_MEMORY_ADDRESS_SHIFT;
        range.Limit = (value & PCI_BRIDGE_MEMORY_LIMIT_MASK) | PCI_BRIDGE_MEMORY_LIMIT_LOW_BITS;
        
        if (kind == __PciBridgeWindowPrefetchable &&
            (value & PCI_BRIDGE_MEMORY_TYPE_MASK) == PCI_BRIDGE_PREFETCH_TYPE_64BIT) {
            range.Base |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,
                bridge->Function, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET) << 32;
            range.Limit |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,
                bridge->Function, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET) << 32;
        } else if (value & PCI_BRIDGE_MEMORY_TYPE_MASK) {
            range = PCI_ADDRESS_RANGE_EMPTY;
        }
    }
    return range;
}

static int
__OnDevicePath(
    _In_ PciDevice_t* device,
    _In_ PciDevice_t* bridge)
{
    while (device != NULL) {
        if (device == bridge) {
            return 1;
        }
        device = device->Parent;
    }
    return 0;
}

// Tells whether a BAR needs an address from the host windows. A BAR reads 0
// after reset (PciBarUnassigned), or holds a value outside the host windows
// (PciBarOutsideWindow, such as RP1's 0xffffc000, 0xffc00000 and 0xffff0000
// masks against the 0xfffffffc window on BCM2712).
static int
__BarNeedsAddress(
    _In_ const struct PciBar* bar)
{
    return bar->Size != 0 &&
        (bar->State == PciBarUnassigned || bar->State == PciBarOutsideWindow);
}

// Tells whether a BAR decodes a bus range that a new BAR must stay out of.
// Absent BARs and BARs waiting for an address hold no range. Nor does an
// unplaced BAR, as its decoding is off. Every other state has an address, even
// when the BAR can't be used.
int
PciBarNeedsAddress(
    _In_ const struct PciBar* bar)
{
    return __BarNeedsAddress(bar);
}

int
PciFunctionHasUnplacedBar(
    _In_ const struct PciBar bars[PCI_BAR_COUNT],
    _In_ int                 io)
{
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        if (bars[i].State == PciBarUnplaced && (bars[i].Space == PciAddressIo) == (io != 0)) {
            return 1;
        }
    }
    return 0;
}

static int
__BarHoldsRange(
    _In_ const struct PciBar* bar)
{
    return bar->Size != 0 && bar->State != PciBarAbsent && bar->State != PciBarUnplaced &&
        !__BarNeedsAddress(bar);
}

// Records the used range base..limit in overlap if it overlaps the candidate
// range of size bytes at address.
static void
__AddOverlap(
    _In_    uint64_t             base,
    _In_    uint64_t             limit,
    _In_    uint64_t             address,
    _In_    uint64_t             size,
    _InOut_ struct __PciOverlap* overlap)
{
    if (base > limit || address > limit || base > address + size - 1) {
        return;
    }
    if (!overlap->Found || limit > overlap->Limit) {
        overlap->Found = 1;
        overlap->Limit = limit;
    }
}

static void
__FindOverlap(
    _In_    PciDevice_t*         root,
    _In_    PciDevice_t*         target,
    _In_    int                  io,
    _In_    uint64_t             address,
    _In_    uint64_t             size,
    _InOut_ struct __PciOverlap* overlap)
{

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        const struct PciBar* bar = &root->Resources.Bars[i];
        if (!__BarHoldsRange(bar) || (bar->Space == PciAddressIo) != io) {
            continue;
        }

        // Even an unusable assigned BAR must not be overlapped by a new range.
        __AddOverlap(
            bar->BusAddress,
            bar->Size - 1 > UINT64_MAX - bar->BusAddress ? UINT64_MAX : bar->BusAddress + bar->Size - 1,
            address,
            size,
            overlap
        );
    }

    // A sibling bridge decodes its entire window, including unused space.
    if (root->IsBridge && root->Parent != NULL && !__OnDevicePath(target, root)) {
        struct __PciAddressRange range;

        for (unsigned int i = io ? __PciBridgeWindowIo : __PciBridgeWindowMemory;
             i <= (io ? __PciBridgeWindowIo : __PciBridgeWindowPrefetchable); i++) {
            range = __BridgeRange(root, i);
            __AddOverlap(range.Base, range.Limit, address, size, overlap);
        }
    }

    foreach (element, &root->Children) {
        __FindOverlap(element->value, target, io, address, size, overlap);
    }
}

static oserr_t
__FindBarAddress(
    _In_  PciDevice_t*   device,
    _In_  struct PciBar* bar,
    _Out_ uint64_t*      addressOut)
{
    const struct PciHostResources* resources = &device->Host->Resources;
    const struct PciAddressWindow* window;
    struct __PciAddressRange       range;
    struct __PciAddressRange       bridgeRange;
    struct __PciOverlap            overlap;
    PciDevice_t*                   parent;
    uint64_t                       address;
    unsigned int                   i;
    enum __PciBridgeWindow         kind;
    int                            io = bar->Space == PciAddressIo;
    int                            prefetch = !io && (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE);

    if (bar->Size == 0 || (bar->Size & (bar->Size - 1))) {
        ERROR("PCI %u:%u:%u.%u BAR size 0x%llx is not a power of two",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            (unsigned long long)bar->Size);
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < resources->Count; i++) {
        window = &resources->Windows[i];
        
        if ((window->Space == PciAddressIo) != io || window->Length == 0) {
            continue;
        }

        if (window->Space < PciAddressIo || window->Space > PciAddressMemory64 ||
            window->Length - 1 > UINT64_MAX - window->BusBase) {
            continue;
        }

        // A non-prefetchable BAR cannot use a prefetchable forwarding window.
        if (!prefetch && (window->Attributes & PCI_WINDOW_PREFETCHABLE)) {
            continue;
        }

        kind = io ? __PciBridgeWindowIo :
            ((window->Attributes & PCI_WINDOW_PREFETCHABLE) ? __PciBridgeWindowPrefetchable : __PciBridgeWindowMemory);
        range.Base = window->BusBase;
        range.Limit = window->BusBase + window->Length - 1;
        
        if (bar->Space != PciAddressMemory64 && range.Limit > UINT32_MAX) {
            range.Limit = UINT32_MAX;
        }

        // The obsolete below-1-MiB memory BAR has a narrower address limit.
        if (!io && (bar->Attributes & PCI_BAR_MEMORY_TYPE_MASK) == PCI_BAR_MEMORY_TYPE_BELOW_1MB &&
            range.Limit > PCI_BAR_BELOW_1MB_LIMIT) {
            range.Limit = PCI_BAR_BELOW_1MB_LIMIT;
        }

        for (parent = device->Parent; parent != NULL && parent->Parent != NULL; parent = parent->Parent) {
            if (!(PciRead16(parent->Host, parent->Bus, parent->Slot, parent->Function, PCI_COMMAND_OFFSET) &
                    (io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO))) {
                range = PCI_ADDRESS_RANGE_EMPTY;
                break;
            }
            bridgeRange = __BridgeRange(parent, kind);
            if (bridgeRange.Base > range.Base) {
                range.Base = bridgeRange.Base;
            }
            if (bridgeRange.Limit < range.Limit) {
                range.Limit = bridgeRange.Limit;
            }
        }

        // Start at the bottom of the window, which can be bus address 0.
        // __BarHoldsRange decides from the BAR state which BARs are in the way.
        address = range.Base;
        while (address <= range.Limit && bar->Size - 1 <= UINT64_MAX - address) {
            address = (address + bar->Size - 1) & ~(bar->Size - 1);

            if (address > range.Limit || bar->Size - 1 > range.Limit - address) {
                break;
            }

            overlap = (struct __PciOverlap){ 0 };
            __FindOverlap(device->Host->RootDevice, device, io, address, bar->Size, &overlap);
            if (!overlap.Found) {
                *addressOut = address;
                return OS_EOK;
            }
            if (overlap.Limit == UINT64_MAX) {
                break;
            }

            // Try again right after the highest range in the way.
            address = overlap.Limit + 1;
        }
    }

    // The caller reports it.
    return OS_EOOM;
}

// Marks the host configuration as unknown after a BAR or command register
// could not be put back. The host stays blocked until it is torn down, so
// say why at the place where it happens.
static void
__SetConfigurationUnknown(
    _In_ PciDevice_t* device,
    _In_ unsigned int index,
    _In_ const char*  reason)
{
    ERROR("PCI %u:%u:%u.%u BAR%u: %s, the host configuration is unknown and the host is blocked until teardown",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, index, reason);
    __PciHostSetState(device->Host, PciHostConfigurationUnknown, OS_ENOTSUPPORTED);
}

static oserr_t
__ProgramBar(
    _In_ PciDevice_t* device,
    _In_ unsigned int index,
    _In_ uint64_t address)
{
    PciHost_t*     host = device->Host;
    struct PciBar* bar = &device->Resources.Bars[index];
    struct PciBar  assigned;
    uint32_t       low;
    uint32_t       high = 0;
    uint32_t       value;
    uint32_t       readback;
    uint32_t       readbackHigh = 0;
    uint16_t       commandReadback;
    uint32_t       mask = bar->Space == PciAddressIo ? PCI_BAR_IO_ADDRESS_MASK : PCI_BAR_MEMORY_ADDRESS_MASK;
    uint16_t       command;
    uint16_t       disabled;
    size_t         reg = PCI_BAR_OFFSET(index);
    int            matched;

    if (bar->Space == PciAddressMemory64 && index == PCI_BAR_COUNT - 1U) {
        ERROR("PCI %u:%u:%u.%u BAR%u is a 64-bit BAR in the last register",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, index);
        return OS_EINVALPARAMS;
    }
    
    PciDescribeAssignedBar(host, bar->Space, bar->Attributes, address, bar->Size, &assigned);
    if (assigned.State != PciBarAssigned) {
        ERROR("PCI %u:%u:%u.%u BAR%u address 0x%llx cannot be used (state %u)",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
            (unsigned long long)address, assigned.State);
        return OS_ENOTSUPPORTED;
    }
    
    command = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    disabled = command & ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER);
    PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, disabled);
    commandReadback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (commandReadback != disabled) {
        ERROR("PCI %u:%u:%u.%u command reads back 0x%x after writing 0x%x",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, commandReadback, disabled);
        __SetConfigurationUnknown(device, index, "decoding could not be turned off");
        return OS_EUNKNOWN;
    }
    
    low = PciRead32(host, device->Bus, device->Slot, device->Function, reg);
    if (bar->Space == PciAddressMemory64) {
        high = PciRead32(host, device->Bus, device->Slot, device->Function, reg + PCI_BAR_REGISTER_SIZE);
        PciWrite32(host, device->Bus, device->Slot, device->Function, reg + PCI_BAR_REGISTER_SIZE, address >> 32);
    }

    // Read the upper half back only when the lower half matched.
    value = ((uint32_t)address & mask) | bar->Attributes;
    PciWrite32(host, device->Bus, device->Slot, device->Function, reg, value);
    readback = PciRead32(host, device->Bus, device->Slot, device->Function, reg);
    matched = readback == value;
    
    if (bar->Space == PciAddressMemory64 && matched) {
        readbackHigh = PciRead32(host, device->Bus, device->Slot, device->Function, reg + PCI_BAR_REGISTER_SIZE);
        matched = readbackHigh == (uint32_t)(address >> 32);
    }

    if (!matched) {
        ERROR("PCI %u:%u:%u.%u BAR%u reads back 0x%x:0x%x after writing 0x%x:0x%x",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
            readbackHigh, readback, (uint32_t)(address >> 32), value);

        PciWrite32(host, device->Bus, device->Slot, device->Function, reg, low);
        if (bar->Space == PciAddressMemory64) {
            PciWrite32(host, device->Bus, device->Slot, device->Function, reg + PCI_BAR_REGISTER_SIZE, high);
        }

        // Restore decoding only if both original BAR halves were restored.
        // Read the upper half only when the lower half was restored.
        readback = PciRead32(host, device->Bus, device->Slot, device->Function, reg);
        if (readback != low) {
            __SetConfigurationUnknown(device, index, "the original BAR value could not be restored");
            return OS_EUNKNOWN;
        }

        if (bar->Space == PciAddressMemory64) {
            readbackHigh = PciRead32(host, device->Bus, device->Slot, device->Function, reg + PCI_BAR_REGISTER_SIZE);
            if (readbackHigh != high) {
                __SetConfigurationUnknown(device, index, "the original upper BAR value could not be restored");
                return OS_EUNKNOWN;
            }
        }

        PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
        commandReadback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
        if (commandReadback != command) {
            __SetConfigurationUnknown(device, index, "the command register could not be restored");
        }
        return OS_EUNKNOWN;
    }

    // Keep the verified address reserved even if restoring the command fails.
    *bar = assigned;
   
    PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
    commandReadback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (commandReadback != command) {
        PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, disabled);
        __SetConfigurationUnknown(device, index, "the command register could not be restored after assignment");
        return OS_EUNKNOWN;
    }

    WARNING("PCI %u:%u:%u.%u BAR%u assigned: bus=0x%llx cpu=0x%llx size=0x%llx",
        host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
        (unsigned long long)bar->BusAddress, (unsigned long long)bar->CpuAddress,
        (unsigned long long)bar->Size);
    return OS_EOK;
}

static void
__ReportPlacementTree(
    _In_ PciDevice_t* device,
    _In_ PciDevice_t* target)
{
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        const struct PciBar* bar = &device->Resources.Bars[i];
        if (!__BarHoldsRange(bar)) {
            continue;
        }

        DEBUG("PCI placement occupied %u:%u.%u BAR%u: space=%u state=%u bus=0x%llx size=0x%llx",
            device->Bus, device->Slot, device->Function, i, bar->Space, bar->State,
            (unsigned long long)bar->BusAddress, (unsigned long long)bar->Size);
    }

    if (device->IsBridge && device->Parent != NULL) {
        uint16_t command = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
        uint32_t memory = PciRead32(
            device->Host,
            device->Bus,
            device->Slot,
            device->Function,
            PCI_BRIDGE_MEMORY_BASE_OFFSET
        );
        uint32_t prefetch = PciRead32(
            device->Host,
            device->Bus,
            device->Slot,
            device->Function,
            PCI_BRIDGE_PREFETCH_BASE_OFFSET
        );
        DEBUG("PCI placement bridge %u:%u.%u: on-path=%u command=0x%04x memory=0x%08x prefetch=0x%08x",
            device->Bus, device->Slot, device->Function, __OnDevicePath(target, device),
            command, memory, prefetch);
        
        for (unsigned int i = 0; i < __PciBridgeWindowCount; i++) {
            struct __PciAddressRange range = __BridgeRange(device, i);
            DEBUG("PCI placement bridge window: kind=%u bus=0x%llx-0x%llx",
                i, (unsigned long long)range.Base, (unsigned long long)range.Limit);
        }
    }
    
    foreach (element, &device->Children) {
        __ReportPlacementTree(element->value, target);
    }
}

static void
__ReportBarPlacement(
    _In_ PciDevice_t* device,
    _In_ unsigned int index)
{
    const struct PciHostResources* resources = &device->Host->Resources;
    const struct PciBar*           bar = &device->Resources.Bars[index];
    const struct PciAddressWindow* window;

    // These lines are for debugging a BAR that found no address. No configuration
    // is changed.
    DEBUG("PCI placement %u:%u:%u.%u BAR%u: space=%u attributes=0x%x size=0x%llx host-windows=%zu",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
        index, bar->Space, bar->Attributes, (unsigned long long)bar->Size, resources->Count);
    for (unsigned int i = 0; i < resources->Count; i++) {
        window = &resources->Windows[i];
        DEBUG("PCI placement host window %u: space=%u attributes=0x%x bus=0x%llx cpu=0x%llx size=0x%llx",
            i, window->Space, window->Attributes, (unsigned long long)window->BusBase,
            (unsigned long long)window->PhysicalBase, (unsigned long long)window->Length);
    }
    __ReportPlacementTree(device->Host->RootDevice, device);
}

// Gives up on a BAR that got no address. One command register bit turns on the
// decoding of every BAR of a kind, so the bit goes off first: the BAR would
// otherwise answer at whatever address it holds. Nothing turns the bit on
// again while the BAR is unplaced (__PciSetBusControl in device.c). Returns
// OS_EUNKNOWN when the bit cannot be turned off, which stops the host.
static oserr_t
__GiveUpBar(
    _In_ PciDevice_t* device,
    _In_ unsigned int index,
    _In_ oserr_t      reason)
{
    PciHost_t*     host = device->Host;
    struct PciBar* bar = &device->Resources.Bars[index];
    int            io = bar->Space == PciAddressIo;
    uint16_t       decoding = io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;
    uint16_t       command;
    uint16_t       readback;

    command = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (command & decoding) {
        command &= ~decoding;
        PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
        readback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
        if (readback != command) {
            __SetConfigurationUnknown(device, index, "it has no address and its decoding could not be turned off");
            return OS_EUNKNOWN;
        }
    }

    bar->State = PciBarUnplaced;
    ERROR("PCI %u:%u:%u.%u BAR%u has no address, %s decoding of the function stays off (size 0x%llx, %u)",
        host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
        io ? "I/O" : "memory", (unsigned long long)bar->Size, reason);
    return OS_EOK;
}

// Returns the number of the largest BAR of device that still needs a usable
// address, or PCI_BAR_COUNT when every BAR has one. For equal sizes the lowest
// number wins.
static unsigned int
__LargestUnassignedBar(
    _In_ PciDevice_t* device)
{
    unsigned int largest = PCI_BAR_COUNT;

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        if (!__BarNeedsAddress(&device->Resources.Bars[i])) {
            continue;
        }
        if (largest == PCI_BAR_COUNT || device->Resources.Bars[i].Size > device->Resources.Bars[largest].Size) {
            largest = i;
        }
    }
    return largest;
}

static oserr_t
__AssignDeviceBars(
    _In_ PciDevice_t* device)
{
    oserr_t      status;
    unsigned int i;
    int          changed = 0;

    // Place the largest BAR first. Each window fills from its lowest address,
    // so the largest BAR gets the lowest free address, and the smaller BARs
    // follow it with little space lost to alignment. This is the layout the
    // RP1 node in the BCM2712 trees expects (BAR1 at 0, BAR2 at 0x400000).
    // A BAR leaves this loop assigned or unplaced, so the next pass picks the
    // next one.
    for (i = __LargestUnassignedBar(device); i != PCI_BAR_COUNT; i = __LargestUnassignedBar(device)) {
        uint64_t address;

        status = __FindBarAddress(device, &device->Resources.Bars[i], &address);
        if (status != OS_EOK) {
            __ReportBarPlacement(device, i);
        } else {
            // This logs why a write failed. The BAR and the command register
            // hold their old values then, unless the host state says otherwise.
            status = __ProgramBar(device, i, address);
            if (device->Host->Status.State == PciHostConfigurationUnknown) {
                return OS_EUNKNOWN;
            }
        }

        if (status != OS_EOK) {
            status = __GiveUpBar(device, i, status);
            if (status != OS_EOK) {
                return status;
            }
        }
        changed = 1;
    }

    if (changed && device->Handler != NULL && device->Attachment == NULL) {
        // An early attachment may have failed before the BARs got usable addresses.
        device->AttachmentStatus = OS_EBUSY;
    }

    foreach (element, &device->Children) {
        status = __AssignDeviceBars(element->value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
PciAssignHostBars(
    _In_ PciDevice_t* root)
{
    const struct PciHostResources* resources = &root->Host->Resources;

    // ACPI windows validate firmware assignments but never authorize moving
    // or assigning BARs. Device-tree hosts explicitly enable that policy.
    if (resources->Policy != PciHostWindowsAssignable) {
        return OS_EOK;
    }

    // Configuration space may not match the inventory after a failed rollback.
    if (root->Host->Status.State == PciHostConfigurationUnknown) {
        return root->Host->Status.Error;
    }
    return __AssignDeviceBars(root);
}
