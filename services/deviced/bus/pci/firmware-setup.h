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
 * The PCI setup that firmware left behind: which bridge windows are open and
 * which BARs have an address that works. firmware-setup.c records it. The
 * placement of the missing BARs (bar-placement.h) reads the record and keeps it
 * up to date.
 */

#ifndef __DEVICED_BUS_PCI_FIRMWARE_SETUP_H__
#define __DEVICED_BUS_PCI_FIRMWARE_SETUP_H__

#include <os/osdefs.h>

struct PciAddressWindow;
struct PciBar;
struct PciHost;
struct PciDevice;

/**
 * A range of bus addresses. Limit is the last address in it.
 */
struct PciAddressRange {
    uint64_t Base;
    uint64_t Limit;
};

// A range whose base lies above its limit holds no addresses.
#define PCI_ADDRESS_RANGE_EMPTY ((struct PciAddressRange){ .Base = 1, .Limit = 0 })

static inline int
__PciRangeIsEmpty(
    _In_ const struct PciAddressRange* range)
{
    return range->Base > range->Limit;
}

static inline int
__PciRangeContains(
    _In_ const struct PciAddressRange* outer,
    _In_ const struct PciAddressRange* inner)
{
    return !__PciRangeIsEmpty(outer) && inner->Base >= outer->Base && inner->Limit <= outer->Limit;
}

static inline int
__PciRangesOverlap(
    _In_ const struct PciAddressRange* first,
    _In_ const struct PciAddressRange* second)
{
    return !__PciRangeIsEmpty(first) && !__PciRangeIsEmpty(second) &&
        first->Base <= second->Limit && second->Base <= first->Limit;
}

// The three forwarding windows of a PCI-to-PCI bridge.
enum PciBridgeWindow {
    PciBridgeWindowIo = 0,
    PciBridgeWindowMemory = 1,
    PciBridgeWindowPrefetchable = 2,
    PciBridgeWindowCount
};

/**
 * What firmware left in one BAR or one bridge window.
 */
enum PciSetupVerdict {
    // It has an address that works, and it keeps it.
    PciSetupKept,
    // A BAR without an address that works.
    PciSetupMissing,
    // A BAR without an address that works, which stays as it is. Either a display
    // function answers at it and the screen may use that memory, or it found no
    // place and something else needs the decoding of its function.
    PciSetupStays,
    // A BAR that was missing and got a new address.
    PciSetupPlaced,
    // A BAR that was missing and got none. The decoding of its kind is off for the
    // whole function.
    PciSetupRefused,
    // A BAR that is neither moved nor refused, whatever it holds: the unused
    // BARs of an IDE controller, a host bridge, a function without a class or a
    // running interrupt controller.
    PciSetupLeftAlone,
    // A bridge window that passes nothing on.
    PciSetupClosed,
    // A bridge window that was closed and that deviced has opened.
    PciSetupOpened,
    // A bridge window that overlaps one recorded before it.
    PciSetupConflict
};

/**
 * What is known about the prefetchable window of a bridge. Its registers read 0 when
 * the bridge has no such window, but also when nobody has set a 32-bit one. So it is
 * tested before the first use (bridge-windows.c).
 */
enum PciPrefetchWidth {
    PciPrefetchNotTested,
    // The bridge has no such window, or one of an unknown kind.
    PciPrefetchNone,
    // The window ends below 4 GiB.
    PciPrefetch32Bit,
    PciPrefetch64Bit
};

/**
 * Why a missing BAR has not been placed, or why a closed bridge window that a BAR
 * needs has not been opened.
 */
enum PciPlacementFailure {
    // It was not tried yet, or it was placed.
    PciPlacementNotFailed,
    // No address was free. It is tried again when another BAR has moved away.
    PciPlacementNoAddress,
    // The registers did not take the address. It is not tried again.
    PciPlacementNotWritten,
    // The kernel refused the new address when the BAR was registered.
    PciPlacementNotRegistered,
    // The command register of the function kept its decoding on. No BAR of the
    // function is written or refused after that.
    PciPlacementStuckCommand
};

