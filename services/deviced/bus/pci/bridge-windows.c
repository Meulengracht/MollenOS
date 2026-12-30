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
 * Opens the memory windows of PCI bridges that firmware left closed, and turns the
 * forwarding of bridges on (docs/pci-bar-assignment-design.md, mechanisms M9 and M10).
 * See bridge-windows.h. PciAssignHostBars calls it on an ACPI host
 * (bar-assignment.c), and everything works from the record of the host
 * (firmware-setup.h).
 *
 * A window that firmware opened is never written. A closed one is opened only when a
 * missing BAR behind it needs it, and it is made just large enough. One that reads as
 * starting at 0 counts as closed, and is written closed before the bridge passes memory
 * on. I/O windows stay as they are.
 *
 * The normal window of a bridge ends below 4 GiB and is for every kind of memory. The
 * prefetchable one is optional and can lie above 4 GiB.
 *
 * AML on its own thread may access the same bridge (config.c). So the accesses for one
 * window, for one test of a window and for one change of a command register run in the
 * PCI critical section. Between them a window is either closed or complete.
 */

#include <bus/pci/bar-placement.h>
#include <bus/pci/bars.h>
#include <bus/pci/bridge-windows.h>
#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#include <os/syslog.h>
#include <string.h>

/**
 * What one window must hold: the size so far and the largest alignment of its
 * contents. The size is UINT64_MAX when it does not fit in 64 bits.
 */
struct __Layout {
    uint64_t Size;
    uint64_t Alignment;
};

/**
 * The registers of one memory window. The upper halves are only used for a 64-bit
 * prefetchable window.
 */
struct __WindowRegisters {
    uint32_t Low;
    uint32_t UpperBase;
    uint32_t UpperLimit;
};

static uint32_t
__Read32(
    _In_ const PciDevice_t* device,
    _In_ size_t             offset)
{
    return PciRead32(device->Host, device->Bus, device->Slot, device->Function, offset);
}

static void
__Write32(
    _In_ const PciDevice_t* device,
    _In_ size_t             offset,
    _In_ uint32_t           value)
{
    PciWrite32(device->Host, device->Bus, device->Slot, device->Function, offset, value);
}

static uint16_t
__ReadCommand(
    _In_ const PciDevice_t* device)
{
    return PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
}

static void
__WriteCommand(
    _In_ const PciDevice_t* device,
    _In_ uint16_t           command)
{
    PciWrite16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);
}

// Finds out whether a bridge has a prefetchable window and how wide it is. The caller
// has checked that the window is closed, and it stays closed. Linux tests every bridge
// this way during its scan (pci_read_bridge_windows, drivers/pci/probe.c).
static enum PciPrefetchWidth
__TestPrefetchWindow(
    _In_ const PciDevice_t* bridge)
{
    enum PciPrefetchWidth width = PciPrefetchNone;
    uint32_t              type;
    uint32_t              value;

    PciCriticalSectionEnter();
    value = __Read32(bridge, PCI_BRIDGE_PREFETCH_BASE_OFFSET);
    type = value & PCI_BRIDGE_MEMORY_TYPE_MASK;
    if (value != PCI_BAR_READ_FAILED && type == PCI_BRIDGE_PREFETCH_TYPE_64BIT) {
        // The upper halves first, so that no write opens the window. A bridge that does
        // not keep the upper half can only use addresses below 4 GiB.
        __Write32(bridge, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, 0);
        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET, PCI_BRIDGE_PREFETCH_UPPER_OFF);
        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_OFFSET, PCI_BRIDGE_MEMORY_WINDOW_OFF);
        value = __Read32(bridge, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET);
        width = value != 0 ? PciPrefetch64Bit : PciPrefetch32Bit;
    } else if (value != PCI_BAR_READ_FAILED && type == 0) {
        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_OFFSET, PCI_BRIDGE_MEMORY_WINDOW_OFF);
        value = __Read32(bridge, PCI_BRIDGE_PREFETCH_BASE_OFFSET);
        width = value != 0 ? PciPrefetch32Bit : PciPrefetchNone;
    }
    PciCriticalSectionLeave();
    return width;
}

