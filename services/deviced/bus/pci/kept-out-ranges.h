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
 * The address ranges that a new PCI address must keep out of, although they lie
 * inside a window of a PCI root. kept-out-ranges.c builds the list.
 */

#ifndef __DEVICED_BUS_PCI_KEPT_OUT_RANGES_H__
#define __DEVICED_BUS_PCI_KEPT_OUT_RANGES_H__

#include <os/osdefs.h>
#include <os/types/pci_window.h>

struct PciHost;

/**
 * How a range was learned. The rule for a range that covers a whole window
 * depends on it, see PciKeptOutRangeMatch.
 */
enum PciKeptOutSource {
    PciKeptOutRam,           // RAM or ACPI memory in the firmware memory map.
    PciKeptOutReserved,      // A Reserved entry of the firmware memory map.
    PciKeptOutMotherboard,   // A PNP0C01 or PNP0C02 device.
    PciKeptOutOtherRoot,     // A window or a left out range of a PCI root.
    PciKeptOutEcam,          // PCI configuration space, from the MCFG.
    PciKeptOutIoApic,        // An I/O APIC, from the MADT.
    PciKeptOutHpet,          // The timer of the HPET table.
    PciKeptOutIommu,         // The registers of a VT-d unit, from the DMAR.
    PciKeptOutLowMemory,     // The first 1 MiB of a PC, with the VGA memory.
    PciKeptOutRegisters,     // The local APIC and other fixed registers of a PC.
    PciKeptOutFlash,         // The BIOS flash of a PC.
    PciKeptOutLowPorts       // The I/O ports of the PC itself.
};

/**
 * One range of the list, in the addresses that the CPU uses. RootId is the PCI
 * root of a PciKeptOutOtherRoot range, and 0 for every other source.
 */
struct PciKeptOutRange {
    int                   IsPort;
    uint64_t              Base;
    uint64_t              Limit;
    enum PciKeptOutSource Source;
    uint32_t              RootId;
};

/**
 * What is known about the list.
 */
enum PciKeptOutState {
    // PciKeptOutRangesLoad has not run.
    PciKeptOutNotLoaded,
    // Every source was read.
    PciKeptOutComplete,
    // A source could not be read. The ranges in the list are right, but others
    // are missing, so an address outside of them may still be in use.
    PciKeptOutIncomplete
};

/**
 * How a range and a window relate.
 */
enum PciKeptOutMatch {
    // The range does not touch the window.
    PciKeptOutOutside,
    // New addresses in the window must keep out of the range.
    PciKeptOutBlocks,
    // The range covers the whole window and is ignored for this window.
    PciKeptOutIgnored
};

/**
 * @brief Builds the list. It is built once, and later calls return at once.
 *
 * Every PCI root must have been found. The sources are read through system
 * calls and the AML thread, so the caller must not hold the PCI critical
 * section. A source that can't be read logs one warning and makes the list
 * incomplete. It is not read again.
 *
 * @return PciKeptOutComplete or PciKeptOutIncomplete.
 */
__EXTERN enum PciKeptOutState
PciKeptOutRangesLoad(void);

/**
 * @brief Gets one range of the list.
 *
 * @param index The range, counted from 0.
 * @return The range, or NULL after the last one.
 */
__EXTERN const struct PciKeptOutRange*
PciKeptOutRangeGet(
    _In_ size_t index);

/**
 * @brief Gets the name of a source for the log.
 *
 * @param source The source of a range.
 * @return The name.
 */
__EXTERN const char*
PciKeptOutSourceName(
    _In_ enum PciKeptOutSource source);

/**
 * @brief Tells which bus addresses of a window a range blocks.
 *
 * Some firmware reserves the whole PCI window. A Reserved entry or a
 * motherboard range that covers a window completely is therefore ignored for
 * that window. RAM and every other source always block. A root does not block
 * its own windows.
 *
 * @param host     The host of the window. It tells how the CPU reaches an I/O
 *                 window.
 * @param window   The window.
 * @param range    The range to compare.
 * @param baseOut  Receives the first blocked bus address.
 * @param limitOut Receives the last blocked bus address.
 * @return How the two relate. The outputs are only set for PciKeptOutBlocks.
 */
__EXTERN enum PciKeptOutMatch
PciKeptOutRangeMatch(
    _In_  const struct PciHost*          host,
    _In_  const struct PciAddressWindow* window,
    _In_  const struct PciKeptOutRange*  range,
    _Out_ uint64_t*                      baseOut,
    _Out_ uint64_t*                      limitOut);

#endif //!__DEVICED_BUS_PCI_KEPT_OUT_RANGES_H__
