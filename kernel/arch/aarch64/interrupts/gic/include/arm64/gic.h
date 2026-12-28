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
 */

#ifndef __VALI_ARM64_GIC_H__
#define __VALI_ARM64_GIC_H__

#include <arch/aarch64/arch.h>
#include <interrupts/types.h>

/**
 * @brief The number of interrupt IDs a GIC supports, in each of its three ranges.
 * The GIC backend fills this in when it starts, and the line table checks use it.
 *
 * InterruptCount: Number of IDs in the 0..1019 range. IDs from this count up
 *                 to 1019 may not have a handler. Never above
 *                 ARM64_GIC_SPECIAL_ID_BASE (1020).
 * ExtendedCount:  Number of extended SPIs, starting at ID
 *                 INTERRUPT_EXTENDED_SPI_BASE. Zero when the GIC has none.
 *                 Never above INTERRUPT_EXTENDED_SPI_MAX_COUNT.
 * LpiCount:       Number of LPIs, starting at ID INTERRUPT_LPI_BASE. Zero
 *                 when LPIs are off. Never above INTERRUPT_LPI_SLOT_COUNT,
 *                 and always zero on RPi builds, which have no LPI slots.
 */
struct Arm64GicInterruptCounts {
    unsigned int InterruptCount;
    unsigned int ExtendedCount;
    unsigned int LpiCount;
};

/**
 * @brief GIC operations selected once, before enabling interrupts or starting
 * secondary CPUs.
 *
 * Initialize sets up the controller on the boot CPU. Only when it succeeds
 * does it fill in counts, with the number of IDs it supports in the 0..1019
 * range, the number of extended SPIs (IDs from 4096) and the number of LPIs
 * (IDs from 8192). A backend that does not set up extended SPIs or LPIs
 * reports zero of them. All counts must stay within what this build supports.
 *
 * Configure requires masked local IRQs, the configuration lock, and a line that
 * is a PPI or an SPI of this GIC. Arm64GicConfigureLine is its only caller and
 * checks the line.
 * Mask and Unmask clear or set only the enable bit of one SPI (classic or
 * extended) and change nothing else of its setup. They return once the
 * distributor has taken the change. They are the line hooks of a one-shot
 * line (docs/interrupt-oneshot-design.md, O8), run in interrupt context too,
 * and like Configure require masked local IRQs and the configuration lock.
 * Acknowledge returns a hardware token. Decode extracts its interrupt line.
 * Complete must receive the original token, including the sending CPU for
 * GICv2 SGIs. Private registers always refer to the calling CPU.
 */
struct Arm64GicOperations {
    oserr_t  (*Initialize)(struct Arm64GicInterruptCounts* counts);
    oserr_t  (*InitializeCore)(void);
    oserr_t  (*Configure)(const InterruptControllerResource_t* interrupt, int enable);
    oserr_t  (*Mask)(unsigned int line);
    oserr_t  (*Unmask)(unsigned int line);
    void     (*EnablePrivate)(unsigned int line);
    uint32_t (*Acknowledge)(void);
    uint32_t (*Decode)(uint32_t token);
    void     (*Complete)(uint32_t token);
    oserr_t  (*Send)(PlatformCpuCoreBlock_t* core, unsigned int line);
};

extern const struct Arm64GicOperations g_arm64GicV2;
extern const struct Arm64GicOperations g_arm64GicV3;

#endif //!__VALI_ARM64_GIC_H__
