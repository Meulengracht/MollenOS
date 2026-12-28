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
 *
 * The writes for one BAR run in the PCI critical section, as AML on its own
 * thread may access the same function (config.c). The search for an address
 * only reads and runs outside of it, except that each bridge window is read
 * inside (PciReadBridgeWindow in firmware-setup.c).
 *
 * An ACPI host has rules of its own (docs/pci-bar-assignment-design.md). What
 * firmware placed stays there, and only the BARs that PciFirmwareSetupRecord found
 * without an address that works get a new one (__SettleMissingBars). A BAR that
 * finds no place is refused (__RefuseBars). A closed bridge window that such a BAR
 * needs is opened on the way, and at the end the bridges with a BAR behind them that
 * works pass requests on (bridge-windows.c).
 */

#include <bus/pci/bar-placement.h>
#include <bus/pci/bars.h>
#include <bus/pci/bridge-windows.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/firmware-setup.h>
#include <bus/pci/host-private.h>
#include <ddk/utils.h>
#include <stdio.h>

// Room for the reason why a BAR has no address, such as "no room behind bridge
// 0:255:31.7".
#define __FAILURE_LENGTH 64

// What the search for used ranges found for one candidate address range.
// Limit is the highest last address of the ranges that overlap the candidate,
// and is only valid when Found is set. The candidate can start at bus address
// 0, so Limit can't use "one below the candidate" to mean "nothing found".
struct __PciOverlap {
    int      Found;
    uint64_t Limit;
};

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
        struct PciAddressRange range;

        for (unsigned int i = io ? PciBridgeWindowIo : PciBridgeWindowMemory;
             i <= (io ? PciBridgeWindowIo : PciBridgeWindowPrefetchable); i++) {
            range = PciReadBridgeWindow(root, i);
            __AddOverlap(range.Base, range.Limit, address, size, overlap);
        }
    }

    foreach (element, &root->Children) {
        __FindOverlap(element->value, target, io, address, size, overlap);
    }
}

// Tells whether a new address for a BAR may come from a host window.
static int
__WindowAcceptsBar(
    _In_ const struct PciAddressWindow* window,
    _In_ const struct PciBar*           bar)
{
    int io = bar->Space == PciAddressIo;
    int prefetch = !io && (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE);

    if ((window->Space == PciAddressIo) != io || window->Length == 0) {
        return 0;
    }

    if (window->Space < PciAddressIo || window->Space > PciAddressMemory64 ||
        window->Length - 1 > UINT64_MAX - window->BusBase) {
        return 0;
    }

    // The firmware description of such a window has a fault. It only keeps the
    // BARs that are in it.
    if (window->Attributes & PCI_WINDOW_KEEP_ONLY) {
        return 0;
    }

    // A non-prefetchable BAR cannot use a prefetchable forwarding window.
    return prefetch || !(window->Attributes & PCI_WINDOW_PREFETCHABLE);
}

// Cuts a range to what every bridge above the device passes on through its
// window of the given kind. The range is empty when one of them passes nothing.
static struct PciAddressRange
__CutToBridges(
    _In_ PciDevice_t*                   device,
    _In_ const struct PciAddressWindow* window,
    _In_ enum PciBridgeWindow           kind,
    _In_ struct PciAddressRange         range)
{
    struct PciAddressRange bridgeRange;
    PciDevice_t*           parent;
    uint16_t               decoding = kind == PciBridgeWindowIo ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;

    for (parent = device->Parent; parent != NULL && parent->Parent != NULL; parent = parent->Parent) {
        if (!(PciRead16(parent->Host, parent->Bus, parent->Slot, parent->Function, PCI_COMMAND_OFFSET) & decoding)) {
            return PCI_ADDRESS_RANGE_EMPTY;
        }

        bridgeRange = PciReadBridgeWindow(parent, kind);

        // The prefetchable window of a bridge is optional. A bridge without
        // one reads 0 there, which looks like a window at 0. Such a window
        // only counts when firmware gave the host a prefetchable window.
        if (kind == PciBridgeWindowPrefetchable && !(window->Attributes & PCI_WINDOW_PREFETCHABLE) &&
            bridgeRange.Base == 0) {
            return PCI_ADDRESS_RANGE_EMPTY;
        }

        if (bridgeRange.Base > range.Base) {
            range.Base = bridgeRange.Base;
        }
        if (bridgeRange.Limit < range.Limit) {
            range.Limit = bridgeRange.Limit;
        }
    }
    return range;
}

