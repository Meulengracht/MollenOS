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
 * Records what firmware set up on a PCI host, and logs which BARs it left
 * without an address that works (docs/pci-bar-assignment-design.md, "When a BAR
 * counts as missing"). See firmware-setup.h.
 *
 * This only reads and reports. PciAssignHostBars uses the record afterwards to
 * give the missing BARs an address (bar-assignment.c). The log is meant to be
 * read on a photo of a screen, so each line is short and names the function, the
 * size and the reason.
 */

//#define __TRACE

#include <bus/pci/config.h>
#include <bus/pci/device.h>
#include <bus/pci/firmware-setup.h>
#include <bus/pci/host-private.h>
#include <bus/pci/kept-out-ranges.h>
#include <os/syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// At most this many ranges to keep out of are logged for one host.
#define __MAX_LOGGED_RANGES 16

// Room for the reason of a warning, such as "not prefetchable in the
// prefetchable window of bridge 0:255:31.7".
#define __REASON_LENGTH 96

/**
 * Which BARs one pass over the host judges. The ones that answer already go
 * first, so that they keep an address that another BAR also holds.
 */
enum __DecodingPass {
    __DecodingPassOn,
    __DecodingPassOff
};

/**
 * Numbers for the summary line of a host.
 */
struct __SetupCounts {
    unsigned int Kept;
    unsigned int Missing;
    unsigned int Placed;
    unsigned int Refused;
    unsigned int LeftAlone;
    unsigned int Bridges;
    unsigned int OpenWindows;
    unsigned int OpenedWindows;
};

struct PciAddressRange
PciReadBridgeWindow(
    _In_ PciDevice_t*         bridge,
    _In_ enum PciBridgeWindow kind)
{
    struct PciAddressRange range;
    PciHost_t*             host = bridge->Host;
    uint32_t               value;

    PciCriticalSectionEnter();
    if (kind == PciBridgeWindowIo) {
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
            kind == PciBridgeWindowMemory ? PCI_BRIDGE_MEMORY_BASE_OFFSET : PCI_BRIDGE_PREFETCH_BASE_OFFSET
        );
        
        range.Base = (uint64_t)(value & PCI_BRIDGE_MEMORY_BASE_MASK) << PCI_BRIDGE_MEMORY_ADDRESS_SHIFT;
        range.Limit = (value & PCI_BRIDGE_MEMORY_LIMIT_MASK) | PCI_BRIDGE_MEMORY_LIMIT_LOW_BITS;
        
        if (kind == PciBridgeWindowPrefetchable &&
            (value & PCI_BRIDGE_MEMORY_TYPE_MASK) == PCI_BRIDGE_PREFETCH_TYPE_64BIT) {
            range.Base |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,
                bridge->Function, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET) << 32;
            range.Limit |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,
                bridge->Function, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET) << 32;
        } else if (value & PCI_BRIDGE_MEMORY_TYPE_MASK) {
            range = PCI_ADDRESS_RANGE_EMPTY;
        }
    }
    PciCriticalSectionLeave();
    return range;
}

PciDevice_t*
PciBridgeAbove(
    _In_ const PciDevice_t* device)
{
    PciDevice_t* parent = device->Parent;

    return parent != NULL && parent->Parent != NULL ? parent : NULL;
}

int
PciIsBridgeAbove(
    _In_ const PciDevice_t* bridge,
    _In_ const PciDevice_t* device)
{
    const PciDevice_t* above;

    for (above = PciBridgeAbove(device); above != NULL; above = PciBridgeAbove(above)) {
        if (above == bridge) {
            return 1;
        }
    }
    return 0;
}

// Counts the entries that the functions below parent need: three windows for
// each bridge, and one entry for each BAR.
static size_t
__CountEntries(
    _In_ const PciDevice_t* parent)
{
    const PciDevice_t* device;
    size_t             count = 0;

    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge) {
            count += PciBridgeWindowCount;
        }
        for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
            if (device->Resources.Bars[i].Size != 0) {
                count++;
            }
        }
        count += __CountEntries(device);
    }
    return count;
}

