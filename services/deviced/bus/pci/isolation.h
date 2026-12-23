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

// A PCI device has at most 8 functions, so a function group has at most 8
// members.
#define PCI_FUNCTION_GROUP_MAX 8U

/**
 * @brief The functions of one PCI device that share a DMA domain.
 * Members holds Count functions, sorted by function number. A function that
 * the IOMMU can tell apart from its siblings is alone in its group.
 */
struct PciFunctionGroup {
    unsigned int      Count;
    struct PciDevice* Members[PCI_FUNCTION_GROUP_MAX];
};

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
 * rule means depends on the caller: PciDeviceGetFunctionGroup refuses the
 * function and logs a warning, while a function that cannot ask for a message
 * controller of its own just stays on its host's controller.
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
 * @brief Finds the functions that must share a DMA domain with a PCI function.
 *
 * Functions of one device can send requests to each other inside the device.
 * Such a request never reaches the IOMMU, and only ACS on the function stops
 * it. Functions without that protection cannot be kept apart, so they form one
 * group and get one domain.
 *
 * Two rules decide whether the path above the function allows translation, in
 * this order:
 * 1. The bridge rule. The requester ID of the function must reach the root
 *    unchanged. Every bridge between the function and the host root must be
 *    a PCI Express Root Port, switch Upstream Port or switch Downstream Port.
 *    A bridge to or from conventional PCI or PCI-X, or a bridge without a
 *    readable PCI Express capability, can replace the requester ID and is
 *    refused. A function directly on the root bus has no bridge above it.
 * 2. The isolation rule (ACS). The DMA of the function must not reach another
 *    device without passing the IOMMU. Every Root Port and Downstream Port
 *    above the function must pass the ACS check below. So must an Upstream
 *    Port that is part of a multi-function device.
 *
 * The ACS check looks at four bits in the ACS control register: Source
 * Validation (SV), Request Redirect (RR), Completion Redirect (CR) and Upstream
 * Forwarding (UF). All four must be on. A bit that the ACS capability register
 * does not report counts as on. A function or port without an ACS capability
 * fails the check. A Root Port whose vendor and device ID are in the table of
 * Root Ports in isolation.c is the exception. It counts as having the bits of
 * its table entry on, and its ACS capability is not read. The table applies
 * only to Root Ports.
 *
 * The function itself gets the ACS check only when it is part of a
 * multi-function device. A device is multi-function when bit 7 of the header
 * type register is set, and functions 1 to 7 always count as part of one. The
 * result decides the group:
 * - A single-function device, and a function that passes the check, is a group
 *   of one.
 * - A function that fails the check forms a group with every other function on
 *   the same bus and device number that fails it too. A function of that device
 *   that passes the check is not a member.
 *
 * On a host without extended configuration space ACS cannot be read. Only a
 * single-function device directly on the root bus gets a group there.
 *
 * A device gets no group when one of the failing functions is a PCI to PCI
 * bridge. The other functions could then reach the devices below the bridge,
 * which are not in the group. It gets none either when the header type or the
 * ACS registers of a function cannot be read, as nobody can tell then whether
 * that function belongs to the group.
 *
 * Only configuration space is read. Nothing is written. The caller must keep
 * the function, its parent chain and the children of its parent alive, and
 * serialize the call with the bus scan and host removal (the PCI critical
 * section).
 *
 * @param device   Discovered PCI function whose Parent chain reaches the root
 *                 device of its host. The host root device itself is refused.
 * @param groupOut Receives the group, which always contains device. Only valid
 *                 when OS_EOK is returned.
 * @return OS_EOK when the group may be translated in one domain. No warning is
 *         logged then. A Root Port that passes through the table logs one debug
 *         line that names the function, the port and its table entry.
 *         OS_ENOTSUPPORTED when a rule refuses the function, with one warning
 *         that names the function, bridge or port that failed and why.
 */
__EXTERN oserr_t
PciDeviceGetFunctionGroup(
    _In_  struct PciDevice*        device,
    _Out_ struct PciFunctionGroup* groupOut);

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