// Finds the lowest free address for a BAR in one host window, for a device
// that is reached through the given kind of bridge window.
static oserr_t
__FindAddressInWindow(
    _In_  PciDevice_t*                   device,
    _In_  const struct PciBar*           bar,
    _In_  const struct PciAddressWindow* window,
    _In_  enum PciBridgeWindow           kind,
    _Out_ uint64_t*                      addressOut)
{
    struct PciAddressRange range;
    struct __PciOverlap    overlap;
    uint64_t               address;
    int                    io = bar->Space == PciAddressIo;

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

    range = __CutToBridges(device, window, kind, range);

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
    return OS_EOOM;
}

static oserr_t
__FindBarAddress(
    _In_  PciDevice_t*   device,
    _In_  struct PciBar* bar,
    _Out_ uint64_t*      addressOut)
{
    const struct PciHostResources* resources = &device->Host->Resources;
    const struct PciAddressWindow* window;
    enum PciBridgeWindow           kind;
    int                            behindBridge = device->Parent != NULL && device->Parent->Parent != NULL;

    if (bar->Size == 0 || (bar->Size & (bar->Size - 1))) {
        ERROR("PCI %u:%u:%u.%u BAR size 0x%llx is not a power of two",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
            (unsigned long long)bar->Size);
        return OS_EINVALPARAMS;
    }

    // First use the bridge windows of the same kind as the host window.
    for (size_t i = 0; i < resources->Count; i++) {
        window = &resources->Windows[i];
        if (!__WindowAcceptsBar(window, bar)) {
            continue;
        }

        kind = bar->Space == PciAddressIo ? PciBridgeWindowIo :
            ((window->Attributes & PCI_WINDOW_PREFETCHABLE) ? PciBridgeWindowPrefetchable : PciBridgeWindowMemory);
        if (__FindAddressInWindow(device, bar, window, kind, addressOut) == OS_EOK) {
            return OS_EOK;
        }
    }

    // A bridge may also pass on a part of a plain host window through its
    // prefetchable window. Only a prefetchable 64-bit BAR can use that. This
    // comes last, so a BAR that finds a place above keeps getting that one.
    if (!behindBridge || bar->Space != PciAddressMemory64 ||
        !(bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE)) {
        return OS_EOOM;
    }

    for (size_t i = 0; i < resources->Count; i++) {
        window = &resources->Windows[i];
        if (!__WindowAcceptsBar(window, bar) || (window->Attributes & PCI_WINDOW_PREFETCHABLE)) {
            continue;
        }
        if (__FindAddressInWindow(device, bar, window, PciBridgeWindowPrefetchable, addressOut) == OS_EOK) {
            return OS_EOK;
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

// Handles a command register that did not take a value with decoding off. The
// caller holds the PCI critical section. On a device tree host the whole host
// stops. On an ACPI host only this function is lost: the old command is put back,
// and the caller leaves the function as it is. A PC has a single PCI host, and
// some chipset functions may have fixed bits there. Linux never reads the command
// register back (pci_std_update_resource, drivers/pci/setup-res.c). Returns
// OS_EUNKNOWN when the host has stopped, and OS_EDEVFAULT otherwise.
static oserr_t
__HandleStuckCommand(
    _In_ PciDevice_t* device,
    _In_ unsigned int index,
    _In_ uint16_t     command,
    _In_ uint16_t     written,
    _In_ uint16_t     readback)
{
    PciHost_t* host = device->Host;
    uint16_t   restored;

    if (host->Resources.Policy == PciHostWindowsAssignable) {
        ERROR("PCI %u:%u:%u.%u command reads back 0x%x after writing 0x%x",
            host->Identification.Segment, device->Bus, device->Slot, device->Function, readback, written);
        __SetConfigurationUnknown(device, index, "decoding could not be turned off");
        return OS_EUNKNOWN;
    }

    PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
    restored = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    ERROR("PCI %u:%u:%u.%u decoding can't be turned off, the function is left as it is: command 0x%x reads 0x%x "
        "after writing 0x%x, and 0x%x now",
        host->Identification.Segment, device->Bus, device->Slot, device->Function, command, readback, written, restored);
    return OS_EDEVFAULT;
}

// Writes the bus address of a description to a BAR, and makes it the description of the
// BAR. The function does not decode and does not start DMA meanwhile. The caller holds
// the PCI critical section. When the BAR does not take the address, the old values are
// put back and its description stays. Returns OS_EDEVFAULT when decoding can't be turned
// off and only this function is lost.
static oserr_t
__WriteBar(
    _In_ PciDevice_t*         device,
    _In_ unsigned int         index,
    _In_ const struct PciBar* description)
{
    PciHost_t*     host = device->Host;
    struct PciBar* bar = &device->Resources.Bars[index];
    uint64_t       address = description->BusAddress;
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

    command = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    disabled = command & ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER);
    PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, disabled);
    commandReadback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (commandReadback != disabled) {
        return __HandleStuckCommand(device, index, command, disabled, commandReadback);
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
    *bar = *description;

    PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
    commandReadback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (commandReadback != command) {
        PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, disabled);
        __SetConfigurationUnknown(device, index, "the command register could not be restored after assignment");
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Writes a new address to a BAR and updates its description (__WriteBar). The caller
// holds the PCI critical section, and logs the new address.
static oserr_t
__ProgramBar(
    _In_ PciDevice_t* device,
    _In_ unsigned int index,
    _In_ uint64_t     address)
{
    const struct PciBar* bar = &device->Resources.Bars[index];
    struct PciBar        assigned;

    PciDescribeAssignedBar(device->Host, bar->Space, bar->Attributes, address, bar->Size, &assigned);
    if (assigned.State != PciBarAssigned) {
        ERROR("PCI %u:%u:%u.%u BAR%u address 0x%llx cannot be used (state %u)",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
            (unsigned long long)address, assigned.State);
        return OS_ENOTSUPPORTED;
    }
    return __WriteBar(device, index, &assigned);
}

// Tells whether the description of a BAR holds an address that the BAR had or was given.
// An address that no driver can use counts too. Without it, the BAR of a function that
// was reset would answer at address 0 once decoding goes on.
static int
__BarHasAddress(
    _In_ const struct PciBar* bar)
{
    return bar->Size != 0 && (bar->State == PciBarAssigned || bar->State == PciBarConflict ||
        bar->State == PciBarOutsideWindow);
}

oserr_t
PciRestoreBars(
    _InOut_ PciDevice_t*  device,
    _Out_   unsigned int* barsOut)
{
    struct PciBar description;
    unsigned int  written = 0;
    oserr_t       status;

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        if (!__BarHasAddress(&device->Resources.Bars[i])) {
            continue;
        }

        description = device->Resources.Bars[i];
        PciCriticalSectionEnter();
        // Logs its own failure.
        status = __WriteBar(device, i, &description);
        PciCriticalSectionLeave();
        if (status != OS_EOK) {
            return status;
        }
        written |= 1U << i;
    }
    *barsOut = written;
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
        
        for (unsigned int i = 0; i < PciBridgeWindowCount; i++) {
            struct PciAddressRange range = PciReadBridgeWindow(device, i);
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
            PciCriticalSectionEnter();
            status = __ProgramBar(device, i, address);
            PciCriticalSectionLeave();
            if (device->Host->Status.State == PciHostConfigurationUnknown) {
                return OS_EUNKNOWN;
            }
        }

        if (status == OS_EOK) {
            const struct PciBar* bar = &device->Resources.Bars[i];

            WARNING("PCI %u:%u:%u.%u BAR%u assigned: bus=0x%llx cpu=0x%llx size=0x%llx",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, i,
                (unsigned long long)bar->BusAddress, (unsigned long long)bar->CpuAddress,
                (unsigned long long)bar->Size);
        } else {
            PciCriticalSectionEnter();
            status = __GiveUpBar(device, i, status);
            PciCriticalSectionLeave();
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

// Marks every missing BAR of a function whose decoding can't be turned off, so that
// none of them is tried again and the function has one error line.
static void
__MarkStuckCommand(
    _In_ PciDevice_t* device)
{
    struct PciSetupEntry* entry;

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        entry = PciRecordedBar(device->Host->FirmwareSetup, device, i);
        if (entry != NULL && entry->Verdict == PciSetupMissing) {
            entry->Failure = PciPlacementStuckCommand;
        }
    }
}

// Gives one missing BAR a new address. When none is free or the BAR does not take
// it, Failure says so in the record, and the BAR is as before. Returns OS_EUNKNOWN
// only when the configuration of the host is no longer known.
static oserr_t
__PlaceBar(
    _InOut_ struct PciSetupEntry* entry)
{
    PciDevice_t*         device = entry->Device;
    const struct PciBar* bar = &device->Resources.Bars[entry->Bar];
    uint64_t             oldAddress = bar->BusAddress;
    uint64_t             address;
    oserr_t              status;

    // This is no error yet, as a later round can still find an address.
    status = PciPlacementFind(entry, &address);
    if (status != OS_EOK) {
        entry->Failure = PciPlacementNoAddress;
        return OS_EOK;
    }

    // This logs why a write failed.
    PciCriticalSectionEnter();
    status = __ProgramBar(device, entry->Bar, address);
    PciCriticalSectionLeave();
    if (device->Host->Status.State == PciHostConfigurationUnknown) {
        return OS_EUNKNOWN;
    }
    if (status == OS_EDEVFAULT) {
        __MarkStuckCommand(device);
        return OS_EOK;
    }
    if (status != OS_EOK) {
        entry->Failure = PciPlacementNotWritten;
        return OS_EOK;
    }

    // Later searches keep out of the new range, and the old one is free now.
    entry->Verdict = PciSetupPlaced;
    entry->Range = (struct PciAddressRange){ bar->BusAddress, bar->BusAddress + bar->Size - 1 };
    entry->OldRange = PCI_ADDRESS_RANGE_EMPTY;
    DEBUG("PCI %u:%u:%u.%u BAR%u is placed at 0x%llx: %s size 0x%llx, was at 0x%llx",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, entry->Bar,
        (unsigned long long)bar->BusAddress, PciBarKindName(bar), (unsigned long long)bar->Size,
        (unsigned long long)oldAddress);
    return OS_EOK;
}

// Places the missing BARs of one bus and opens the windows of its bridges that BARs
// behind them need. Then it goes on with the buses behind, so a window is open before
// anything behind it is tried.
static oserr_t
__PlaceBus(
    _In_ PciDevice_t* parent)
{
    struct PciSetupEntry* entry;
    PciDevice_t*          device;
    oserr_t               status;

    while ((entry = PciPlacementNext(parent)) != NULL) {
        status = entry->Window == PciBridgeWindowCount ? __PlaceBar(entry) : PciBridgeWindowOpen(entry);
        if (status != OS_EOK) {
            return status;
        }
    }

    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge) {
            status = __PlaceBus(device);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    return OS_EOK;
}

// Marks everything that found no address as not tried. Returns the number of changes so
// far: BARs that were placed, and bridge windows that were opened or did not take their
// range. A window that failed makes the BARs behind it look for another one, and a new
// window can take the place that another BAR had in view.
static size_t
__StartNextRound(
    _InOut_ struct PciFirmwareSetup* setup)
{
    size_t                changes = 0;
    struct PciSetupEntry* entry;

    for (size_t i = 0; i < setup->Count; i++) {
        entry = &setup->Entries[i];
        if (entry->Verdict == PciSetupPlaced || entry->Verdict == PciSetupOpened ||
            (entry->Window != PciBridgeWindowCount && entry->Failure == PciPlacementNotWritten)) {
            changes++;
        }
        if (entry->Failure == PciPlacementNoAddress) {
            entry->Failure = PciPlacementNotFailed;
        }
    }
    return changes;
}

// Tells whether something else of a function needs the decoding that a refusal would
// turn off. Returns its name for the log, or NULL when the decoding can go.
static const char*
__DecodingIsNeeded(
    _In_ const PciDevice_t* device,
    _In_ int                io,
    _In_ uint16_t           command)
{
    const PciNativeHeader_t* header = device->Header;
    unsigned int             native = PCI_IDE_PRIMARY_NATIVE_MODE | PCI_IDE_SECONDARY_NATIVE_MODE;

    // The two bits are also the forwarding of a bridge, and everything behind it
    // would be lost.
    if (device->IsBridge) {
        return "bridge";
    }

    // The screen may use the memory of another BAR.
    if (!io && header->Class == PCI_CLASS_VIDEO && (command & PCI_COMMAND_MMIO)) {
        return "display";
    }

    // A channel that uses the fixed ports of a PC needs I/O decoding too.
    if (io && header->Class == PCI_CLASS_STORAGE && header->Subclass == PCI_STORAGE_SUBCLASS_IDE &&
        (header->Interface & native) != native) {
        return "IDE ports";
    }
    return NULL;
}

// Turns the decoding of one kind off for a function. Nothing is written when it is
// off already.
static oserr_t
__TurnDecodingOff(
    _In_ PciDevice_t* device,
    _In_ unsigned int index,
    _In_ uint16_t     decoding)
{
    PciHost_t* host = device->Host;
    uint16_t   command;
    uint16_t   disabled;
    uint16_t   readback;
    oserr_t    status = OS_EOK;

    PciCriticalSectionEnter();
    command = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    if (command & decoding) {
        disabled = command & ~decoding;
        PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, disabled);
        readback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
        if (readback != disabled) {
            status = __HandleStuckCommand(device, index, command, disabled, readback);
        }
    }
    PciCriticalSectionLeave();
    return status;
}

// Leaves a BAR without an address as it is. Its state gives no driver a resource.
static void
__LeaveBar(
    _InOut_ struct PciSetupEntry* entry,
    _In_    const char*           neededFor)
{
    const PciDevice_t*   device = entry->Device;
    const struct PciBar* bar = &device->Resources.Bars[entry->Bar];
    char                 reason[__FAILURE_LENGTH];

    PciPlacementDescribeFailure(entry, &reason[0], sizeof(reason));
    entry->Verdict = PciSetupStays;
    WARNING("PCI %u:%u:%u.%u BAR%u is missing: %s size 0x%llx at 0x%llx, %s, %s, stays",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, entry->Bar,
        PciBarKindName(bar), (unsigned long long)bar->Size, (unsigned long long)bar->BusAddress, &reason[0], neededFor);
}

// Refuses the missing BARs of one kind of a function. One bit of the command
// register turns on the decoding of all of them, and a BAR without an address must
// never answer. So the bit goes off, and it stays off while a BAR is unplaced
// (__PciSetBusControl in device.c). One error line names the first BAR.
static void
__RefuseBars(
    _In_ PciDevice_t* device,
    _In_ int          io)
{
    struct PciSetupEntry* missing[PCI_BAR_COUNT];
    struct PciSetupEntry* entry;
    const char*           neededFor;
    unsigned int          count = 0;
    uint16_t              command;
    oserr_t               status;
    char                  reason[__FAILURE_LENGTH];
    char                  more[16] = { 0 };

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        entry = PciRecordedBar(device->Host->FirmwareSetup, device, i);
        if (entry != NULL && entry->Verdict == PciSetupMissing && entry->IsIo == io &&
            entry->Failure != PciPlacementStuckCommand) {
            missing[count++] = entry;
        }
    }
    if (count == 0) {
        return;
    }

    command = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
    neededFor = __DecodingIsNeeded(device, io, command);
    if (neededFor != NULL) {
        for (unsigned int i = 0; i < count; i++) {
            __LeaveBar(missing[i], neededFor);
        }
        return;
    }

    // This logs why it failed. The function is left as it is then.
    status = __TurnDecodingOff(device, missing[0]->Bar, io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO);
    if (status != OS_EOK) {
        __MarkStuckCommand(device);
        return;
    }

    PciPlacementDescribeFailure(missing[0], &reason[0], sizeof(reason));
    for (unsigned int i = 0; i < count; i++) {
        device->Resources.Bars[missing[i]->Bar].State = PciBarUnplaced;
        missing[i]->Verdict = PciSetupRefused;
        missing[i]->OldRange = PCI_ADDRESS_RANGE_EMPTY;
    }
    if (count > 1) {
        snprintf(&more[0], sizeof(more), " and %u more", count - 1);
    }
    ERROR("PCI %u:%u:%u.%u %s decoding stays off: BAR%u%s %s no address, size 0x%llx, %s",
        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function,
        io ? "I/O" : "memory", missing[0]->Bar, &more[0], count > 1 ? "have" : "has",
        (unsigned long long)device->Resources.Bars[missing[0]->Bar].Size, &reason[0]);
}

// Tells whether a function has a missing BAR of a kind that is not settled. With
// decoding set, only a BAR that still answers at its old address counts.
static int
__HasUnsettledBar(
    _In_ const PciDevice_t* device,
    _In_ int                io,
    _In_ int                decoding)
{
    const struct PciSetupEntry* entry;

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        entry = PciRecordedBar(device->Host->FirmwareSetup, device, i);
        if (entry != NULL && entry->Verdict == PciSetupMissing && entry->IsIo == io &&
            entry->Failure != PciPlacementStuckCommand && (!decoding || !__PciRangeIsEmpty(&entry->OldRange))) {
            return 1;
        }
    }
    return 0;
}