// Finds an earlier window that a bridge window overlaps. A bridge above passes
// this window on, so those two may share addresses, and so may the windows of
// one bridge.
static int
__WindowConflicts(
    _In_ const struct PciFirmwareSetup* setup,
    _In_ const struct PciSetupEntry*    window)
{
    const struct PciSetupEntry* other;

    for (size_t i = 0; i < setup->Count; i++) {
        other = &setup->Entries[i];
        if (other->Verdict == PciSetupKept && other->IsIo == window->IsIo && other->Device != window->Device &&
            !PciIsBridgeAbove(other->Device, window->Device) && __PciRangesOverlap(&other->Range, &window->Range)) {
            return 1;
        }
    }
    return 0;
}

// Records the windows of every bridge below parent, a bridge before the ones
// behind it.
static void
__RecordBridges(
    _In_    PciDevice_t*             parent,
    _InOut_ struct PciFirmwareSetup* setup)
{
    struct PciSetupEntry entry;
    PciDevice_t*         device;

    foreach (element, &parent->Children) {
        device = element->value;
        for (unsigned int i = 0; device->IsBridge && i < PciBridgeWindowCount; i++) {
            entry = (struct PciSetupEntry) {
                .Device = device,
                .Window = i,
                .IsIo = i == PciBridgeWindowIo,
                .Verdict = PciSetupKept,
                .Range = PciReadBridgeWindow(device, i),
                .OldRange = PCI_ADDRESS_RANGE_EMPTY
            };

            // The registers read 0 when nobody set them, which looks like a
            // window at 0. Linux takes it as closed on a PC too
            // (pcibios_allocate_bridge_resources, arch/x86/pci/i386.c).
            if (__PciRangeIsEmpty(&entry.Range) || entry.Range.Base == 0) {
                entry.Verdict = PciSetupClosed;
                entry.Range = PCI_ADDRESS_RANGE_EMPTY;
            } else if (__WindowConflicts(setup, &entry)) {
                entry.Verdict = PciSetupConflict;
            }

            TRACE("pci: bridge %u:%u:%u.%u window %u is 0x%llx-0x%llx, verdict %u",
                device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, i,
                (unsigned long long)entry.Range.Base, (unsigned long long)entry.Range.Limit, entry.Verdict);
            setup->Entries[setup->Count++] = entry;
        }
        __RecordBridges(device, setup);
    }
}

struct PciAddressRange
PciRecordedWindow(
    _In_ const struct PciFirmwareSetup* setup,
    _In_ const PciDevice_t*             bridge,
    _In_ enum PciBridgeWindow           kind)
{
    for (size_t i = 0; i < setup->Count; i++) {
        if (setup->Entries[i].Device == bridge && setup->Entries[i].Window == kind) {
            return setup->Entries[i].Range;
        }
    }
    return PCI_ADDRESS_RANGE_EMPTY;
}

struct PciSetupEntry*
PciRecordedWindowEntry(
    _In_ struct PciFirmwareSetup* setup,
    _In_ const PciDevice_t*       bridge,
    _In_ enum PciBridgeWindow     kind)
{
    for (size_t i = 0; i < setup->Count; i++) {
        if (setup->Entries[i].Device == bridge && setup->Entries[i].Window == kind) {
            return &setup->Entries[i];
        }
    }
    return NULL;
}

void
PciDescribeWindow(
    _In_  const struct PciSetupEntry* entry,
    _Out_ struct PciBar*              bar)
{
    memset(bar, 0, sizeof(*bar));
    bar->Size = entry->Size;
    bar->Space = PciAddressMemory32;
    if (entry->Window == PciBridgeWindowPrefetchable) {
        bar->Attributes = PCI_BAR_MEMORY_PREFETCHABLE;
        if (entry->Width == PciPrefetch64Bit) {
            bar->Space = PciAddressMemory64;
        }
    }
}