// Tells whether a window can be opened. One that did not take its value is not tried
// again.
static int
__CanOpen(
    _In_ const struct PciSetupEntry* window)
{
    return window->Verdict == PciSetupClosed && window->Failure != PciPlacementNotWritten;
}

// Picks the closed window of a bridge that must be opened for a missing BAR behind it, or
// for a closed window of a bridge behind it. bar describes either of them. Returns NULL
// when it has a place already or when no window can be opened for it.
//
// An open window comes first. Only when nothing is free there, a closed one is opened
// beside it. That helps a prefetchable BAR only, as the other ones have a single window.
// The choice between two closed windows is the one of Linux (__pci_bus_size_bridges,
// drivers/pci/setup-bus.c).
static struct PciSetupEntry*
__PickWindow(
    _In_ const PciDevice_t*          bridge,
    _In_ const struct PciSetupEntry* entry,
    _In_ const struct PciBar*        bar)
{
    struct PciFirmwareSetup* setup = bridge->Host->FirmwareSetup;
    struct PciSetupEntry*    normal = PciRecordedWindowEntry(setup, bridge, PciBridgeWindowMemory);
    struct PciSetupEntry*    prefetch = PciRecordedWindowEntry(setup, bridge, PciBridgeWindowPrefetchable);
    uint64_t                 address;

    if (PciPlacementFind(entry, &address) == OS_EOK) {
        return NULL;
    }

    if ((bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) && __CanOpen(prefetch)) {
        if (prefetch->Width == PciPrefetchNotTested) {
            prefetch->Width = __TestPrefetchWindow(bridge);
        }
        // A 64-bit window can get an address that a 32-bit BAR can't have.
        if (prefetch->Width == PciPrefetch32Bit ||
            (prefetch->Width == PciPrefetch64Bit && bar->Space == PciAddressMemory64)) {
            return prefetch;
        }
    }
    return __CanOpen(normal) ? normal : NULL;
}

// Adds a BAR or a window to what the windows of a bridge must hold. It gets the next
// address in the window that fits its alignment. The placement goes in the same order
// and takes the lowest free address, so it finds this place or a lower one.
static void
__AddToLayout(
    _In_    const PciDevice_t*          bridge,
    _In_    const struct PciSetupEntry* entry,
    _In_    const struct PciBar*        bar,
    _In_    uint64_t                    alignment,
    _InOut_ struct __Layout             layouts[PciBridgeWindowCount])
{
    const struct PciSetupEntry* window = __PickWindow(bridge, entry, bar);
    struct __Layout*            layout;
    uint64_t                    offset;

    if (window == NULL) {
        return;
    }

    layout = &layouts[window->Window];
    if (layout->Alignment < alignment) {
        layout->Alignment = alignment;
    }

    // The offset wraps around when nothing fits behind the contents so far.
    offset = (layout->Size + alignment - 1) & ~(alignment - 1);
    if (offset < layout->Size || bar->Size > UINT64_MAX - offset) {
        layout->Size = UINT64_MAX;
        return;
    }
    layout->Size = offset + bar->Size;
}

// Adds everything on one bus below a bridge that has this alignment, in the order of the
// scan. PciPlacementNext has the same order.
static void
__AddAlignment(
    _In_    const PciDevice_t* bridge,
    _In_    const PciDevice_t* parent,
    _In_    uint64_t           alignment,
    _InOut_ struct __Layout    layouts[PciBridgeWindowCount])
{
    struct PciFirmwareSetup*    setup = bridge->Host->FirmwareSetup;
    const struct PciSetupEntry* entry;
    const struct PciBar*        bar;
    const PciDevice_t*          device;
    struct PciBar               window;

    foreach (element, &parent->Children) {
        device = element->value;
        for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
            bar = &device->Resources.Bars[i];
            if (bar->Size != alignment || bar->Space == PciAddressIo) {
                continue;
            }
            // A BAR that failed for good is not tried again.
            entry = PciRecordedBar(setup, device, i);
            if (entry != NULL && entry->Verdict == PciSetupMissing && entry->Failure == PciPlacementNotFailed) {
                __AddToLayout(bridge, entry, bar, alignment, layouts);
            }
        }

        for (unsigned int i = PciBridgeWindowMemory; device->IsBridge && i <= PciBridgeWindowPrefetchable; i++) {
            entry = PciRecordedWindowEntry(setup, device, i);
            if (entry != NULL && entry->Alignment == alignment) {
                PciDescribeWindow(entry, &window);
                __AddToLayout(bridge, entry, &window, alignment, layouts);
            }
        }
    }
}

