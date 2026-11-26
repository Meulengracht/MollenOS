/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * What the PCI host discovery files share. discovery.c runs one
 * discovery pass and keeps its state. The discovery methods (discovery-acpi.c,
 * discovery-dt.c and discovery-legacy.c) find the hosts, and
 * discovery-ecam.c builds the ECAM hosts that ACPI and the device tree both
 * describe. Only files in bus/pci include this header.
 *
 * Every method handles a host it finds the same way: create the host, then
 * hand it to PciDiscoveryAttachHost, then scan its buses. A failed step
 * records its error with PciDiscoveryRecordError and destroys the host with
 * PciDiscoveryDiscardHost.
 */

#ifndef __DEVICED_BUS_PCI_DISCOVERY_PRIVATE_H__
#define __DEVICED_BUS_PCI_DISCOVERY_PRIVATE_H__

#include <bus/pci/host.h>

struct AcpiPciRoot;
struct FdtPciHost;
struct FdtTree;

/**
 * @brief Check whether a host for this segment and bus range is already
 * registered. Discovery runs again after a startup step asked for a retry,
 * and a host that is registered must not be created twice.
 *
 * @param segment PCI segment of the host.
 * @param busStart First bus of the host.
 * @param busEnd Last bus of the host.
 * @return 1 when a registered host has exactly this segment and bus range,
 *         0 otherwise.
 */
__EXTERN int
PciDiscoveryHostExists(
    _In_ uint32_t segment,
    _In_ uint8_t  busStart,
    _In_ uint8_t  busEnd);

/**
 * @brief Record the error of one host that failed, while the discovery pass
 * goes on with the other hosts. The error is kept as the result of the pass
 * only when a later retry can fix it, and only the first such error is kept.
 *
 * @param status Error of the step that failed.
 */
__EXTERN void
PciDiscoveryRecordError(
    _In_ oserr_t status);

/**
 * @brief Set the result of the discovery pass when a whole discovery method
 * failed, for example because the firmware table it reads was rejected. The
 * error is always kept, whatever kind of error it is.
 *
 * @param status Error that ended the discovery method.
 */
__EXTERN void
PciDiscoverySetResult(
    _In_ oserr_t status);

/**
 * @brief Destroy a host whose setup failed. A host that cannot be destroyed
 * now is kept on the cleanup list, and the next PciRecoverAndRepublish call
 * tries again before it discovers more hosts.
 *
 * @param host Host to destroy, or NULL when the host was never created.
 * @param tree Device tree the host was built from, or NULL for an ACPI or
 *             legacy host. A host that was not attached yet takes a
 *             reference on the tree, so the tree stays alive until the
 *             host is destroyed.
 */
__EXTERN void
PciDiscoveryDiscardHost(
    _In_ PciHost_t*      host,
    _In_ struct FdtTree* tree);

/**
 * @brief Finish the setup of a newly created host: load its ACPI root when
 * there is one, then attach it to the list of hosts. On failure the error is
 * recorded and the host is discarded, so the caller must not use it again.
 *
 * @param host Host that a discovery method created.
 * @param acpiRoot ACPI description of the host, or NULL when the host does
 *                 not come from ACPI.
 * @param tree Device tree the host was built from, or NULL for an ACPI or
 *             legacy host.
 * @return OS_EOK when the host is attached and its buses can be scanned, or
 *         the error of the step that failed.
 */
__EXTERN oserr_t
PciDiscoveryAttachHost(
    _In_ PciHost_t*                host,
    _In_ const struct AcpiPciRoot* acpiRoot,
    _In_ struct FdtTree*           tree);

/**
 * @brief Find the PCI hosts that ACPI describes, through the root bridges in
 * the namespace and the MCFG table, and create, attach and scan each one.
 * Implemented in discovery-acpi.c.
 */
__EXTERN void
PciDiscoverAcpiHosts(void);

/**
 * @brief Find the PCI hosts that the device tree describes, and create,
 * attach and scan each one. Implemented in discovery-dt.c.
 */
__EXTERN void
PciDiscoverDeviceTreeHosts(void);

/**
 * @brief Create, attach and scan one host whose configuration space is an
 * ECAM window (enhanced configuration access, where each bus has 1 MiB of
 * memory-mapped configuration space). Nothing is done when a host with this
 * segment and bus range is already registered. Implemented in
 * discovery-ecam.c.
 *
 * @param segment PCI segment of the host.
 * @param busStart First bus of the host.
 * @param busEnd Last bus of the host.
 * @param base Physical address of the configuration space of busStart.
 * @param firmwareHost Device tree description of the host, or NULL for an
 *                     ACPI host.
 * @param tree Device tree that firmwareHost comes from, or NULL.
 * @param acpiRoot ACPI description of the host, or NULL for a device tree
 *                 host.
 */
__EXTERN void
PciDiscoverEcamHost(
    _In_ uint32_t                  segment,
    _In_ uint8_t                   busStart,
    _In_ uint8_t                   busEnd,
    _In_ uint64_t                  base,
    _In_ const struct FdtPciHost*  firmwareHost,
    _In_ struct FdtTree*           tree,
    _In_ const struct AcpiPciRoot* acpiRoot);

#ifdef __OSCONFIG_HAS_LEGACY_PCI
/**
 * @brief Create, attach and scan the host behind the legacy x86
 * configuration ports (0xCF8 and 0xCFC). These ports reach segment 0 only.
 * Implemented in discovery-legacy.c.
 *
 * @param root ACPI root bridge that has no ECAM window, or NULL when there is
 *             no ACPI. With a root, only the root's bus range is scanned.
 *             Without one, every root bus found through the ports is scanned.
 */
__EXTERN void
PciDiscoverLegacyHost(
    _In_ const struct AcpiPciRoot* root);
#endif

#endif //!__DEVICED_BUS_PCI_DISCOVERY_PRIVATE_H__