struct PciSetupEntry*
PciRecordedBar(
    _In_ struct PciFirmwareSetup* setup,
    _In_ const PciDevice_t*       device,
    _In_ unsigned int             index)
{
    struct PciSetupEntry* entry;

    for (size_t i = 0; i < setup->Count; i++) {
        entry = &setup->Entries[i];
        if (entry->Device == device && entry->Window == PciBridgeWindowCount && entry->Bar == index) {
            return entry;
        }
    }
    return NULL;
}

int
PciBridgePassesEverything(
    _In_ const PciDevice_t* bridge)
{
    return bridge->Header->Interface == PCI_BRIDGE_INTERFACE_SUBTRACTIVE;
}

// Checks a BAR against the windows of the host. PciProbeBars has compared the
// two already. This finds out why they did not match. Returns 0 with the reason
// when the BAR is outside.
static int
__FitsHost(
    _In_  const PciDevice_t*            device,
    _In_  const struct PciBar*          bar,
    _In_  const struct PciAddressRange* range,
    _Out_ char                          reason[__REASON_LENGTH])
{
    const struct PciHostResources* resources = &device->Host->Resources;
    const struct PciAddressWindow* window;
    struct PciAddressRange         leftOut;
    uint64_t                       address;
    oserr_t                        status;

    if (bar->State == PciBarAssigned) {
        return 1;
    }

    status = __PciTranslateWindow(resources->Windows, resources->Count, bar->Space, bar->Attributes,
        bar->BusAddress, bar->Size, &address);
    if (status == OS_ENOTSUPPORTED) {
        snprintf(reason, __REASON_LENGTH, "not prefetchable in a prefetchable host window");
        return 0;
    }

    for (size_t i = 0; i < resources->LeftOutCount; i++) {
        window = &resources->LeftOut[i];
        leftOut = (struct PciAddressRange){ window->BusBase, window->BusBase + window->Length - 1 };
        if ((window->Space == PciAddressIo) == (bar->Space == PciAddressIo) && __PciRangesOverlap(&leftOut, range)) {
            snprintf(reason, __REASON_LENGTH, "in a host window that was left out");
            return 0;
        }
    }
    snprintf(reason, __REASON_LENGTH, "outside the host windows");
    return 0;
}