// Adds what is on a bus below a bridge, the largest alignment first. A bridge that
// passes everything on is no limit, so the bus behind it needs the same windows. The
// placement comes to that bus later, so it is added later.
static void
__AddBus(
    _In_    const PciDevice_t* bridge,
    _In_    const PciDevice_t* parent,
    _InOut_ struct __Layout    layouts[PciBridgeWindowCount])
{
    const PciDevice_t* device;

    for (int bit = 63; bit >= 0; bit--) {
        __AddAlignment(bridge, parent, 1ULL << bit, layouts);
    }

    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge && PciBridgePassesEverything(device)) {
            __AddBus(bridge, device, layouts);
        }
    }
}

// Sets the size of the closed windows of a bridge. The bridges behind it come first, as
// their windows must fit into its own.
//
// When the window of a lower bridge is open and the one above it is closed, both stay as
// they are. The new window would have to lie around the open one, which firmware set. So
// __PickWindow returns NULL at the lower bridge for a BAR that needs this window, nothing
// of it is counted here, and the BAR is refused. Linux wipes the inner window and sets it
// anew (pcibios_allocate_bridge_resources, arch/x86/pci/i386.c).
static void
__SizeBridge(
    _In_ PciDevice_t* bridge)
{
    struct __Layout       layouts[PciBridgeWindowCount] = { 0 };
    struct PciSetupEntry* entry;
    PciDevice_t*          device;

    foreach (element, &bridge->Children) {
        device = element->value;
        if (device->IsBridge) {
            __SizeBridge(device);
        }
    }

    // Nothing behind such a bridge needs its windows.
    if (PciBridgePassesEverything(bridge)) {
        return;
    }

    __AddBus(bridge, bridge, layouts);
    for (unsigned int i = PciBridgeWindowMemory; i <= PciBridgeWindowPrefetchable; i++) {
        if (layouts[i].Alignment == 0) {
            continue;
        }

        entry = PciRecordedWindowEntry(bridge->Host->FirmwareSetup, bridge, i);
        entry->Alignment = layouts[i].Alignment;
        if (entry->Alignment < PCI_BRIDGE_MEMORY_BLOCK_SIZE) {
            entry->Alignment = PCI_BRIDGE_MEMORY_BLOCK_SIZE;
        }

        // A size that does not fit in 64 bits finds no place.
        entry->Size = UINT64_MAX;
        if (layouts[i].Size <= UINT64_MAX - (PCI_BRIDGE_MEMORY_BLOCK_SIZE - 1)) {
            entry->Size = (layouts[i].Size + PCI_BRIDGE_MEMORY_BLOCK_SIZE - 1) &
                ~(uint64_t)(PCI_BRIDGE_MEMORY_BLOCK_SIZE - 1);
        }
    }
}

void
PciBridgeWindowsSize(
    _In_ PciDevice_t* root)
{
    struct PciFirmwareSetup* setup = root->Host->FirmwareSetup;
    PciDevice_t*             device;

    for (size_t i = 0; i < setup->Count; i++) {
        setup->Entries[i].Size = 0;
        setup->Entries[i].Alignment = 0;
    }

    foreach (element, &root->Children) {
        device = element->value;
        if (device->IsBridge) {
            __SizeBridge(device);
        }
    }
}

