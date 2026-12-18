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
 * ARM GIC Device Tree Interrupts
 * Converts the three-cell interrupt specifier of a GIC node into the interrupt
 * ID the kernel and the GIC hardware use.
 */

#ifndef __ARM64_DT_GIC_INTERRUPT_H__
#define __ARM64_DT_GIC_INTERRUPT_H__

#include <firmware/dt/devicetree.h>

// GIC DT interrupts contain type, relative ID, and flags. Type 0 is a shared
// peripheral interrupt (SPI) and type 1 is a per-core one (PPI). Types 2 and 3
// are the extended SPI and extended PPI ranges of GICv3.1. IDs in the tree
// count from zero within their type, so extended SPI 5 is GIC ID 4101. The low
// flags nibble selects the trigger: rising edge, level-high or level-low.
#define ARM64_DT_GIC_CELLS          3U
#define ARM64_DT_GIC_SPI            0U
#define ARM64_DT_GIC_PPI            1U
#define ARM64_DT_GIC_EXTENDED_SPI   2U
#define ARM64_DT_GIC_EXTENDED_PPI   3U
#define ARM64_DT_GIC_TRIGGER_MASK   0xfU
#define ARM64_DT_GIC_EDGE_RISING    1U
#define ARM64_DT_GIC_LEVEL_HIGH     4U
#define ARM64_DT_GIC_LEVEL_LOW      8U

/**
 * @brief One interrupt decoded from a GIC interrupt specifier.
 *
 * Line is the GIC interrupt ID, which is also the kernel's interrupt number.
 * Private is true for a per-core interrupt (PPI) and false for a shared one
 * (SPI). Flags is the raw third cell. Its low nibble holds the trigger type,
 * and callers decide which triggers they accept.
 */
typedef struct Arm64GicInterrupt {
    uint32_t Line;
    uint32_t Flags;
    bool     Private;
} Arm64GicInterrupt_t;

/**
 * @brief Decode the specifier cells <type number flags> of a GIC interrupt.
 *
 * The tree counts SPIs, PPIs and extended SPIs from zero. This adds the ID
 * where each type starts in the GIC, so SPI 5 becomes interrupt 37 and
 * extended SPI 5 becomes interrupt 4101. Only the type's ID range is checked
 * here, not whether this GIC has the interrupt. The caller must already know
 * that reference->Node is the GIC it expects.
 *
 * @param reference Interrupt read with DeviceTreeReadInterrupt.
 * @param interruptOut Receives the decoded interrupt on success.
 * @return OS_EOK on success, OS_ENOTSUPPORTED if the specifier does not have
 *         three cells or its type is not SPI, PPI or extended SPI, or
 *         OS_EINVALPARAMS if the number is outside the range of its type.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicDecodeInterrupt(
    _In_  const DeviceTreeReference_t* reference,
    _Out_ Arm64GicInterrupt_t*         interruptOut);

#endif //!__ARM64_DT_GIC_INTERRUPT_H__