// Checks that every bridge above a BAR passes its whole range on. Returns 0 with
// the reason when one does not.
static int
__FitsBridges(
    _In_  const struct PciFirmwareSetup* setup,
    _In_  const PciDevice_t*             device,
    _In_  const struct PciBar*           bar,
    _In_  const struct PciAddressRange*  range,
    _Out_ char                           reason[__REASON_LENGTH])
{
    struct PciAddressRange window;
    const PciDevice_t*     bridge;
    int                    io = bar->Space == PciAddressIo;

    for (bridge = PciBridgeAbove(device); bridge != NULL; bridge = PciBridgeAbove(bridge)) {
        window = PciRecordedWindow(setup, bridge, io ? PciBridgeWindowIo : PciBridgeWindowMemory);
        if (__PciRangeContains(&window, range)) {
            continue;
        }

        window = PciRecordedWindow(setup, bridge, PciBridgeWindowPrefetchable);
        if (!io && __PciRangeContains(&window, range)) {
            if (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) {
                continue;
            }
            snprintf(reason, __REASON_LENGTH, "not prefetchable in the prefetchable window of bridge %u:%u:%u.%u",
                bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
            return 0;
        }

        if (!PciBridgePassesEverything(bridge)) {
            snprintf(reason, __REASON_LENGTH, "bridge %u:%u:%u.%u does not pass it on",
                bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
            return 0;
        }
    }
    return 1;
}

// Checks that nothing recorded before a BAR uses a part of its range. The
// windows of the bridges above it hold the range on purpose. A window in
// conflict does not count, as an earlier window has the shared addresses.
static int
__IsFree(
    _In_  const struct PciFirmwareSetup* setup,
    _In_  const PciDevice_t*             device,
    _In_  int                            io,
    _In_  const struct PciAddressRange*  range,
    _Out_ char                           reason[__REASON_LENGTH])
{
    const struct PciSetupEntry* entry;
    const PciDevice_t*          other;

    for (size_t i = 0; i < setup->Count; i++) {
        entry = &setup->Entries[i];
        other = entry->Device;
        if (entry->IsIo != io || entry->Verdict == PciSetupConflict || !__PciRangesOverlap(&entry->Range, range)) {
            continue;
        }

        if (entry->Window == PciBridgeWindowCount) {
            snprintf(reason, __REASON_LENGTH, "overlaps BAR%u of %u:%u:%u.%u", entry->Bar,
                other->Host->Identification.Segment, other->Bus, other->Slot, other->Function);
            return 0;
        }
        if (!PciIsBridgeAbove(other, device)) {
            snprintf(reason, __REASON_LENGTH, "overlaps a window of bridge %u:%u:%u.%u",
                other->Host->Identification.Segment, other->Bus, other->Slot, other->Function);
            return 0;
        }
    }
    return 1;
}

PciDevice_t*
PciClosedBridgeAbove(
    _In_ const struct PciFirmwareSetup* setup,
    _In_ const PciDevice_t*             device,
    _In_ const struct PciBar*           bar)
{
    struct PciAddressRange window;
    PciDevice_t*           bridge;
    int                    io = bar->Space == PciAddressIo;

    for (bridge = PciBridgeAbove(device); bridge != NULL; bridge = PciBridgeAbove(bridge)) {
        window = PciRecordedWindow(setup, bridge, io ? PciBridgeWindowIo : PciBridgeWindowMemory);
        if (__PciRangeIsEmpty(&window) && !io && (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE)) {
            window = PciRecordedWindow(setup, bridge, PciBridgeWindowPrefetchable);
        }
        if (__PciRangeIsEmpty(&window) && !PciBridgePassesEverything(bridge)) {
            return bridge;
        }
    }
    return NULL;
}

// Describes a BAR that reads 0.
static void
__DescribeUnassigned(
    _In_  const struct PciFirmwareSetup* setup,
    _In_  const PciDevice_t*             device,
    _In_  const struct PciBar*           bar,
    _Out_ char                           reason[__REASON_LENGTH])
{
    const PciDevice_t* bridge = PciClosedBridgeAbove(setup, device, bar);

    if (bridge != NULL) {
        snprintf(reason, __REASON_LENGTH, "not assigned, bridge %u:%u:%u.%u is closed",
            bridge->Host->Identification.Segment, bridge->Bus, bridge->Slot, bridge->Function);
    } else {
        snprintf(reason, __REASON_LENGTH, "not assigned");
    }
}

// Tells whether a BAR belongs to an IDE channel that uses the fixed ports of a
// PC. Its BARs are not used then and can hold anything. BAR0 and BAR1 belong to
// the first channel, BAR2 and BAR3 to the second.
static int
__IsUnusedIdeBar(
    _In_ const PciNativeHeader_t* header,
    _In_ unsigned int             index)
{
    if (header->Class != PCI_CLASS_STORAGE || header->Subclass != PCI_STORAGE_SUBCLASS_IDE || index > 3) {
        return 0;
    }
    return (header->Interface & (index < 2 ? PCI_IDE_PRIMARY_NATIVE_MODE : PCI_IDE_SECONDARY_NATIVE_MODE)) == 0;
}

// Tells whether a function keeps its BARs whatever they hold. Linux leaves the
// same functions out of assignment (__dev_sort_resources in
// drivers/pci/setup-bus.c).
static int
__IsLeftAlone(
    _In_ const PciNativeHeader_t* header,
    _In_ uint16_t                 command)
{
    if (header->Class == PCI_CLASS_NONE && header->Subclass == 0) {
        return 1;
    }
    if (header->Class == PCI_CLASS_BRIDGE && header->Subclass == PCI_BRIDGE_SUBCLASS_HOST) {
        return 1;
    }
    return header->Class == PCI_CLASS_PERIPHERAL && header->Subclass == PCI_PERIPHERAL_SUBCLASS_PIC &&
        (command & (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)) != 0;
}

const char*
PciBarKindName(
    _In_ const struct PciBar* bar)
{
    int prefetchable = (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) != 0;

    if (bar->Space == PciAddressIo) {
        return "I/O";
    }
    if (bar->Space == PciAddressMemory64) {
        return prefetchable ? "memory64 prefetchable" : "memory64";
    }
    return prefetchable ? "memory prefetchable" : "memory";
}

// Judges one BAR and adds it to the record. command is the command register of
// the function.
static void
__RecordBar(
    _In_    PciDevice_t*             device,
    _In_    unsigned int             index,
    _In_    uint16_t                 command,
    _InOut_ struct PciFirmwareSetup* setup)
{
    const struct PciBar*   bar = &device->Resources.Bars[index];
    struct PciAddressRange range = { bar->BusAddress, bar->BusAddress + bar->Size - 1 };
    struct PciSetupEntry   entry = {
        .Device = device,
        .Window = PciBridgeWindowCount,
        .Bar = index,
        .IsIo = bar->Space == PciAddressIo,
        .Verdict = PciSetupKept,
        .Range = PCI_ADDRESS_RANGE_EMPTY,
        .OldRange = PCI_ADDRESS_RANGE_EMPTY
    };
    int                    decodes = (command & (entry.IsIo ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO)) != 0;
    int                    canPlace = setup->Placing == PciPlacingPossible;
    char                   reason[__REASON_LENGTH] = { 0 };

    if (bar->State == PciBarInvalid || __IsUnusedIdeBar(device->Header, index)) {
        // An invalid BAR has a warning from the scan. Neither kind holds an
        // address that means anything.
        entry.Verdict = PciSetupLeftAlone;
    } else if (__IsLeftAlone(device->Header, command)) {
        // It still answers at its address when its decoding is on.
        entry.Verdict = PciSetupLeftAlone;
        if (decodes && bar->State != PciBarUnassigned) {
            entry.Range = range;
        }
    } else if (bar->State == PciBarUnassigned) {
        __DescribeUnassigned(setup, device, bar, reason);
        entry.Verdict = PciSetupMissing;
    } else if (!__FitsHost(device, bar, &range, reason) || !__FitsBridges(setup, device, bar, &range, reason) ||
               !__IsFree(setup, device, entry.IsIo, &range, reason)) {
        entry.Verdict = PciSetupMissing;
    } else {
        entry.Range = range;
    }

    // The screen may use the memory of a display function that decodes, so such a
    // BAR is not moved, and its range stays in use.
    if (entry.Verdict == PciSetupMissing && device->Header->Class == PCI_CLASS_VIDEO && !entry.IsIo && decodes &&
        bar->State != PciBarUnassigned) {
        entry.Verdict = PciSetupStays;
        entry.Range = range;
    }
    if (entry.Verdict == PciSetupMissing && decodes) {
        entry.OldRange = range;
    }

    // A BAR that can get an address has another line that says what became of it,
    // so this one is no warning.
    if (entry.Verdict == PciSetupMissing && canPlace) {
        DEBUG("PCI %u:%u:%u.%u BAR%u is missing: %s size 0x%llx at 0x%llx, %s",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
            PciBarKindName(bar), (unsigned long long)bar->Size, (unsigned long long)bar->BusAddress, reason);
    } else if (entry.Verdict == PciSetupMissing || entry.Verdict == PciSetupStays) {
        WARNING("PCI %u:%u:%u.%u BAR%u is missing: %s size 0x%llx at 0x%llx, %s%s",
            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, index,
            PciBarKindName(bar), (unsigned long long)bar->Size, (unsigned long long)bar->BusAddress, reason,
            entry.Verdict == PciSetupStays ? ", display, stays" : "");
    }
    setup->Entries[setup->Count++] = entry;
}

// Judges the BARs below parent that belong to this pass. A function comes before
// the functions behind it, as in Linux (pcibios_allocate_resources,
// arch/x86/pci/i386.c). The two kinds of decoding have a bit each, so one
// function can have BARs in both passes.
static void
__RecordBars(
    _In_    PciDevice_t*             parent,
    _In_    enum __DecodingPass      pass,
    _InOut_ struct PciFirmwareSetup* setup)
{
    const struct PciBar* bar;
    PciDevice_t*         device;
    uint16_t             command;
    uint16_t             decoding;

    foreach (element, &parent->Children) {
        device = element->value;

        // The scan saved this register too, but AML may have changed it since.
        command = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);
        for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
            bar = &device->Resources.Bars[i];
            decoding = bar->Space == PciAddressIo ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;
            if (bar->Size != 0 && ((command & decoding) != 0) == (pass == __DecodingPassOn)) {
                __RecordBar(device, i, command, setup);
            }
        }
        __RecordBars(device, pass, setup);
    }
}