// Reads the registers of a window. The caller holds the PCI critical section.
static struct __WindowRegisters
__ReadRegisters(
    _In_ const struct PciSetupEntry* entry)
{
    struct __WindowRegisters registers = { 0 };

    if (entry->Window == PciBridgeWindowMemory) {
        registers.Low = __Read32(entry->Device, PCI_BRIDGE_MEMORY_BASE_OFFSET);
        return registers;
    }

    registers.Low = __Read32(entry->Device, PCI_BRIDGE_PREFETCH_BASE_OFFSET);
    if (entry->Width == PciPrefetch64Bit) {
        registers.UpperBase = __Read32(entry->Device, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET);
        registers.UpperLimit = __Read32(entry->Device, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET);
    }
    return registers;
}

// Writes the registers of a closed window in an order that never opens it at a wrong
// range. So the bridge can go on forwarding, and what runs behind its other window is
// not disturbed. The caller holds the PCI critical section.
//
// Linux does not close the upper base first (pci_setup_bridge_mmio_pref,
// drivers/pci/setup-bus.c). When that half was 0 its window is open below 4 GiB for a
// moment.
static void
__WriteRegisters(
    _In_ const struct PciSetupEntry*     entry,
    _In_ const struct __WindowRegisters* registers)
{
    if (entry->Window == PciBridgeWindowMemory) {
        __Write32(entry->Device, PCI_BRIDGE_MEMORY_BASE_OFFSET, registers->Low);
        return;
    }

    if (entry->Width == PciPrefetch64Bit) {
        __Write32(entry->Device, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, 0);
        __Write32(entry->Device, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET, PCI_BRIDGE_PREFETCH_UPPER_OFF);
    }
    __Write32(entry->Device, PCI_BRIDGE_PREFETCH_BASE_OFFSET, registers->Low);
    if (entry->Width == PciPrefetch64Bit) {
        __Write32(entry->Device, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET, registers->UpperBase);
        __Write32(entry->Device, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, registers->UpperLimit);
    }
}

// Tells whether the registers of a window pass nothing on. The type in the low bits of
// each half does not count.
static int
__RegistersAreClosed(
    _In_ const struct __WindowRegisters* registers)
{
    uint64_t base = ((uint64_t)registers->UpperBase << 32) |
        ((uint64_t)(registers->Low & PCI_BRIDGE_MEMORY_BASE_MASK) << PCI_BRIDGE_MEMORY_ADDRESS_SHIFT);
    uint64_t limit = ((uint64_t)registers->UpperLimit << 32) | (registers->Low & PCI_BRIDGE_MEMORY_LIMIT_MASK);

    return base > limit;
}

// Writes a window closed and reads it back. before holds what it read before the first
// write. The caller holds the PCI critical section. Returns OS_EDEVFAULT when the window
// is not closed but reads as before, so nothing has changed. When it reads neither, nobody
// knows what the bridge passes on. The host stops then, and OS_EUNKNOWN is returned. Linux
// never reads a window back.
static oserr_t
__CloseWindow(
    _In_ const struct PciSetupEntry*     entry,
    _In_ const struct __WindowRegisters* before)
{
    static const struct __WindowRegisters closed = {
        .Low = PCI_BRIDGE_MEMORY_WINDOW_OFF,
        .UpperBase = PCI_BRIDGE_PREFETCH_UPPER_OFF,
        .UpperLimit = 0
    };

    const PciDevice_t*       bridge = entry->Device;
    struct __WindowRegisters after;

    __WriteRegisters(entry, &closed);
    after = __ReadRegisters(entry);
    if (__RegistersAreClosed(&after)) {
        return OS_EOK;
    }
    if (after.Low == before->Low && after.UpperBase == before->UpperBase && after.UpperLimit == before->UpperLimit) {
        return OS_EDEVFAULT;
    }

    ERROR("PCI %u:%u:%u.%u: a memory window could not be closed and reads 0x%x:0x%x:0x%x, the host configuration is "
        "unknown and the host is blocked until teardown",
        bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function,
        after.UpperBase, after.UpperLimit, after.Low);
    __PciHostSetState(bridge->Host, PciHostConfigurationUnknown, OS_ENOTSUPPORTED);
    return OS_EUNKNOWN;
}

