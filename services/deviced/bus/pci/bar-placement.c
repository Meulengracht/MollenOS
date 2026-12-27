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
 * Finds an address for a BAR that firmware left without one that works, and for a
 * bridge window that such a BAR needs (docs/pci-bar-assignment-design.md, "D7. Which
 * address a BAR gets"). See bar-placement.h. Everything is taken from the record of the host
 * (firmware-setup.h) and from the ranges to keep out of (kept-out-ranges.h).
 *
 * The search starts at the bottom of a window. When something is in the way, it
 * goes on right after it, and when a bridge does not pass the address on, it goes
 * on at the next window of that bridge. So it only moves up, and it ends.
 */

#include <bus/pci/bar-placement.h>
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#include <stdio.h>

/**
 * Which windows of the bridges above a BAR one search uses.
 */
enum __BridgeWindows {
    // Only the prefetchable windows.
    __BridgeWindowsPrefetchable,
    // Every window that the BAR may use. A path can mix both memory windows.
    __BridgeWindowsAll
};

/**
 * One search for an address. Bar describes the BAR or the bridge window. The
 * alignment is a power of two.
 */
struct __Search {
    const struct PciSetupEntry*    Entry;
    const struct PciBar*           Bar;
    uint64_t                       Alignment;
    const struct PciAddressWindow* Window;
    enum __BridgeWindows           Bridges;
};

static int
__IsPrefetchable(
    _In_ const struct PciBar* bar)
{
    return bar->Space != PciAddressIo && (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) != 0;
}

// Tells whether a BAR may get a new address in a window of the host.
static int
__AcceptsBar(
    _In_ const struct PciAddressWindow* window,
    _In_ const struct PciBar*           bar)
{
    if ((window->Space == PciAddressIo) != (bar->Space == PciAddressIo)) {
        return 0;
    }

    // The firmware description of such a window has a fault. It only keeps the
    // BARs that are in it.
    if (window->Attributes & PCI_WINDOW_KEEP_ONLY) {
        return 0;
    }
    return __IsPrefetchable(bar) || !(window->Attributes & PCI_WINDOW_PREFETCHABLE);
}

// Tells whether a used range is in the way of the BAR. The windows of the bridges
// above hold the BAR on purpose, except a prefetchable window for a BAR that is
// not prefetchable.
static int
__IsInTheWay(
    _In_ const struct __Search*      search,
    _In_ const struct PciSetupEntry* used)
{
    // Without an entry it is a range to keep out of. The other entries are BARs.
    if (used == NULL || used->Window == PciBridgeWindowCount ||
        !PciIsBridgeAbove(used->Device, search->Entry->Device)) {
        return 1;
    }
    return used->Window == PciBridgeWindowPrefetchable && !__IsPrefetchable(search->Bar);
}

// Checks a range against everything that is in use. next receives the address
// after the highest range in the way. A used range ends on its last address, so
// that is Limit + 1, and 0 when Limit is the last address there is.
static int
__IsRangeFree(
    _In_  const struct __Search*        search,
    _In_  const struct PciAddressRange* range,
    _Out_ uint64_t*                     next)
{
    const struct PciSetupEntry* entry;
    struct PciAddressRange      used;
    uint64_t                    limit = 0;
    int                         isFree = 1;

    for (size_t i = 0; PciUsedRangeGet(search->Entry->Device->Host, search->Window, i, &used, &entry); i++) {
        if (!__PciRangesOverlap(&used, range) || !__IsInTheWay(search, entry)) {
            continue;
        }
        isFree = 0;
        if (used.Limit > limit) {
            limit = used.Limit;
        }
    }
    *next = limit + 1;
    return isFree;
}

// Tells whether one bridge passes a range on. Otherwise next receives the base of
// its next window above the start of the range, or 0 when there is none.
static int
__BridgePasses(
    _In_  const struct __Search*        search,
    _In_  const PciDevice_t*            bridge,
    _In_  const struct PciAddressRange* range,
    _Out_ uint64_t*                     next)
{
    struct PciAddressRange window;
    int                    first = PciBridgeWindowMemory;
    int                    last = PciBridgeWindowMemory;

    if (search->Bar->Space == PciAddressIo) {
        first = last = PciBridgeWindowIo;
    } else if (__IsPrefetchable(search->Bar)) {
        last = PciBridgeWindowPrefetchable;
        if (search->Bridges == __BridgeWindowsPrefetchable) {
            first = PciBridgeWindowPrefetchable;
        }
    }

    *next = 0;
    for (int i = first; i <= last; i++) {
        window = PciRecordedWindow(search->Entry->Device->Host->FirmwareSetup, bridge, i);
        if (__PciRangeContains(&window, range)) {
            return 1;
        }
        if (!__PciRangeIsEmpty(&window) && window.Base > range->Base && (*next == 0 || window.Base < *next)) {
            *next = window.Base;
        }
    }

    // Such a bridge passes on what no window covers, so it is no limit. In the
    // first search it is one, as the BAR prefers a prefetchable window.
    return search->Bridges == __BridgeWindowsAll && PciBridgePassesEverything(bridge);
}

static int
__BridgesPass(
    _In_  const struct __Search*        search,
    _In_  const struct PciAddressRange* range,
    _Out_ uint64_t*                     next)
{
    const PciDevice_t* bridge;

    for (bridge = PciBridgeAbove(search->Entry->Device); bridge != NULL; bridge = PciBridgeAbove(bridge)) {
        if (!__BridgePasses(search, bridge, range, next)) {
            return 0;
        }
    }
    return 1;
}

// Cuts the window of the host to the addresses that the BAR can use. high picks
// the part above 4 GiB, and otherwise the part below it. The result can be empty.
static struct PciAddressRange
__GetLimits(
    _In_ const struct __Search* search,
    _In_ int                    high)
{
    const struct PciAddressWindow* window = search->Window;
    struct PciAddressRange         range = { window->BusBase, window->BusBase + window->Length - 1 };
    int                            isPort;
    uint64_t                       first = 1;
    uint64_t                       cpuLimit;

    // The CPU must reach the whole range. A port has 16 bits, and an i386 build
    // reaches registers below 4 GiB only.
    isPort = window->Space == PciAddressIo && search->Entry->Device->Host->IoResourcePolicy == PciIoResourcePorts;
    cpuLimit = isPort ? UINT16_MAX : UINTPTR_MAX;
    if (window->PhysicalBase > cpuLimit) {
        return PCI_ADDRESS_RANGE_EMPTY;
    }
    if (window->Length - 1 > cpuLimit - window->PhysicalBase) {
        range.Limit = window->BusBase + (cpuLimit - window->PhysicalBase);
    }

    // A BAR that reads 0 counts as not set, so 0 is never given out.
    if (search->Bar->Space == PciAddressIo) {
        first = PCI_BAR_IO_FIRST_ADDRESS;
    }
    if (range.Base < first) {
        range.Base = first;
    }

    if (high) {
        if (range.Base <= UINT32_MAX) {
            range.Base = (uint64_t)UINT32_MAX + 1;
        }
        return range;
    }

    if (range.Limit > UINT32_MAX) {
        range.Limit = UINT32_MAX;
    }
    // The obsolete memory type below 1 MiB.
    if (search->Bar->Space != PciAddressIo &&
        (search->Bar->Attributes & PCI_BAR_MEMORY_TYPE_MASK) == PCI_BAR_MEMORY_TYPE_BELOW_1MB &&
        range.Limit > PCI_BAR_BELOW_1MB_LIMIT) {
        range.Limit = PCI_BAR_BELOW_1MB_LIMIT;
    }
    return range;
}

// Moves an address up to the alignment. Returns 0 when no such address is left.
static uint64_t
__Align(
    _In_ const struct __Search* search,
    _In_ uint64_t               address)
{
    uint64_t alignment = search->Alignment;

    // Only a host with real ports can have ISA cards.
    if (search->Bar->Space == PciAddressIo && search->Entry->Device->Host->IoResourcePolicy == PciIoResourcePorts &&
        (((address + alignment - 1) & ~(alignment - 1)) & PCI_ISA_PORT_BITS)) {
        alignment = PCI_ISA_PORT_PERIOD;
    }
    return (address + alignment - 1) & ~(alignment - 1);
}

// Finds the lowest address in one window of the host. Returns 0 when nothing is
// free.
static uint64_t
__SearchWindow(
    _In_ const struct __Search* search,
    _In_ int                    high)
{
    struct PciAddressRange limits = __GetLimits(search, high);
    struct PciAddressRange range;
    uint64_t               address = limits.Base;
    uint64_t               next;

    if (__PciRangeIsEmpty(&limits)) {
        return 0;
    }

    for (;;) {
        range.Base = __Align(search, address);

        // An address that wraps around in __Align is below the one before it.
        if (range.Base < address || range.Base > limits.Limit ||
            search->Bar->Size - 1 > limits.Limit - range.Base) {
            return 0;
        }
        range.Limit = range.Base + search->Bar->Size - 1;
        if (__IsRangeFree(search, &range, &next) && __BridgesPass(search, &range, &next)) {
            return range.Base;
        }
        if (next == 0) {
            return 0;
        }
        address = next;
    }
}

// Finds the lowest address over all windows of the host, as firmware lists them in
// any order. Returns 0 when nothing is free.
static uint64_t
__SearchHost(
    _In_ const struct PciSetupEntry* entry,
    _In_ const struct PciBar*        bar,
    _In_ enum __BridgeWindows        bridges,
    _In_ int                         high)
{
    const struct PciHostResources* resources = &entry->Device->Host->Resources;
    struct __Search                search = {
        .Entry = entry,
        .Bar = bar,
        // The size of a BAR is a power of two (PciProbeBars).
        .Alignment = entry->Window == PciBridgeWindowCount ? bar->Size : entry->Alignment,
        .Bridges = bridges
    };
    uint64_t                       lowest = 0;
    uint64_t                       address;

    for (size_t i = 0; i < resources->Count; i++) {
        search.Window = &resources->Windows[i];
        if (!__AcceptsBar(search.Window, search.Bar)) {
            continue;
        }
        address = __SearchWindow(&search, high);
        if (address != 0 && (lowest == 0 || address < lowest)) {
            lowest = address;
        }
    }
    return lowest;
}

oserr_t
PciPlacementFind(
    _In_  const struct PciSetupEntry* entry,
    _Out_ uint64_t*                   addressOut)
{
    const struct PciBar* bar = &entry->Device->Resources.Bars[entry->Bar];
    struct PciBar        window;
    int                  first = __BridgeWindowsAll;
    uint64_t             address;

    if (entry->Window != PciBridgeWindowCount) {
        PciDescribeWindow(entry, &window);
        bar = &window;
    }

    if (__IsPrefetchable(bar) && PciBridgeAbove(entry->Device) != NULL) {
        first = __BridgeWindowsPrefetchable;
    }

    for (int bridges = first; bridges <= __BridgeWindowsAll; bridges++) {
        // The space below 4 GiB is small, and other BARs can use nothing else.
        for (int high = bar->Space == PciAddressMemory64; high >= 0; high--) {
            address = __SearchHost(entry, bar, bridges, high);
            if (address != 0) {
                *addressOut = address;
                return OS_EOK;
            }
        }
    }
    return OS_EOOM;
}

// Tells whether the host has a window with addresses that a BAR could use, free or
// not.
static int
__HasWindow(
    _In_ const struct PciSetupEntry* entry)
{
    const struct PciHostResources* resources = &entry->Device->Host->Resources;
    struct __Search                search = {
        .Entry = entry,
        .Bar = &entry->Device->Resources.Bars[entry->Bar],
        .Bridges = __BridgeWindowsAll
    };
    struct PciAddressRange         limits;

    for (size_t i = 0; i < resources->Count; i++) {
        search.Window = &resources->Windows[i];
        if (!__AcceptsBar(search.Window, search.Bar)) {
            continue;
        }
        for (int high = search.Bar->Space == PciAddressMemory64; high >= 0; high--) {
            limits = __GetLimits(&search, high);
            if (!__PciRangeIsEmpty(&limits)) {
                return 1;
            }
        }
    }
    return 0;
}

// Finds a bridge above a BAR whose window the BAR needs, but which could not be opened.
// The outermost one counts, as the windows below it had to stay closed with it. An open
// window has no alignment, as nothing needs it to be opened.
static const struct PciSetupEntry*
__FindFailedWindow(
    _In_ const struct PciSetupEntry* entry,
    _In_ const struct PciBar*        bar)
{
    const struct PciSetupEntry* failed = NULL;
    const struct PciSetupEntry* window;
    const PciDevice_t*          bridge;
    int                         last = __IsPrefetchable(bar) ? PciBridgeWindowPrefetchable : PciBridgeWindowMemory;

    // No I/O window is opened.
    if (bar->Space == PciAddressIo) {
        return NULL;
    }

    for (bridge = PciBridgeAbove(entry->Device); bridge != NULL; bridge = PciBridgeAbove(bridge)) {
        for (int i = PciBridgeWindowMemory; i <= last; i++) {
            window = PciRecordedWindowEntry(entry->Device->Host->FirmwareSetup, bridge, i);
            if (window != NULL && (window->Alignment != 0 || window->Failure == PciPlacementNotWritten)) {
                failed = window;
            }
        }
    }
    return failed;
}

void
PciPlacementDescribeFailure(
    _In_  const struct PciSetupEntry* entry,
    _Out_ char*                       reason,
    _In_  size_t                      length)
{
    const PciHost_t*            host = entry->Device->Host;
    const struct PciBar*        bar = &entry->Device->Resources.Bars[entry->Bar];
    const struct PciSetupEntry* window;
    const PciDevice_t*          bridge;

    if (entry->Failure == PciPlacementNotWritten) {
        snprintf(reason, length, "the register did not take the address");
        return;
    }
    if (entry->Failure == PciPlacementNotRegistered) {
        snprintf(reason, length, "the kernel refused the address");
        return;
    }

    if (!__HasWindow(entry)) {
        snprintf(reason, length, "no window for it");
        return;
    }

    window = __FindFailedWindow(entry, bar);
    if (window != NULL) {
        bridge = window->Device;
        snprintf(reason, length,
            window->Failure == PciPlacementNotWritten ? "bridge %u:%u:%u.%u did not take a window" :
                                                        "no room for a window of bridge %u:%u:%u.%u",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return;
    }

    bridge = PciClosedBridgeAbove(host->FirmwareSetup, entry->Device, bar);
    if (bridge != NULL) {
        snprintf(reason, length, "bridge %u:%u:%u.%u is closed",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return;
    }

    bridge = PciBridgeAbove(entry->Device);
    if (bridge != NULL) {
        snprintf(reason, length, "no room behind bridge %u:%u:%u.%u",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
    } else {
        snprintf(reason, length, "no room");
    }
}

struct PciSetupEntry*
PciPlacementNext(
    _In_ const PciDevice_t* parent)
{
    struct PciFirmwareSetup* setup = parent->Host->FirmwareSetup;
    struct PciSetupEntry*    largest = NULL;
    struct PciSetupEntry*    entry;
    const PciDevice_t*       device;
    uint64_t                 alignment;
    uint64_t                 largestAlignment = 0;

    // The record is not in the order of the scan, as the BARs that decode come
    // first there. The tree is.
    foreach (element, &parent->Children) {
        device = element->value;
        for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
            entry = PciRecordedBar(setup, device, i);
            if (entry == NULL || entry->Verdict != PciSetupMissing || entry->Failure != PciPlacementNotFailed) {
                continue;
            }
            alignment = device->Resources.Bars[i].Size;
            if (alignment > largestAlignment) {
                largest = entry;
                largestAlignment = alignment;
            }
        }

        // The sizes of the windows were counted in this order (bridge-windows.c).
        for (unsigned int i = PciBridgeWindowMemory; device->IsBridge && i <= PciBridgeWindowPrefetchable; i++) {
            entry = PciRecordedWindowEntry(setup, device, i);
            if (entry == NULL || entry->Verdict != PciSetupClosed || entry->Failure != PciPlacementNotFailed) {
                continue;
            }
            if (entry->Alignment > largestAlignment) {
                largest = entry;
                largestAlignment = entry->Alignment;
            }
        }
    }
    return largest;
}
