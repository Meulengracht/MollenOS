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

#ifndef __VALI_ARM64_GIC_REGISTERS_V2_H__
#define __VALI_ARM64_GIC_REGISTERS_V2_H__

// GICv2 distributor byte offsets: control, capabilities, groups, enable/disable,
// pending clear, priorities, CPU targets, trigger configuration, and SGI request.
#define ARM64_GICD_CTLR         0x000
#define ARM64_GICD_TYPER        0x004
#define ARM64_GICD_IGROUPR      0x080
#define ARM64_GICD_ISENABLER    0x100
#define ARM64_GICD_ICENABLER    0x180
#define ARM64_GICD_ISPENDR      0x200
#define ARM64_GICD_ICPENDR      0x280
#define ARM64_GICD_ISACTIVER    0x300
#define ARM64_GICD_IPRIORITYR   0x400
#define ARM64_GICD_ITARGETSR    0x800
#define ARM64_GICD_ICFGR        0xc00
#define ARM64_GICD_SGIR         0xf00

// GICv2 CPU-interface byte offsets: control, priority threshold, priority split,
// interrupt acknowledge, and end of interrupt. IAR/EOIR carry the full SGI token.
#define ARM64_GICC_CTLR         0x00
#define ARM64_GICC_PMR          0x04
#define ARM64_GICC_BPR          0x08
#define ARM64_GICC_IAR          0x0c
#define ARM64_GICC_EOIR         0x10

// GIC register packing: one enable bit, one priority/target byte, or two
// configuration bits per interrupt, in a 32-bit MMIO word.
#define ARM64_GIC_REGISTER_SIZE       4U
#define ARM64_GIC_BITS_PER_REGISTER   32U
#define ARM64_GIC_BYTES_PER_REGISTER  4U
#define ARM64_GIC_CONFIG_PER_REGISTER 16U
#define ARM64_GIC_CONFIG_BITS         2U
#define ARM64_GIC_CONFIG_MASK         3U
#define ARM64_GIC_CONFIG_EDGE         2U

// TYPER describes groups of 32 lines. Bit 10 reports security extensions.
#define ARM64_GIC_TYPER_LINES_MASK    0x1fU
#define ARM64_GIC_TYPER_SECURITY      (1U << 10)

// Control bit zero enables the distributor or the visible CPU-interface group.
#define ARM64_GIC_ENABLE              1U

// Repeat one target byte across a 32-bit ITARGETSR word.
#define ARM64_GIC_REPEAT_BYTE         0x01010101U

// SGIR bits 23:16 select target interfaces.
#define ARM64_GIC_SGI_TARGET_SHIFT    16U

// GICV2_BARRIER waits until every earlier memory access, a distributor or CPU
// interface write included, has completed. GICV2_BARRIER_SYNC also makes the
// CPU fetch the following instructions again, after a change of the CPU
// interface. The host test testing/gic/gicv2_test.c defines both before it
// includes gicv2.c, as a host can't run these instructions.
#ifndef GICV2_BARRIER
#define GICV2_BARRIER()      __asm__ volatile("dsb sy" ::: "memory")
#define GICV2_BARRIER_SYNC() __asm__ volatile("dsb sy\nisb" ::: "memory")
#endif

#endif //!__VALI_ARM64_GIC_REGISTERS_V2_H__
