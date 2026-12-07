/**
 * Copyright 2026, Philip Meulengracht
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

#ifndef __DEVICED_BUS_PCI_ISOLATION_H__
#define __DEVICED_BUS_PCI_ISOLATION_H__

#include <os/osdefs.h>

struct PciDevice;

/**
 * @brief Checks that the requester ID of a PCI function reaches its host
 * root unchanged (the bridge rule).
 *
 * The requester ID (bus, device and function number) is put on every request
 * the function sends upstream, its DMA and its message interrupt writes. An
 * IOMMU and a GICv3 ITS both tell functions apart by it. Every bridge between
 * the function and the host root must be a PCI Express Root Port, switch
 * Upstream Port or switch Downstream Port, as those pass the ID on. A bridge
 * to or from conventional PCI or PCI-X, or a bridge without a readable PCI
 * Express capability, can send the function's requests with its own ID and
 * is refused. A function directly on the root bus has no bridge above it and
 * passes.
 *
 * Only configuration space is read, and nothing is logged. What a failed
 * rule means depends on the caller: PciDeviceCheckIsolation refuses the
 * function and logs a warning, while a function that cannot ask for a
 * message controller of its own just stays on its host's controller.
 * The caller must keep the function and its parent chain alive, and
 * serialize the call with the bus scan and host removal (the PCI critical
 * section).
 *
 * @param device    Discovered PCI function whose Parent chain reaches the
 *                  root device of its host.
 * @param bridgeOut Receives the nearest bridge that fails the rule. Only
 *                  written when the rule fails.
 * @param typeOut   Receives the PCI Express port type of that bridge, as
 *                  PciReadExpressPortType reads it (-1 without a PCI Express
 *                  capability). Only written when the rule fails.
 * @return OS_EOK when the requester ID reaches the root unchanged.
 *         OS_ENOTSUPPORTED when a bridge may replace it.
 */
__EXTERN oserr_t
PciDeviceCheckBridges(
    _In_  struct PciDevice*  device,
    _Out_ struct PciDevice** bridgeOut,
    _Out_ int*               typeOut);

/**
 * @brief Decides whether an IOMMU may translate the DMA of a PCI function
 * in a domain of its own.
 *
 * Two rules decide this, in this order:
 * 1. The bridge rule. The requester ID of the function must reach the root
 *    unchanged. Every bridge between the function and the host root must be
 *    a PCI Express Root Port, switch Upstream Port or switch Downstream Port.
 *    A bridge to or from conventional PCI or PCI-X, or a bridge without a
 *    readable PCI Express capability, can replace the requester ID and is
 *    refused. A function directly on the root bus has no bridge above it.
 * 2. The isolation rule (ACS). The DMA of the function must not reach another
 *    device without passing the IOMMU. A function of a multi-function device
 *    must have SV, RR, CR and UF on in its ACS control register. So must every
 *    Root Port and Downstream Port above it, and an Upstream Port that is part
 *    of a multi-function device. A bit that the ACS capability register does
 *    not report counts as on. A Root Port whose vendor and device ID are in
 *    the table of Root Ports in isolation.c counts as having the bits of its
 *    table entry on, and its ACS capability is not read. The table applies
 *    only to Root Ports. Any other function or port that needs the check and
 *    has no ACS capability is refused. A device is multi-function when bit 7
 *    of the header type register is set, and functions 1 to 7 always count as
 *    part of one. On a host without extended configuration space ACS cannot be
 *    read, so only a single-function device directly on the root bus passes
 *    there.
 *
 * Only configuration space is read. Nothing is written. The caller must keep
 * the function and its parent chain alive, and serialize the call with the
 * bus scan and host removal.
 *
 * @param device Discovered PCI function whose Parent chain reaches the root
 *               device of its host. The host root device itself is refused.
 * @return OS_EOK when the function may be translated. OS_ENOTSUPPORTED when a
 *         rule refuses it. A refusal logs one warning that names the function
 *         or port that failed and why. A port that passes through the table
 *         logs one debug line that names the function, the port and its
 *         table entry.
 */
__EXTERN oserr_t
PciDeviceCheckIsolation(
    _In_ struct PciDevice* device);

/**
 * @brief Turns on the ACS bits that isolate a PCI function.
 *
 * Sets SV, RR, CR and UF in the ACS control register, limited to the bits that
 * the ACS capability register reports. Other control bits keep their value.
 * The register is read back afterwards to check that the bits stayed on.
 *
 * The caller must keep the function alive and serialize the call with the bus
 * scan, host removal and other writes to the configuration space of the
 * function.
 *
 * @param device Discovered PCI function.
 * @return OS_EOK when the bits are on, or when the function has no ACS
 *         capability (nothing is changed then). OS_EDEVFAULT when the ACS
 *         capability is cut off by the end of configuration space, its
 *         registers cannot be read, or the function did not keep the bits on.
 */
__EXTERN oserr_t
PciDeviceEnableAcs(
    _In_ struct PciDevice* device);

#endif //!__DEVICED_BUS_PCI_ISOLATION_H__