int
PciUsedRangeGet(
    _In_  const PciHost_t*               host,
    _In_  const struct PciAddressWindow* window,
    _In_  size_t                         index,
    _Out_ struct PciAddressRange*        rangeOut,
    _Out_ const struct PciSetupEntry**   entryOut)
{
    const struct PciFirmwareSetup* setup = host->FirmwareSetup;
    const struct PciKeptOutRange*  keptOut;
    const struct PciSetupEntry*    entry;

    *rangeOut = PCI_ADDRESS_RANGE_EMPTY;
    *entryOut = NULL;
    if (index < setup->Count) {
        entry = &setup->Entries[index];
        *entryOut = entry;
        if (entry->IsIo == (window->Space == PciAddressIo)) {
            // Only a missing BAR has an old range, and it holds no other one.
            *rangeOut = __PciRangeIsEmpty(&entry->OldRange) ? entry->Range : entry->OldRange;
        }
        return 1;
    }

    keptOut = PciKeptOutRangeGet(index - setup->Count);
    if (keptOut == NULL) {
        return 0;
    }
    if (PciKeptOutRangeMatch(host, window, keptOut, &rangeOut->Base, &rangeOut->Limit) != PciKeptOutBlocks) {
        *rangeOut = PCI_ADDRESS_RANGE_EMPTY;
    }
    return 1;
}