// Writes the range of a window and reads it back. The caller holds the PCI critical
// section. A window that does not take its range is closed again, and OS_EDEVFAULT is
// returned. OS_EUNKNOWN means that this failed too and that the host has stopped. Returns
// OS_ENOENT when the bridge does not answer. Nothing is written then.
static oserr_t
__WriteWindow(
    _In_ const struct PciSetupEntry*   entry,
    _In_ const struct PciAddressRange* range)
{
    const PciDevice_t*       bridge = entry->Device;
    struct __WindowRegisters registers;
    struct __WindowRegisters readback;
    struct __WindowRegisters before;
    oserr_t                  status;

    if (__Read32(bridge, PCI_VENDOR_ID_OFFSET) == PCI_BAR_READ_FAILED) {
        ERROR("PCI %u:%u:%u.%u does not answer, its memory window stays closed",
            bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        return OS_ENOENT;
    }

    registers.Low = ((uint32_t)(range->Base >> PCI_BRIDGE_MEMORY_ADDRESS_SHIFT) & PCI_BRIDGE_MEMORY_BASE_MASK) |
        ((uint32_t)range->Limit & PCI_BRIDGE_MEMORY_LIMIT_MASK);
    registers.UpperBase = (uint32_t)(range->Base >> 32);
    registers.UpperLimit = (uint32_t)(range->Limit >> 32);
    before = __ReadRegisters(entry);
    __WriteRegisters(entry, &registers);

    // The low bits of each half are read-only and tell the kind of the window. A narrow
    // window only gets a range below 4 GiB, and reads 0 in the upper halves here.
    readback = __ReadRegisters(entry);
    readback.Low &= PCI_BRIDGE_MEMORY_BASE_MASK | PCI_BRIDGE_MEMORY_LIMIT_MASK;
    if (readback.Low == registers.Low && readback.UpperBase == registers.UpperBase &&
        readback.UpperLimit == registers.UpperLimit) {
        return OS_EOK;
    }

    status = __CloseWindow(entry, &before);
    ERROR("PCI %u:%u:%u.%u memory window at 0x%llx reads back 0x%x:0x%x:0x%x after writing 0x%x:0x%x:0x%x, it is not "
        "used",
        bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function,
        (unsigned long long)range->Base, readback.UpperBase, readback.UpperLimit, readback.Low,
        registers.UpperBase, registers.UpperLimit, registers.Low);
    return status == OS_EUNKNOWN ? OS_EUNKNOWN : OS_EDEVFAULT;
}

oserr_t
PciBridgeWindowOpen(
    _InOut_ struct PciSetupEntry* entry)
{
    const PciDevice_t*     bridge = entry->Device;
    struct PciAddressRange range;
    struct PciBar          window;
    oserr_t                status;

    // This is no error yet, as a later round can still find an address. The BARs behind
    // the window say in the end why they have none.
    status = PciPlacementFind(entry, &range.Base);
    if (status != OS_EOK) {
        entry->Failure = PciPlacementNoAddress;
        return OS_EOK;
    }
    range.Limit = range.Base + entry->Size - 1;

    // This logs why a write failed.
    PciCriticalSectionEnter();
    status = __WriteWindow(entry, &range);
    PciCriticalSectionLeave();
    if (bridge->Host->Status.State == PciHostConfigurationUnknown) {
        return OS_EUNKNOWN;
    }
    if (status != OS_EOK) {
        // It is not tried again. The next round looks for another window for the BARs
        // behind it.
        entry->Failure = PciPlacementNotWritten;
        return OS_EOK;
    }

    // Everything that reads the record sees an open window from here on.
    entry->Verdict = PciSetupOpened;
    entry->Range = range;
    PciDescribeWindow(entry, &window);
    DEBUG("PCI %u:%u:%u.%u %s window is opened: 0x%llx-0x%llx, size 0x%llx",
        bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, PciBarKindName(&window),
        (unsigned long long)range.Base, (unsigned long long)range.Limit, (unsigned long long)entry->Size);
    return OS_EOK;
}

// Tells whether a BAR of one kind works on a bus below a bridge or behind it. A function
// with a refused BAR of the kind never decodes, so none of its BARs of that kind work.
static int
__HasWorkingBar(
    _In_ const PciDevice_t* parent,
    _In_ int                io)
{
    const struct PciSetupEntry* entry;
    const PciDevice_t*          device;

    foreach (element, &parent->Children) {
        device = element->value;
        for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
            entry = PciRecordedBar(device->Host->FirmwareSetup, device, i);
            if (entry != NULL && entry->IsIo == io &&
                (entry->Verdict == PciSetupKept || entry->Verdict == PciSetupPlaced) &&
                !PciFunctionHasUnplacedBar(device->Resources.Bars, io)) {
                return 1;
            }
        }
        if (__HasWorkingBar(device, io)) {
            return 1;
        }
    }
    return 0;
}