// Refuses the first function below parent that has an unsettled BAR, for one kind.
// Every such BAR is settled after that. Returns 0 when there is none.
static int
__RefuseNext(
    _In_ PciDevice_t* parent,
    _In_ int          decoding)
{
    PciDevice_t* device;

    foreach (element, &parent->Children) {
        device = element->value;
        for (int io = 0; io < 2; io++) {
            if (__HasUnsettledBar(device, io, decoding)) {
                __RefuseBars(device, io);
                return 1;
            }
        }
        if (__RefuseNext(device, decoding)) {
            return 1;
        }
    }
    return 0;
}

// Places the missing BARs of a host in rounds, bus by bus from the root bus down,
// until nothing moves. A missing BAR that still decodes keeps its old range until it
// is written, as two functions must not answer at one address. So a BAR that found no
// place can find one after others have moved. Each round counts again what the closed
// windows must hold, as fewer BARs are missing then.
//
// The rounds end. A BAR is placed once, and a window is opened once or fails once. A round
// without such a change is the last one.
static oserr_t
__PlaceInRounds(
    _In_ PciDevice_t* root)
{
    size_t  changes = 0;
    size_t  changesBefore;
    oserr_t status;

    do {
        changesBefore = changes;
        PciBridgeWindowsSize(root);
        status = __PlaceBus(root);
        if (status != OS_EOK) {
            return status;
        }
        changes = __StartNextRound(root->Host->FirmwareSetup);
    } while (changes != changesBefore);
    return OS_EOK;
}