// Tells whether something uses an address of a window: a range that firmware
// placed, or one that must be kept out of. limit receives the end of the first
// such range that is found. The address after it can be in use as well. When the
// address is free, 0 is returned, and next receives the first used address above
// it, or 0 when there is none.
static int
__IsUsed(
    _In_  const PciHost_t*               host,
    _In_  const struct PciAddressWindow* window,
    _In_  uint64_t                       address,
    _Out_ uint64_t*                      limit,
    _Out_ uint64_t*                      next)
{
    const struct PciSetupEntry* entry;
    struct PciAddressRange      range;

    *next = 0;
    for (size_t i = 0; PciUsedRangeGet(host, window, i, &range, &entry); i++) {
        if (__PciRangeIsEmpty(&range)) {
            continue;
        }
        if (range.Base <= address && range.Limit >= address) {
            *limit = range.Limit;
            return 1;
        }
        if (range.Base > address && (*next == 0 || range.Base < *next)) {
            *next = range.Base;
        }
    }
    return 0;
}

// Logs one window of the host with its largest free range. That tells whether a
// missing BAR would find room.
static void
__LogWindow(
    _In_ const PciHost_t*               host,
    _In_ const struct PciAddressWindow* window)
{
    uint64_t windowLimit = window->BusBase + window->Length - 1;
    uint64_t address = window->BusBase;
    uint64_t gapBase = 0;
    uint64_t gapLength = 0;
    uint64_t limit;
    uint64_t next;
    uint64_t gapLimit;
    char     gap[64];

    while (address <= windowLimit) {
        gapLimit = windowLimit;
        if (__IsUsed(host, window, address, &limit, &next)) {
            if (limit >= windowLimit) {
                break;
            }
            address = limit + 1;
            continue;
        }

        if (next != 0 && next <= windowLimit) {
            gapLimit = next - 1;
        }
        // The whole 64-bit range counts one byte less, as its size does not fit.
        if (gapLimit - address >= gapLength) {
            gapBase = address;
            gapLength = gapLimit - address == UINT64_MAX ? UINT64_MAX : gapLimit - address + 1;
        }
        if (gapLimit == windowLimit) {
            break;
        }
        address = gapLimit + 1;
    }

    if (gapLength == 0) {
        snprintf(&gap[0], sizeof(gap), "full");
    } else {
        snprintf(&gap[0], sizeof(gap), "largest gap 0x%llx at 0x%llx", (unsigned long long)gapLength,
            (unsigned long long)gapBase);
    }
    DEBUG("pci %u:%02x-%02x: window %s 0x%llx-0x%llx%s%s, %s",
        host->Identification.Segment, host->Identification.BusStart, host->Identification.BusEnd,
        window->Space == PciAddressIo ? "I/O" : "memory",
        (unsigned long long)window->BusBase, (unsigned long long)windowLimit,
        (window->Attributes & PCI_WINDOW_PREFETCHABLE) ? ", prefetchable" : "",
        (window->Attributes & PCI_WINDOW_KEEP_ONLY) ? ", nothing new" : "", &gap[0]);
}