// Finds a function that answers in a window of a bridge now. It would share the addresses
// with the bridge once that passes requests on. Returns NULL when there is none.
static const PciDevice_t*
__FindOtherInWindow(
    _In_ const PciDevice_t*            bridge,
    _In_ int                           io,
    _In_ const struct PciAddressRange* window)
{
    const struct PciFirmwareSetup* setup = bridge->Host->FirmwareSetup;
    const struct PciSetupEntry*    entry;
    struct PciAddressRange         range;
    uint16_t                       decoding = io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;

    for (size_t i = 0; i < setup->Count; i++) {
        entry = &setup->Entries[i];
        range = __PciRangeIsEmpty(&entry->OldRange) ? entry->Range : entry->OldRange;

        // What is behind the bridge lies in the window on purpose, and the window lies
        // in those of the bridges above on purpose.
        if (entry->IsIo != io || entry->Device == bridge || !__PciRangesOverlap(&range, window) ||
            PciIsBridgeAbove(bridge, entry->Device) ||
            (entry->Window != PciBridgeWindowCount && PciIsBridgeAbove(entry->Device, bridge))) {
            continue;
        }
        if (__ReadCommand(entry->Device) & decoding) {
            return entry->Device;
        }
    }
    return NULL;
}

// Closes a memory window that reads as starting at 0. Nobody has set it, and the bridge
// would pass low memory on. Returns OS_EDEVFAULT when the window stays as it is, and
// OS_EUNKNOWN when the host has stopped.
static oserr_t
__CloseWindowAtZero(
    _In_ PciDevice_t*           bridge,
    _In_ struct PciSetupEntry*  entry)
{
    struct __WindowRegisters before;
    struct PciAddressRange   range;
    oserr_t                  status;

    // A missing prefetchable window reads 0 as well. The test tells the two apart, and it
    // leaves a window that exists closed.
    if (entry->Window == PciBridgeWindowPrefetchable && entry->Width == PciPrefetchNotTested) {
        entry->Width = __TestPrefetchWindow(bridge);
    }
    if (entry->Window == PciBridgeWindowPrefetchable && entry->Width == PciPrefetchNone) {
        return OS_EOK;
    }

    range = PciReadBridgeWindow(bridge, entry->Window);
    if (__PciRangeIsEmpty(&range)) {
        return OS_EOK;
    }

    PciCriticalSectionEnter();
    before = __ReadRegisters(entry);
    status = __CloseWindow(entry, &before);
    PciCriticalSectionLeave();
    return status;
}