/**
 * One BAR or one bridge window of the record.
 *
 * Window is PciBridgeWindowCount for a BAR. Bar is only valid for a BAR. Range
 * holds the bus addresses that are in use. It is empty when none are, for
 * example for a missing BAR. OldRange is only set for a missing BAR whose
 * function decodes. The BAR still answers there until it is moved or refused, so
 * no other BAR may be placed over it before that. Failure is only used for a missing BAR
 * and for a closed window.
 *
 * Size, Alignment and Width are only used for a window. Size and Alignment say what a
 * closed window must hold for the missing BARs behind it. Alignment is 0 when no BAR
 * needs the window. Width is only valid for a prefetchable window.
 */
struct PciSetupEntry {
    struct PciDevice*        Device;
    enum PciBridgeWindow     Window;
    unsigned int             Bar;
    int                      IsIo;
    enum PciSetupVerdict     Verdict;
    struct PciAddressRange   Range;
    struct PciAddressRange   OldRange;
    enum PciPlacementFailure Failure;
    uint64_t                 Size;
    uint64_t                 Alignment;
    enum PciPrefetchWidth    Width;
};

/**
 * Whether the missing BARs of a host may get new addresses. When they may not, the
 * fault is in the description of the host, so no function is refused either.
 */
enum PciPlacing {
    PciPlacingPossible,
    // The host lost a window, so its policy is PciHostWindowsFixed.
    PciPlacingWindowLeftOut,
    // Some ranges to keep out of could not be read.
    PciPlacingRangesUnknown,
    // Firmware names no window for the host.
    PciPlacingNoWindow
};

/**
 * The record of one host. The bridge windows come first, a bridge before the
 * bridges behind it. The BARs follow in the order in which they were judged.
 */
struct PciFirmwareSetup {
    enum PciPlacing      Placing;
    size_t               Count;
    struct PciSetupEntry Entries[];
};

/**
 * Whether the setup of a host was recorded. It is only tried once, so that a
 * retry of the publication does not log everything again.
 */
enum PciFirmwareSetupState {
    PciFirmwareSetupNotRecorded = 0,
    PciFirmwareSetupRecorded,
    PciFirmwareSetupFailed
};

/**
 * @brief Reads one forwarding window of a bridge.
 *
 * All registers of the window are read in one PCI critical section, so that AML
 * can't change one half between two reads. The caller must not hold the
 * section.
 *
 * @param bridge The bridge.
 * @param kind   The window to read.
 * @return The range of bus addresses that the registers hold. It is empty when
 *         the base lies above the limit or the address type is unknown. A window
 *         of a bridge that was never set up reads as a range that starts at 0.
 */
__EXTERN struct PciAddressRange
PciReadBridgeWindow(
    _In_ struct PciDevice*    bridge,
    _In_ enum PciBridgeWindow kind);

/**
 * @brief Gets the bridge that leads to the bus of a function.
 *
 * @param device The function.
 * @return The bridge, or NULL when the function is on the root bus.
 */
__EXTERN struct PciDevice*
PciBridgeAbove(
    _In_ const struct PciDevice* device);

/**
 * @brief Tells whether a request to a function passes a bridge. A bridge is not
 * above itself.
 *
 * @param bridge The bridge.
 * @param device The function.
 * @return Nonzero when the bridge is on the path from the root bus.
 */
__EXTERN int
PciIsBridgeAbove(
    _In_ const struct PciDevice* bridge,
    _In_ const struct PciDevice* device);

/**
 * @brief Tells whether a bridge also passes on what its windows don't cover. The
 * programming interface of its class says so (subtractive decode).
 *
 * @param bridge The bridge.
 * @return Nonzero for such a bridge.
 */
__EXTERN int
PciBridgePassesEverything(
    _In_ const struct PciDevice* bridge);

/**
 * @brief Gets the recorded range of a bridge window.
 *
 * @param setup  The record of the host.
 * @param bridge The bridge.
 * @param kind   The window.
 * @return The bus addresses that the window passes on. Empty for a closed one.
 */
__EXTERN struct PciAddressRange
PciRecordedWindow(
    _In_ const struct PciFirmwareSetup* setup,
    _In_ const struct PciDevice*        bridge,
    _In_ enum PciBridgeWindow           kind);

/**
 * @brief Finds the record of a bridge window.
 *
 * @param setup  The record of the host.
 * @param bridge The bridge.
 * @param kind   The window.
 * @return The entry, or NULL when the function is no bridge.
 */