// Logs the ranges to keep out of that touch a window of the host, in CPU
// addresses. A range can cover one window and lie in a part of another one. It
// blocks addresses then, so it is only called ignored when it blocks no window.
static void
__LogKeptOutRanges(
    _In_ const PciHost_t* host)
{
    const struct PciKeptOutRange* range;
    enum PciKeptOutMatch          match;
    enum PciKeptOutMatch          found;
    unsigned int                  count = 0;
    uint64_t                      base;
    uint64_t                      limit;

    for (size_t i = 0; (range = PciKeptOutRangeGet(i)) != NULL; i++) {
        found = PciKeptOutOutside;
        for (size_t j = 0; j < host->Resources.Count; j++) {
            match = PciKeptOutRangeMatch(host, &host->Resources.Windows[j], range, &base, &limit);
            if (match == PciKeptOutBlocks || (match == PciKeptOutIgnored && found == PciKeptOutOutside)) {
                found = match;
            }
        }
        if (found == PciKeptOutOutside || count++ >= __MAX_LOGGED_RANGES) {
            continue;
        }

        DEBUG("pci %u:%02x-%02x: keep out of %s0x%llx-0x%llx (%s)%s",
            host->Identification.Segment, host->Identification.BusStart, host->Identification.BusEnd,
            range->IsPort ? "ports " : "", (unsigned long long)range->Base, (unsigned long long)range->Limit,
            PciKeptOutSourceName(range->Source),
            found == PciKeptOutIgnored ? ", covers the window, ignored" : "");
    }

    if (count > __MAX_LOGGED_RANGES) {
        DEBUG("pci %u:%02x-%02x: keep out of %u more ranges",
            host->Identification.Segment, host->Identification.BusStart, host->Identification.BusEnd,
            count - __MAX_LOGGED_RANGES);
    }
}