// Gets a bridge ready to pass one kind of request on. The command bit for it also lets the
// BARs of the bridge itself answer, and it opens every window of the kind. When that would
// do harm, one warning says why and OS_EDEVFAULT is returned. The kind must stay off then.
// OS_EUNKNOWN means that the host has stopped. Linux turns the bit on in any case, and
// closes the unused windows (pci_setup_bridge, drivers/pci/setup-bus.c).
static oserr_t
__PrepareForwarding(
    _In_ PciDevice_t* bridge,
    _In_ int          io)
{
    struct PciFirmwareSetup* setup = bridge->Host->FirmwareSetup;
    struct PciSetupEntry*    entry;
    struct PciAddressRange   window;
    const PciDevice_t*       other;
    int                      first = io ? PciBridgeWindowIo : PciBridgeWindowMemory;
    int                      last = io ? PciBridgeWindowIo : PciBridgeWindowPrefetchable;
    const char*              kind = io ? "I/O" : "memory";
    oserr_t                  status;

    for (unsigned int i = 0; i < PCI_BRIDGE_BAR_COUNT; i++) {
        entry = PciRecordedBar(setup, bridge, i);
        if (entry != NULL && entry->IsIo == io && entry->Verdict != PciSetupKept && entry->Verdict != PciSetupPlaced) {
            WARNING("PCI %u:%u:%u.%u %s forwarding stays off, BAR%u of the bridge has no address",
                bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, kind, i);
            return OS_EDEVFAULT;
        }
    }

    // A window at 0 is not looked at here, as it is closed below.
    for (int i = first; i <= last; i++) {
        window = PciReadBridgeWindow(bridge, i);
        other = window.Base == 0 ? NULL : __FindOtherInWindow(bridge, io, &window);
        if (other != NULL) {
            WARNING("PCI %u:%u:%u.%u %s forwarding stays off, %u:%u:%u.%u answers in a window of the bridge",
                bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, kind,
                other->Host->Identification.Segment, other->Bus, other->Slot, other->Function);
            return OS_EDEVFAULT;
        }
    }

    for (int i = first; i <= last; i++) {
        window = PciReadBridgeWindow(bridge, i);
        if (__PciRangeIsEmpty(&window) || window.Base != 0) {
            continue;
        }

        // No I/O window is ever written.
        status = io ? OS_EDEVFAULT : __CloseWindowAtZero(bridge, PciRecordedWindowEntry(setup, bridge, i));
        if (status == OS_EUNKNOWN) {
            return status;
        }
        if (status != OS_EOK) {
            WARNING("PCI %u:%u:%u.%u %s forwarding stays off, a window of the bridge starts at 0",
                bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, kind);
            return OS_EDEVFAULT;
        }
    }
    return OS_EOK;
}

// Turns the bus mastering of one function off, and counts it in stopped when it was on.
// Returns OS_EDEVFAULT when the bit stays on.
static oserr_t
__TurnBusMasteringOff(
    _In_    const PciDevice_t* device,
    _InOut_ int*               stopped)
{
    uint16_t command;
    uint16_t disabled;
    uint16_t readback;

    PciCriticalSectionEnter();
    command = __ReadCommand(device);
    disabled = command & (uint16_t)~PCI_COMMAND_BUSMASTER;

    // A function that reads all ones does not answer, and does no DMA.
    if (command == PCI_COMMAND_READ_FAILED || command == disabled) {
        PciCriticalSectionLeave();
        return OS_EOK;
    }
    __WriteCommand(device, disabled);
    readback = __ReadCommand(device);
    PciCriticalSectionLeave();

    if (readback != PCI_COMMAND_READ_FAILED && (readback & PCI_COMMAND_BUSMASTER)) {
        ERROR("PCI %u:%u:%u.%u bus mastering can't be turned off, command 0x%x reads 0x%x after writing 0x%x",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, command, readback,
            disabled);
        return OS_EDEVFAULT;
    }
    (*stopped)++;
    return OS_EOK;
}