// Settles the missing BARs of an ACPI host. The host has a record that was just made.
// The order:
// 1. Mark the BARs that have a CPU address but don't work, so that no driver gets
//    them (PciRegisterBars), whatever happens later.
// 2. Place the BARs, and open the bridge windows that they need.
// 3. Refuse one function whose BAR found no place and still answers at its old
//    address. That address is free then, so go back to step 2. Without this, one BAR
//    that can't be placed would cost other functions their address.
// 4. Refuse the others that found no place.
// 5. Let the bridges pass on what works behind them. This comes last, as a refused
//    function never decodes.
static oserr_t
__SettleMissingBars(
    _In_ PciDevice_t* root)
{
    struct PciFirmwareSetup* setup = root->Host->FirmwareSetup;
    struct PciSetupEntry*    entry;
    struct PciBar*           bar;
    oserr_t                  status;

    for (size_t i = 0; i < setup->Count; i++) {
        entry = &setup->Entries[i];
        if (entry->Verdict != PciSetupMissing && entry->Verdict != PciSetupStays) {
            continue;
        }
        bar = &entry->Device->Resources.Bars[entry->Bar];
        if (bar->State == PciBarAssigned) {
            bar->State = PciBarConflict;
        }
    }

    do {
        status = __PlaceInRounds(root);
        if (status != OS_EOK) {
            return status;
        }
    } while (__RefuseNext(root, 1));

    while (__RefuseNext(root, 0)) {
    }
    return PciBridgesForward(root);
}

