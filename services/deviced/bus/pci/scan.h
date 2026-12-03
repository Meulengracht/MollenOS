/**
 * MollenOS
 *
 * Copyright 2015, Philip Meulengracht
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
 */

#ifndef __DEVICED_BUS_PCI_SCAN_H__
#define __DEVICED_BUS_PCI_SCAN_H__

#include <bus/pci/host.h>

struct PciDevice;

/**
 * @brief Retry an incomplete startup scan without probing existing functions again.
 *
 * The caller must serialize the scan with device publication and host removal.
 *
 * @param host Registered host whose startup scan is to be retried.
 * @return OS_EOK when complete, the scan error on failure, or OS_EBUSY if host
 *         removal has started.
 */
__EXTERN oserr_t
PciRecoverScan(
    _In_ PciHost_t* host);

/**
 * @brief Scans a bus for devices and follows any bridges it finds.
 *
 * The parent must reference the host that owns the bus. Buses outside the host's
 * bus range and buses already visited during this scan are skipped.
 *
 * @param parent Device or host root that owns this bus.
 * @param bus Bus number to scan.
 */
__EXTERN void
PciCheckBus(
    _In_ struct PciDevice* parent,
    _In_ int              bus);

/**
 * @brief Gives bus numbers to the bridges that firmware left without them.
 *
 * Call this after scanning the buses below the host root. If that scan stopped
 * with an incomplete state, numbering waits for PciRecoverScan so firmware
 * bus ranges are known first. Each bridge left at 0 gets the lowest free bus
 * behind its parent, scans its downstream subtree, and shrinks its subordinate
 * bus to the highest bus used.
 *
 * @param host Host whose root bus scan has run.
 */
__EXTERN void
PciNumberPendingBridges(
    _In_ PciHost_t* host);

#ifdef __OSCONFIG_HAS_LEGACY_PCI

/**
 * @brief Selects present legacy root functions and scans their buses.
 *
 * @param host Host with an initialized root device and legacy configuration access.
 */
__EXTERN void
PciScanLegacyRoots(
    _In_ PciHost_t* host);

#endif // __OSCONFIG_HAS_LEGACY_PCI

#endif // __DEVICED_BUS_PCI_SCAN_H__
