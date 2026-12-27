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
 * Memory windows and forwarding of PCI bridges on an ACPI host
 * (docs/pci-bar-assignment-design.md, mechanisms M9 and M10). A bridge passes requests
 * on when they lie in one of its windows and its forwarding is on.
 *
 * PciAssignHostBars calls these functions (bar-assignment.c). They need the record of
 * the host (firmware-setup.h), and the caller must not hold the PCI critical section.
 */

#ifndef __DEVICED_BUS_PCI_BRIDGE_WINDOWS_H__
#define __DEVICED_BUS_PCI_BRIDGE_WINDOWS_H__

#include <os/osdefs.h>

struct PciDevice;
struct PciSetupEntry;

/**
 * @brief Counts what each closed memory window must hold for the missing BARs behind
 * it, and stores the size and the alignment in the record. The bridges behind come
 * first, so a window has room for the windows below it.
 *
 * Only a BAR for which no address is free in the open windows counts. I/O BARs, BARs that
 * failed for good and expansion ROMs do not count. A closed window above one that firmware
 * left open is not opened for the BARs in the open one. The size is a multiple of 1 MiB.
 * PciPlacementNext then returns the windows that have an alignment.
 *
 * No window is opened. When a prefetchable BAR needs a closed prefetchable window for
 * the first time, the registers of that window are tested. It stays closed.
 *
 * @param root The root device of the host.
 */
__EXTERN void
PciBridgeWindowsSize(
    _In_ struct PciDevice* root);

/**
 * @brief Opens a closed memory window at the lowest free place, in the size that
 * PciBridgeWindowsSize stored. The windows of all bridges above must be settled, as
 * the new one must lie inside them.
 *
 * The forwarding of the bridge is not changed. While the registers are written, the
 * window is closed or has its final range. When it is open the record holds the range,
 * and one debug line names it. When there is no place, Failure says so in the record
 * and the window stays closed. When the window does not take its range, it is closed
 * again with one error line and never tried again.
 *
 * @param entry The entry of the window in the record of its host.
 * @return OS_EOK, also when the window stays closed. OS_EUNKNOWN when the configuration
 *         of the host is no longer known.
 */
__EXTERN oserr_t
PciBridgeWindowOpen(
    _InOut_ struct PciSetupEntry* entry);

/**
 * @brief Lets the bridges pass on what works behind them. A bridge with a memory BAR
 * behind it that has an address gets memory forwarding, one with such an I/O BAR gets
 * I/O forwarding, and both get bus mastering. Other bridges are not changed.
 *
 * Call it when every BAR has been placed or refused. Before a bridge gets bus mastering
 * that it did not have, the bus mastering of all functions behind it is turned off. The
 * driver of a function turns it on again. One debug line names each bridge that was
 * changed. A bridge that does not take the bits logs one error and is left as it was, and
 * so are the bridges behind it.
 *
 * Three things are decided for each bit alone, and the others still go on:
 * - Memory or I/O forwarding stays off with a warning when a BAR of the bridge itself of
 *   that kind has no address, or when something else answers in a window of that kind.
 * - A memory window that reads as starting at 0 is closed before memory forwarding goes
 *   on. An I/O window is never written, so I/O forwarding stays off with a warning.
 * - Bus mastering stays off with an error when a function behind keeps its own.
 *
 * @param parent The root device of the host, or a bridge to start below.
 * @return OS_EOK, or OS_EUNKNOWN when the configuration of the host is no longer known.
 */
__EXTERN oserr_t
PciBridgesForward(
    _In_ struct PciDevice* parent);

#endif //!__DEVICED_BUS_PCI_BRIDGE_WINDOWS_H__
