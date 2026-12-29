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
 * Broadcom L2 interrupt controllers (Raspberry Pi 4 and 5)
 * - An L2 controller collects up to 32 device interrupt lines and raises one
 *   interrupt at its parent, the GIC. The kernel registers each one as a
 *   line controller with line numbers of its own (interrupts/controller.h). A
 *   device tree names a line of it by its bit number, 0 to 31.
 *   docs/brcm-l2-interrupts-design.md describes the hardware and the choices
 *   made here.
 */

#ifndef __VALI_AARCH64_RPI_BRCM_L2_H__
#define __VALI_AARCH64_RPI_BRCM_L2_H__

#include <arm64/layout.h>
#include <firmware/dt/devicetree.h>

// Most lines one controller can have. Each line has one bit in every
// register. A controller with fewer lines reads 0 in mask status for a line
// it does not have, see PresentLines in brcm-l2.c.
#define BRCM_L2_LINE_COUNT 32U
// Selects every line in a mask or clear write.
#define BRCM_L2_ALL_LINES  UINT32_MAX
// Controllers that fit in the cascade table slots (INTERRUPT_CASCADE_BASE),
// 32 slots each.
#define BRCM_L2_CONTROLLER_COUNT (INTERRUPT_CASCADE_SLOT_COUNT / BRCM_L2_LINE_COUNT)

// Byte offset of the status register in both layouts. A set bit is a line
// that asks for an interrupt, also while the line is masked.
#define BRCM_L2_STATUS 0x00U

// The edge layout (brcm,l2-intc and the other edge names, and
// brcm,bcm2711-l2-intc). Writing a one to clear ends the pending state of that
// line. Writing a one to mask set or mask clear masks or unmasks that line and
// leaves the other lines as they are. A set mask status bit is a masked line.
#define BRCM_L2_EDGE_CLEAR       0x08U
#define BRCM_L2_EDGE_MASK_STATUS 0x0cU
#define BRCM_L2_EDGE_MASK_SET    0x10U
#define BRCM_L2_EDGE_MASK_CLEAR  0x14U
// Bytes the edge layout needs mapped (up to the end of mask clear).
#define BRCM_L2_EDGE_LENGTH      0x18U

// The level layout of brcm,bcm7271-l2-intc. It has no clear register. A line
// stays pending until its device stops asking.
#define BRCM_L2_LEVEL_MASK_STATUS 0x04U
#define BRCM_L2_LEVEL_MASK_SET    0x08U
#define BRCM_L2_LEVEL_MASK_CLEAR  0x0cU
// Bytes the level layout needs mapped (up to the end of mask clear).
#define BRCM_L2_LEVEL_LENGTH      0x10U

// The register sets of an L2 controller.
enum Arm64BrcmL2Layout {
    // Clear register at 0x08 and mask registers from 0x0c.
    Arm64BrcmL2LayoutEdge,
    // No clear register, and mask registers from 0x04.
    Arm64BrcmL2LayoutLevel
};

// What the parent handler does around the handlers of one pending line.
enum Arm64BrcmL2Flow {
    // Clear the line, then run its handlers. The line stays unmasked.
    Arm64BrcmL2FlowEdge,
    // Mask the line, clear it when the layout has a clear register, run its
    // handlers, then unmask it again if it is still enabled.
    Arm64BrcmL2FlowLevel
};

/**
 * @brief One L2 controller as the device tree describes it, checked and
 * ready to start.
 */
struct Arm64BrcmL2Description {
    const DeviceTreeNode_t* Node;
    // Firmware identity. Device nodes name the controller by it, and it
    // becomes the ID of the line controller.
    uint32_t                Phandle;
    // CPU physical address of the registers, translated through the ranges
    // of every parent bus.
    uint64_t                RegisterBase;
    enum Arm64BrcmL2Layout  Layout;
    enum Arm64BrcmL2Flow    Flow;
    // GIC ID of the parent interrupt, a shared peripheral interrupt (SPI).
    uint32_t                ParentInterrupt;
    // Trigger of the parent as INTERRUPT_ACPICONFORM_* flags: PRESENT, and
    // also TRIGGERMODE for a level-high parent. A rising-edge parent has
    // PRESENT only.
    unsigned int            ParentFlags;
};

/**
 * @brief Check one device tree node as an L2 controller.
 * Logs one warning line when the node is an enabled L2 controller that can't
 * be used.
 *
 * @param tree Parsed firmware tree.
 * @param node Node to check.
 * @param gic Active ARM interrupt controller (GIC) node.
 * @param interruptCount Number of usable IDs reported by the GIC.
 * @param descriptionOut Written only on success.
 * @return OS_EOK, OS_ENOENT for a node that is not an L2 controller or is
 *         disabled (nothing is logged), or another error for an enabled L2
 *         controller that can't be used (logged).
 */
oserr_t
Arm64BrcmL2ReadNode(
    _In_  const DeviceTree_t*            tree,
    _In_  const DeviceTreeNode_t*        node,
    _In_  const DeviceTreeNode_t*        gic,
    _In_  uint32_t                       interruptCount,
    _Out_ struct Arm64BrcmL2Description* descriptionOut);

/**
 * @brief Start every enabled L2 controller of the device tree, in the order
 * of the tree. Each started controller gets the next 32 cascade table slots,
 * up to BRCM_L2_CONTROLLER_COUNT controllers. A controller that can't start is
 * logged with one line and left out. It never stops the others or the boot.
 * Started controllers, their mappings and their parent interrupts stay until
 * shutdown.
 *
 * @param tree Permanent kernel device tree.
 * @param gicId Firmware node handle of the active ARM interrupt controller.
 * @param interruptCount Number of usable GIC IDs.
 */
void
Arm64BrcmL2Initialize(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ uint32_t            interruptCount);

#endif //!__VALI_AARCH64_RPI_BRCM_L2_H__
