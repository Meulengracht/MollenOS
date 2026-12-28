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
 * Types of the ACPI PCI query. deviced's PCI code asks its AML thread about
 * PCI roots, their address windows, interrupt routing and DMA setup
 * (services/deviced/bus/pci/acpi-query.h). The kernel describes the DMA of a
 * PCI segment with AcpiPciDma_t (FirmwareDmaQuery).
 */

#ifndef __OS_TYPES_ACPI_PCI_H__
#define __OS_TYPES_ACPI_PCI_H__

#include <os/osdefs.h>
#include <os/types/dma.h>
#include <os/types/pci_window.h>

// A segment has 256 buses, so a valid path can never go through more than
// 255 bridges.
#define ACPI_PCI_MAX_BRIDGES 255

enum AcpiPciQueryType {
    AcpiPciQueryRoot,
    AcpiPciQueryWindow,
    AcpiPciQueryInterrupt,
    AcpiPciQueryMotherboard,
    AcpiPciQueryNode
};

// Set in AcpiPciDma.Flags when devices can address memory directly (the address
// a device uses is the physical address). DMA is only allowed when this flag is
// set and DmaStatus is OS_EOK. An older kernel leaves these fields zeroed, which
// means DMA is not allowed.
#define ACPI_PCI_DMA_DIRECT 0x00000001U

// Set in AcpiPciDma.Flags when the DMA of devices below the root passes an
// IOMMU unit that the kernel starts. Such a device needs a translated DMA
// domain (DmaDomainCreate) before it can use DMA, and the kernel decides at
// registration whether one function really has a route through the unit
// (docs/iommu-patch-4b.md, B6). Never set together with ACPI_PCI_DMA_DIRECT.
#define ACPI_PCI_DMA_TRANSLATED 0x00000002U

/**
 * @brief The DMA rules that apply to every device below one PCI root.
 *
 * AddressLimit is the highest address a device can reach. Addresses start at
 * zero. CachePolicy holds an SHMDeviceCachePolicy value. Flags holds either
 * ACPI_PCI_DMA_DIRECT or ACPI_PCI_DMA_TRANSLATED. Reading these rules does not
 * allow a device to start DMA, as bus mastering is left switched off.
 */
typedef struct AcpiPciDma {
    uint64_t AddressLimit;
    uint32_t CachePolicy;
    uint32_t Flags;
} AcpiPciDma_t;

/**
 * @brief Describes one PCI root: its id, bus range, number of CPU windows and
 * DMA rules.
 *
 * WindowCount is the number of entries that AcpiPciQueryWindow answers. It
 * counts the usable windows and the ranges that were left out.
 *
 * DmaStatus holds an oserr_t value. It is kept apart from the result of the
 * root query, so a root with broken DMA information can still be used for
 * configuration and interrupts. Only use Dma when DmaStatus is OS_EOK and
 * one of the flags above is set. The first four fields keep their old layout, so
 * older code reading them is not affected.
 */
struct AcpiPciRoot {
    uint32_t     Id;
    uint32_t     WindowCount;
    uint16_t     Segment;
    uint8_t      BusStart;
    uint8_t      BusEnd;
    uint32_t     DmaStatus;
    AcpiPciDma_t Dma;
};

struct AcpiPciAddress {
    uint8_t Device;
    uint8_t Function;
};

/**
 * @brief Describes one ACPI PCI query. The fields used depend on Type.
 *
 * AcpiPciQueryRoot: Index selects the root, starting from 0. If the DMA
 *   information for a root could not be read, the error is stored in
 *   Root.DmaStatus and the query itself still succeeds.
 * AcpiPciQueryWindow: RootId selects the root, and Index selects the window.
 *   The usable windows come first. After them come the ranges that firmware
 *   named but that can't be used as windows, marked with PCI_WINDOW_LEFT_OUT.
 * AcpiPciQueryInterrupt: RootId selects the root, and Bridges holds the path of
 *   bridges from the root down to the bus of the device. This is how we find the
 *   bus in the ACPI namespace. The _PRT of that bus is then searched for an
 *   entry matching Address and Pin. Pin must be 1 to 4. Only that one bus is
 *   searched, so if there is no match, it is up to the caller to swizzle the
 *   pin and query again for the parent bridge.
 * AcpiPciQueryMotherboard: Index selects a range that the motherboard uses,
 *   starting from 0 (the devices PNP0C01 and PNP0C02). No PCI address may be
 *   placed there. The ranges belong to no root, so RootId must be 0. The answer
 *   is in Window. Space tells ports from memory, and BusBase and PhysicalBase
 *   both hold the address that the CPU uses.
 * AcpiPciQueryNode: RootId, Bridges and Address select a function as they do for
 *   AcpiPciQueryInterrupt, and Pin must be 0. The answer is the ACPI node of the
 *   function, in Node: the device below the node of its bus whose _ADR names the
 *   function and that _STA does not hide.
 */
struct AcpiPciQuery {
    uint32_t              Type;
    uint32_t              RootId;
    uint32_t              Index;
    uint16_t              BridgeCount;
    uint8_t               Pin;
    uint8_t               Reserved;
    struct AcpiPciAddress Address;
    struct AcpiPciAddress Bridges[ACPI_PCI_MAX_BRIDGES];
};

struct AcpiPciInterrupt {
    int32_t  Line;
    uint32_t Conform;
};

/**
 * @brief The ACPI node of a PCI function. Handle is the ACPICA handle of the
 * device, which only the AML thread may use. Path is its namespace path with
 * padded segments, such as \_SB_.PCI0.I2C1. It stays valid as long as deviced
 * runs.
 */
struct AcpiPciNode {
    void*       Handle;
    const char* Path;
};

union AcpiPciResult {
    struct AcpiPciRoot      Root;
    struct PciAddressWindow Window;
    struct AcpiPciInterrupt Interrupt;
    struct AcpiPciNode      Node;
};

#endif //!__OS_TYPES_ACPI_PCI_H__