// Turns the bus mastering of every function behind a bridge off, except for bridges. A
// device that firmware left running would start to write to memory once the bridge
// passes its DMA on. Its driver turns the bit on again. stopped counts the functions that
// were changed. Ends with OS_EDEVFAULT at the first one that keeps the bit.
static oserr_t
__StopDmaBehind(
    _In_    const PciDevice_t* parent,
    _InOut_ int*               stopped)
{
    const PciDevice_t* device;
    oserr_t            status;

    foreach (element, &parent->Children) {
        device = element->value;
        status = device->IsBridge ? __StopDmaBehind(device, stopped) : __TurnBusMasteringOff(device, stopped);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

// Turns bits of the command register of a bridge on. When the bridge does not take them
// the old command is put back. Returns OS_EDEVFAULT then, and OS_EUNKNOWN when the old
// command can't be put back, which stops the host.
static oserr_t
__TurnBridgeOn(
    _In_ const PciDevice_t* bridge,
    _In_ uint16_t           bits,
    _In_ int                stopped)
{
    PciHost_t* host = bridge->Host;
    uint16_t   command;
    uint16_t   enabled;
    uint16_t   readback;
    uint16_t   restored;

    PciCriticalSectionEnter();
    command = __ReadCommand(bridge);
    enabled = command | bits;
    __WriteCommand(bridge, enabled);
    readback = __ReadCommand(bridge);
    if (readback == enabled) {
        PciCriticalSectionLeave();
        DEBUG("PCI %u:%u:%u.%u forwarding is on: command 0x%x is 0x%x, bus mastering turned off in %i function%s behind it",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, command, readback,
            stopped, stopped == 1 ? "" : "s");
        return OS_EOK;
    }

    __WriteCommand(bridge, command);
    restored = __ReadCommand(bridge);
    PciCriticalSectionLeave();
    ERROR("PCI %u:%u:%u.%u forwarding can't be turned on: command 0x%x reads 0x%x after writing 0x%x, and 0x%x now",
        host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function, command, readback, enabled, restored);
    if (restored != command) {
        ERROR("PCI %u:%u:%u.%u: the command register could not be restored, the host configuration is unknown and the "
            "host is blocked until teardown",
            host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
        __PciHostSetState(host, PciHostConfigurationUnknown, OS_ENOTSUPPORTED);
        return OS_EUNKNOWN;
    }
    return OS_EDEVFAULT;
}

// Lets one bridge pass on what works behind it. wanted holds the command bits for that.
// Each bit is decided alone. One that can't go on is left out with a line in the log, and
// the others still go on. Returns OS_EOK when the bridge passes something on, and
// OS_EDEVFAULT when it does not. OS_EUNKNOWN means that the host has stopped.
static oserr_t
__ForwardBridge(
    _In_ PciDevice_t* bridge,
    _In_ uint16_t     wanted)
{
    uint16_t command = __ReadCommand(bridge);
    uint16_t missing = wanted & (uint16_t)~command;
    int      stopped = 0;
    oserr_t  status;

    for (int io = 0; io < 2; io++) {
        uint16_t decoding = io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;

        if (!(missing & decoding)) {
            continue;
        }
        status = __PrepareForwarding(bridge, io);
        if (status == OS_EUNKNOWN) {
            return status;
        }
        if (status != OS_EOK) {
            missing &= (uint16_t)~decoding;
        }
    }

    // DMA to an address that firmware left in a device can damage memory. So the bridge
    // goes without bus mastering when a function behind it can't be stopped. Linux never
    // stops one.
    if (missing & PCI_COMMAND_BUSMASTER) {
        status = __StopDmaBehind(bridge, &stopped);
        if (status != OS_EOK) {
            ERROR("PCI %u:%u:%u.%u stays without bus mastering, a function behind the bridge keeps its own",
                bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
            missing &= (uint16_t)~PCI_COMMAND_BUSMASTER;
        }
    }

    // Nothing is written to a bridge that has all it needs. One that does not answer reads
    // all ones, so it counts as such a bridge.
    if (missing == 0) {
        return (command & wanted) != 0 ? OS_EOK : OS_EDEVFAULT;
    }
    return __TurnBridgeOn(bridge, missing, stopped);
}

oserr_t
PciBridgesForward(
    _In_ PciDevice_t* parent)
{
    PciDevice_t* device;
    uint16_t     wanted;
    oserr_t      status;

    foreach (element, &parent->Children) {
        device = element->value;
        if (!device->IsBridge) {
            continue;
        }

        wanted = (__HasWorkingBar(device, 0) ? PCI_COMMAND_MMIO : 0) | (__HasWorkingBar(device, 1) ? PCI_COMMAND_PORTIO : 0);
        if (wanted == 0) {
            continue;
        }

        // Without bus mastering a bridge drops the DMA and the message interrupts of the
        // devices behind it.
        status = __ForwardBridge(device, wanted | PCI_COMMAND_BUSMASTER);
        if (device->Host->Status.State == PciHostConfigurationUnknown) {
            return OS_EUNKNOWN;
        }

        // Nothing reaches the bridges behind one that passes nothing on.
        if (status == OS_EOK) {
            status = PciBridgesForward(device);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    return OS_EOK;
}