__EXTERN struct PciSetupEntry*
PciRecordedWindowEntry(
    _In_ struct PciFirmwareSetup* setup,
    _In_ const struct PciDevice*  bridge,
    _In_ enum PciBridgeWindow     kind);

/**
 * @brief Describes a memory window of a bridge as a BAR of that bridge, so that the
 * search for an address and the log treat both the same way. Only the size, the
 * address space and the attributes are filled in.
 *
 * @param entry The entry of the window. The width of a prefetchable window must be
 *              known.
 * @param bar   Receives the description.
 */
__EXTERN void
PciDescribeWindow(
    _In_  const struct PciSetupEntry* entry,
    _Out_ struct PciBar*              bar);

/**
 * @brief Finds the nearest bridge above a function that has no open window for a
 * BAR. Such a BAR can't get an address before the window is opened.
 *
 * @param setup  The record of the host.
 * @param device The function.
 * @param bar    The BAR.
 * @return The bridge, or NULL when every bridge has an open window for the BAR.
 */
__EXTERN struct PciDevice*
PciClosedBridgeAbove(
    _In_ const struct PciFirmwareSetup* setup,
    _In_ const struct PciDevice*        device,
    _In_ const struct PciBar*           bar);

/**
 * @brief Finds the record of a BAR.
 *
 * @param setup  The record of the host.
 * @param device The function.
 * @param index  The number of the BAR.
 * @return The entry, or NULL when the function has no such BAR.
 */
__EXTERN struct PciSetupEntry*
PciRecordedBar(
    _In_ struct PciFirmwareSetup* setup,
    _In_ const struct PciDevice*  device,
    _In_ unsigned int             index);

/**
 * @brief Gets the name of the kind of a BAR for the log, such as "memory64
 * prefetchable".
 *
 * @param bar The BAR.
 * @return The name.
 */
__EXTERN const char*
PciBarKindName(
    _In_ const struct PciBar* bar);

/**
 * @brief Lists the ranges that a kind of address is used for on a host: the
 * record first, then the ranges to keep out of that block a part of the window.
 * The host must have a record.
 *
 * @param host     The host.
 * @param window   A window of the host. Its kind, I/O or memory, picks the ranges.
 * @param index    The range, counted from 0.
 * @param rangeOut Receives the bus addresses. Empty when this index has none for
 *                 the window.
 * @param entryOut Receives the entry of the record, or NULL for a range to keep
 *                 out of.
 * @return Zero after the last range.
 */
__EXTERN int
PciUsedRangeGet(
    _In_  const struct PciHost*          host,
    _In_  const struct PciAddressWindow* window,
    _In_  size_t                         index,
    _Out_ struct PciAddressRange*        rangeOut,
    _Out_ const struct PciSetupEntry**   entryOut);

/**
 * @brief Records and logs what firmware set up on an ACPI host. Nothing is
 * written to configuration space, and no BAR description changes.
 *
 * Call it when the host is scanned and every PCI root is known. Hosts without
 * ACPI windows are left out, as firmware sets up nothing there. The setup is
 * recorded once per host. Later calls do nothing, also after a failure.
 *
 * The bridge windows are recorded first, then the BARs of functions whose
 * decoding is on, then the other BARs. So when two BARs hold the same address,
 * the one that firmware uses counts. A BAR has no usable address when it reads
 * 0, lies outside a window of the host or of a bridge above it, is not
 * prefetchable but lies in a prefetchable window, or overlaps something that was
 * recorded before it. Each such BAR logs one line. It is a warning when the BAR
 * can't get a new address, because it stays or because the host allows none.
 *
 * The caller must not hold the PCI critical section.
 *
 * @param root The root device of the host. The record is kept in its host.
 * @return Nonzero when this call made the record.
 */
__EXTERN int
PciFirmwareSetupRecord(
    _In_ struct PciDevice* root);

/**
 * @brief Logs the summary line of a host: the BARs by verdict, the bridge windows
 * and whether new addresses may be given out. Call it once, after the placement
 * and the refusals.
 *
 * @param host The host. It must have a record.
 */
__EXTERN void
PciFirmwareSetupLogSummary(
    _In_ const struct PciHost* host);

#endif //!__DEVICED_BUS_PCI_FIRMWARE_SETUP_H__
