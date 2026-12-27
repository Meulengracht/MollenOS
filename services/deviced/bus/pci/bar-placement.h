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
 * The search for a new address for a BAR that firmware left without one that
 * works, on an ACPI host. bar-placement.c only searches. bar-assignment.c writes
 * the address.
 */

#ifndef __DEVICED_BUS_PCI_BAR_PLACEMENT_H__
#define __DEVICED_BUS_PCI_BAR_PLACEMENT_H__

#include <os/osdefs.h>

struct PciDevice;
struct PciSetupEntry;

/**
 * @brief Picks what is placed next on a bus: a missing BAR, or a closed window of a
 * bridge on that bus that a BAR behind it needs (PciBridgeWindowsSize in
 * bridge-windows.h). The largest alignment goes first, and equal ones keep the order
 * of the scan. The small ones then fit into the gaps that the alignment leaves. The
 * alignment of a BAR is its size.
 *
 * A BAR or window counts as tried once its Failure is set in the record.
 *
 * @param parent The bridge that leads to the bus, or the root device of the host.
 *               The host must have a record.
 * @return The entry of the record, or NULL when nothing of this bus is left.
 */
__EXTERN struct PciSetupEntry*
PciPlacementNext(
    _In_ const struct PciDevice* parent);

/**
 * @brief Finds the lowest free address for a missing BAR or for a closed bridge
 * window. A window is searched like a BAR of its bridge (PciDescribeWindow), with an
 * alignment that can be smaller than its size.
 *
 * The address lies in a window of the host that accepts new BARs, and every
 * bridge above the BAR passes the whole range on through an open window. Whether
 * the forwarding of the bridge is on is not looked at, as PciBridgesForward turns it
 * on later. The range keeps clear of all recorded ranges, of the old address of each
 * missing BAR that still decodes, and of the ranges to keep out of.
 *
 * A 64-bit BAR gets an address above 4 GiB when there is one. A prefetchable BAR
 * behind a bridge prefers the prefetchable windows of the bridges. A BAR that is
 * not prefetchable never gets a place in a prefetchable window. Address 0 and I/O
 * addresses below PCI_BAR_IO_FIRST_ADDRESS are never used.
 *
 * Only the record is read, so the caller needs no lock.
 *
 * @param entry      The entry of the BAR or window in the record of its host.
 * @param addressOut Receives the bus address.
 * @return OS_EOK when an address was found, or OS_EOOM.
 */
__EXTERN oserr_t
PciPlacementFind(
    _In_  const struct PciSetupEntry* entry,
    _Out_ uint64_t*                   addressOut);

/**
 * @brief Writes why a missing BAR has no address, for the log.
 *
 * @param entry  The entry of the BAR in the record of its host.
 * @param reason Receives the text, cut to its length.
 * @param length The size of reason in bytes.
 */
__EXTERN void
PciPlacementDescribeFailure(
    _In_  const struct PciSetupEntry* entry,
    _Out_ char*                       reason,
    _In_  size_t                      length);

#endif //!__DEVICED_BUS_PCI_BAR_PLACEMENT_H__
