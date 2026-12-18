/**
 * MollenOS
 *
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
 * Broadcom L2 interrupt controllers, device tree reader
 * - Finds the register layout, the handler flow, the registers and the parent
 *   interrupt of one L2 controller node.
 */

#include <debug.h>
#include <os/types/interrupt.h>

#include "brcm-l2.h"
#include "../common/private.h"
#include "../devicetree/gic-interrupt.h"

// The layout and flow that one compatible name selects.
struct __BrcmL2Compatible {
    const char*            Name;
    enum Arm64BrcmL2Layout Layout;
    enum Arm64BrcmL2Flow   Flow;
};

// The names Linux's irq-brcmstb-l2.c matches, checked in this order. The
// first name a node lists from this table decides.
// - brcm,bcm2711-l2-intc comes first, as its nodes also list brcm,l2-intc. It
//   follows the Raspberry Pi kernel tree: the edge layout with the level flow.
//   Mainline Linux has no entry for it and uses the brcm,l2-intc fallback.
// - brcm,bcm7271-l2-intc has the level layout and the level flow.
// - The other three names have the edge layout and the edge flow.
static const struct __BrcmL2Compatible g_brcmL2Compatibles[] = {
    { "brcm,bcm2711-l2-intc",     Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowLevel },
    { "brcm,bcm7271-l2-intc",     Arm64BrcmL2LayoutLevel, Arm64BrcmL2FlowLevel },
    { "brcm,l2-intc",             Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowEdge },
    { "brcm,hif-spi-l2-intc",     Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowEdge },
    { "brcm,upg-aux-aon-l2-intc", Arm64BrcmL2LayoutEdge,  Arm64BrcmL2FlowEdge }
};

// Register accesses are 32 bits wide, so the block must start on a 4-byte
// boundary.
#define __BRCM_L2_REGISTER_ALIGNMENT_MASK 3U

static const struct __BrcmL2Compatible*
__BrcmL2FindCompatible(
    _In_ const DeviceTreeNode_t* node)
{
    unsigned int i;

    for (i = 0; i < sizeof(g_brcmL2Compatibles) / sizeof(g_brcmL2Compatibles[0]); i++) {
        if (DeviceTreeIsCompatible(node, g_brcmL2Compatibles[i].Name)) {
            return &g_brcmL2Compatibles[i];
        }
    }
    return NULL;
}

// Reads the first interrupt of the node, which must be a rising-edge or
// level-high SPI of the active GIC.
static oserr_t
__BrcmL2ReadParent(
    _In_    const DeviceTree_t*            tree,
    _In_    const DeviceTreeNode_t*        node,
    _In_    const DeviceTreeNode_t*        gic,
    _In_    uint32_t                       interruptCount,
    _InOut_ struct Arm64BrcmL2Description* description)
{
    DeviceTreeReference_t reference;
    Arm64GicInterrupt_t   interrupt;
    oserr_t               status;

    status = DeviceTreeReadInterrupt(tree, node, 0, &reference);
    if (status != OS_EOK) {
        WARNING("BRCM L2 %s: refused, its parent interrupt can't be read: %u", node->Name, status);
        return status;
    }

    if (reference.Node != gic) {
        WARNING("BRCM L2 %s: refused, its parent interrupt is not on the GIC", node->Name);
        return OS_ENOTSUPPORTED;
    }

    status = Arm64GicDecodeInterrupt(&reference, &interrupt);
    if (status != OS_EOK) {
        WARNING("BRCM L2 %s: refused, its parent interrupt can't be decoded: %u", node->Name, status);
        return status;
    }

    // The GIC accepts only these two triggers for an SPI. The trigger
    // differs per board: rising edge on the Pi 4, level high on the Pi 5.
    if (interrupt.Private ||
        (interrupt.Flags != ARM64_DT_GIC_EDGE_RISING && interrupt.Flags != ARM64_DT_GIC_LEVEL_HIGH)) {
        WARNING("BRCM L2 %s: refused, parent interrupt %u is not a rising-edge or level-high SPI (flags 0x%x)",
                node->Name, interrupt.Line, interrupt.Flags);
        return OS_ENOTSUPPORTED;
    }

    // Check against the interrupt count the actual GIC reported.
    if (interruptCount > ARM64_GIC_SPECIAL_ID_BASE || interrupt.Line >= interruptCount) {
        WARNING("BRCM L2 %s: refused, parent interrupt %u is past the %u interrupts of the GIC",
                node->Name, interrupt.Line, interruptCount);
        return OS_EINVALPARAMS;
    }

    description->ParentInterrupt = interrupt.Line;
    description->ParentFlags = INTERRUPT_ACPICONFORM_PRESENT;
    if (interrupt.Flags == ARM64_DT_GIC_LEVEL_HIGH) {
        description->ParentFlags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }
    return OS_EOK;
}

oserr_t
Arm64BrcmL2ReadNode(
    _In_  const DeviceTree_t*            tree,
    _In_  const DeviceTreeNode_t*        node,
    _In_  const DeviceTreeNode_t*        gic,
    _In_  uint32_t                       interruptCount,
    _Out_ struct Arm64BrcmL2Description* descriptionOut)
{
    struct Arm64BrcmL2Description    description = { .Node = node };
    const struct __BrcmL2Compatible* compatible;
    uint64_t                         length;
    uint64_t                         needed;
    oserr_t                          status;

    // The boot scan visits every node. A disabled controller is left as the
    // firmware set it up, as Linux does.
    compatible = __BrcmL2FindCompatible(node);
    if (compatible == NULL || !DeviceTreeIsEnabled(node)) {
        return OS_ENOENT;
    }
    description.Layout = compatible->Layout;
    description.Flow = compatible->Flow;

    // Device nodes find the controller by its phandle, and the cascade
    // controller is registered with it. A node without one can't be used.
    if (node->Phandle == 0) {
        WARNING("BRCM L2 %s: refused, the node has no phandle", node->Name);
        return OS_ENOTSUPPORTED;
    }
    description.Phandle = node->Phandle;

    // These are CPU accesses. DeviceTreeReadRegister translates the address
    // through the ranges of every parent bus. On the Pi 5 that gives the
    // 40-bit address, as /soc maps bus address 0 to CPU address 0x10_0000_0000.
    status = DeviceTreeReadRegister(node, 0, &description.RegisterBase, &length);
    if (status != OS_EOK) {
        WARNING("BRCM L2 %s: refused, its registers can't be read: %u", node->Name, status);
        return status;
    }

    needed = description.Layout == Arm64BrcmL2LayoutEdge ? BRCM_L2_EDGE_LENGTH : BRCM_L2_LEVEL_LENGTH;
    if (length < needed || (description.RegisterBase & __BRCM_L2_REGISTER_ALIGNMENT_MASK)) {
        WARNING("BRCM L2 %s: refused, registers at 0x%llx with length 0x%llx (needs 0x%llx, 4-byte aligned)",
                node->Name, description.RegisterBase, length, needed);
        return OS_EINVALPARAMS;
    }

    status = __BrcmL2ReadParent(tree, node, gic, interruptCount, &description);
    if (status != OS_EOK) {
        return status;
    }

    // Do not expose a partly checked description on any failure path.
    *descriptionOut = description;
    return OS_EOK;
}