void
PciRefuseUnregisteredBars(
    _In_ PciDevice_t*     device,
    _In_ const DeviceIo_t ioSpaces[PCI_BAR_COUNT])
{
    struct PciSetupEntry* entry;
    int                   isRefused[2] = { 0 };

    if (device->Host->FirmwareSetup == NULL) {
        return;
    }

    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        entry = PciRecordedBar(device->Host->FirmwareSetup, device, i);
        if (entry == NULL || entry->Verdict != PciSetupPlaced || ioSpaces[i].Type != DeviceIoInvalid) {
            continue;
        }

        // It is missing again, and no driver may get it, whatever the refusal does.
        device->Resources.Bars[i].State = PciBarConflict;
        entry->Verdict = PciSetupMissing;
        entry->Failure = PciPlacementNotRegistered;
        isRefused[entry->IsIo] = 1;
    }

    // A host where nothing may be placed can still have missing BARs. Those are not
    // refused.
    for (int io = 0; io < 2; io++) {
        if (isRefused[io]) {
            __RefuseBars(device, io);
        }
    }
}

oserr_t
PciAssignHostBars(
    _In_ PciDevice_t* root)
{
    PciHost_t* host = root->Host;
    oserr_t    status;

    // This makes a record on the first call for an ACPI host. The placement and the
    // refusals work from it and run once. A retry of the publication passes over
    // them. A host where nothing may be placed has a fault in its own description,
    // so no function is refused there either.
    if (PciFirmwareSetupRecord(root)) {
        if (host->FirmwareSetup->Placing == PciPlacingPossible) {
            status = __SettleMissingBars(root);
            if (status != OS_EOK) {
                return status;
            }
        }
        PciFirmwareSetupLogSummary(host);
    }

    // Configuration space may not match the inventory after a failed rollback.
    if (host->Status.State == PciHostConfigurationUnknown) {
        return host->Status.Error;
    }

    // Only device tree hosts assign every BAR without an address, also from bus
    // address 0.
    if (host->Resources.Policy != PciHostWindowsAssignable) {
        return OS_EOK;
    }
    return __AssignDeviceBars(root);
}