void
PciFirmwareSetupLogSummary(
    _In_ const PciHost_t* host)
{
    const struct PciFirmwareSetup* setup = host->FirmwareSetup;
    const struct PciSetupEntry*    entry;
    struct __SetupCounts           counts = { 0 };
    const char*                    placing = "new addresses possible";

    for (size_t i = 0; i < setup->Count; i++) {
        entry = &setup->Entries[i];
        switch (entry->Verdict) {
            case PciSetupKept:
                counts.Kept += entry->Window == PciBridgeWindowCount;
                break;
            case PciSetupPlaced:
                // It was missing before. The count of missing BARs says how
                // many firmware left, so it includes the placed and the
                // refused ones.
                counts.Placed++;
                counts.Missing++;
                break;
            case PciSetupRefused:
                counts.Refused++;
                counts.Missing++;
                break;
            case PciSetupMissing:
            case PciSetupStays:
                counts.Missing++;
                break;
            case PciSetupLeftAlone:
                counts.LeftAlone++;
                break;
            case PciSetupOpened:
                counts.OpenedWindows++;
                break;
            case PciSetupClosed:
            case PciSetupConflict:
                break;
        }
        if (entry->Window != PciBridgeWindowCount) {
            counts.Bridges += entry->Window == PciBridgeWindowIo;
            counts.OpenWindows += entry->Verdict != PciSetupClosed;
        }
    }

    if (setup->Placing == PciPlacingWindowLeftOut) {
        placing = "no new addresses, a window was left out";
    } else if (setup->Placing == PciPlacingRangesUnknown) {
        placing = "no new addresses, ranges to keep out of are not known";
    } else if (setup->Placing == PciPlacingNoWindow) {
        placing = "no new addresses, the host has no window";
    }

    DEBUG("pci %u:%02x-%02x: %u BARs kept, %u missing, %u placed, %u refused, %u left alone, %u bridges, "
        "%u of %u bridge windows open, %u opened, %s",
        host->Identification.Segment, host->Identification.BusStart, host->Identification.BusEnd,
        counts.Kept, counts.Missing, counts.Placed, counts.Refused, counts.LeftAlone, counts.Bridges,
        counts.OpenWindows, counts.Bridges * PciBridgeWindowCount, counts.OpenedWindows, placing);
}

int
PciFirmwareSetupRecord(
    _In_ PciDevice_t* root)
{
    PciHost_t*               host = root->Host;
    struct PciFirmwareSetup* setup;
    enum PciKeptOutState     keptOut;

    if ((host->Resources.Policy != PciHostWindowsFixed && host->Resources.Policy != PciHostWindowsKeepAndFill) ||
        host->FirmwareSetupState != PciFirmwareSetupNotRecorded) {
        return 0;
    }

    // Every entry is counted first, so the passes never run out of memory.
    setup = calloc(1, sizeof(struct PciFirmwareSetup) + __CountEntries(root) * sizeof(struct PciSetupEntry));
    if (setup == NULL) {
        ERROR("pci %u:%02x-%02x: no memory to record the firmware setup",
            host->Identification.Segment, host->Identification.BusStart, host->Identification.BusEnd);
        host->FirmwareSetupState = PciFirmwareSetupFailed;
        return 0;
    }

    // The list waits for the AML thread, so it is built before the first
    // critical section.
    keptOut = PciKeptOutRangesLoad();
    if (host->Resources.Policy != PciHostWindowsKeepAndFill) {
        setup->Placing = PciPlacingWindowLeftOut;
    } else if (keptOut != PciKeptOutComplete) {
        setup->Placing = PciPlacingRangesUnknown;
    } else if (host->Resources.Count == 0) {
        setup->Placing = PciPlacingNoWindow;
    } else {
        setup->Placing = PciPlacingPossible;
    }

    __RecordBridges(root, setup);
    __RecordBars(root, __DecodingPassOn, setup);
    __RecordBars(root, __DecodingPassOff, setup);
    host->FirmwareSetup = setup;
    host->FirmwareSetupState = PciFirmwareSetupRecorded;

    __LogKeptOutRanges(host);
    for (size_t i = 0; i < host->Resources.Count; i++) {
        __LogWindow(host, &host->Resources.Windows[i]);
    }
    return 1;
}
