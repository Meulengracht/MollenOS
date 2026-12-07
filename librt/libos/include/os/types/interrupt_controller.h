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
 */

#ifndef __OS_TYPES_INTERRUPT_CONTROLLER_H__
#define __OS_TYPES_INTERRUPT_CONTROLLER_H__

#include <os/types/interrupt.h>

typedef enum InterruptMessageControllerKind {
    // The platform's shared PCI message fabric, currently provided on x86.
    InterruptMessageControllerKindPlatform = 1,
    // A PCI host node in the boot Device Tree; never a deviced-generated ID.
    InterruptMessageControllerKindDeviceTree,
    // One PCI function, named by its PCI segment and requester ID. Used where
    // each function has its own message controller (the GICv3 ITS, which
    // keeps a translation table per device). Value 3 is skipped: it was the
    // removed DeviceTreeLine kind, and the kernel keeps refusing it.
    InterruptMessageControllerKindPciFunction = 4
} InterruptMessageControllerKind_t;

/**
 * Message-controller lookup key, not an allocation request or source selector.
 * Resolution returns a boot-lifetime kernel controller ID used for later
 * message allocation. It neither reserves vectors nor authorizes device access.
 * For Platform and DeviceTree the controller exists from boot, and resolution
 * only reads. For PciFunction the first resolution may make the kernel create
 * the function's controller (a GICv3 ITS device record), and later ones return
 * the same ID. The DT namespace uses a host node's structure offset, not its
 * phandle.
 */
typedef struct InterruptMessageControllerIdentity {
    // Query version; must be one.
    uint32_t                         Version;
    InterruptMessageControllerKind_t Kind;
    // PCI host structure offset in the boot FDT for DeviceTree, the PCI
    // segment (0 to 0xFFFF) for PciFunction, and zero for Platform.
    uint32_t                         FirmwareNode;
    // PciFunction only: the requester ID of the function, which is the bus
    // number in bits 15:8, the device in bits 7:3 and the function in bits
    // 2:0. Must be zero for every other kind. Source numbers never belong to
    // a message identity.
    uint32_t                         RequesterId;
} InterruptMessageControllerIdentity_t;

/**
 * Read-only lookup of a fixed DT source against the active line controller.
 * FirmwareController is a nonzero GIC phandle; Line is the decoded SPI INTID,
 * including the offset where its interrupt type starts, rather than the raw DT
 * interrupt cell. Resolution
 * returns a kernel controller ID without reserving or enabling the line.
 */
typedef struct InterruptLineSourceIdentity {
    // Must be one.
    uint32_t Version;
    // DT GIC phandle, translated at resolution.
    uint32_t FirmwareController;
    // Requested SPI INTID. The kernel checks that it is a shared device line
    // on this architecture and that the controller owns it.
    uint32_t Line;
    // Must be zero.
    uint32_t Reserved;
} InterruptLineSourceIdentity_t;

#endif //!__OS_TYPES_INTERRUPT_CONTROLLER_H__
