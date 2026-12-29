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

#ifndef __VALI_ARM64_GIC_IDS_H__
#define __VALI_ARM64_GIC_IDS_H__

#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <os/osdefs.h>

// Banked interrupt ranges: SGIs 0-15, PPIs 16-31, then shared peripheral IRQs.
#define ARM64_GIC_PPI_BASE            16U
#define ARM64_GIC_SPI_BASE            32U
#define ARM64_GIC_PPI_MASK            0xffff0000U
#define ARM64_GIC_SGI_MASK            0x0000ffffU
#define ARM64_GIC_ALL_BITS            0xffffffffU

// IAR bits 9:0 are the ID. IDs 1020-1023 do not represent a usable interrupt.
#define ARM64_GIC_INTERRUPT_ID_MASK   0x3ffU
#define ARM64_GIC_SPECIAL_ID_BASE     1020U
#define ARM64_GIC_SPECIAL_ID_LAST     1023U

// SGIs zero and one are reserved for syscall and scheduler use, respectively.
#define ARM64_GIC_ALLOCATABLE_SGI_BASE  2U
#define ARM64_GIC_ALLOCATABLE_SGI_COUNT 14U

// Number of IDs in each DT interrupt type. SPIs end below the special IDs.
// The GIC architecture allows up to 1024 extended SPIs, from ID 4096. A given
// build or controller may support fewer (see INTERRUPT_EXTENDED_SPI_MAX_COUNT).
#define ARM64_GIC_PPI_COUNT          (ARM64_GIC_SPI_BASE - ARM64_GIC_PPI_BASE)
#define ARM64_GIC_SPI_COUNT          (ARM64_GIC_SPECIAL_ID_BASE - ARM64_GIC_SPI_BASE)
#define ARM64_GIC_EXTENDED_SPI_COUNT 1024U

// GIC IDs, counted from zero, that the GIC tracks in the kernel's interrupt
// controller list: the classic IDs, and the extended SPIs when this build has
// table slots for them. IDs in between are registered too, and the GIC driver
// refuses them when a driver asks for one.
#define ARM64_GIC_LINE_COUNT \
    (INTERRUPT_EXTENDED_SPI_MAX_COUNT > 0 ? \
        INTERRUPT_EXTENDED_SPI_BASE + INTERRUPT_EXTENDED_SPI_MAX_COUNT : INTERRUPT_PHYSICAL_END)

// Both GICv2 register regions must cover at least their first 4 KiB page.
#define ARM64_GIC_REGION_MINIMUM    0x1000U

// Priorities and CPU target lists occupy one byte. Repeat a byte across a word.
#define ARM64_GIC_BYTE_MASK           0xffU
#define ARM64_GIC_DEFAULT_PRIORITIES  0xa0a0a0a0U

/**
 * @brief Checks whether a GIC ID is a shared peripheral interrupt (SPI) by the
 * GIC architecture's ID layout: a classic SPI (32..1019) or an extended SPI
 * (4096..5119).
 *
 * Firmware readers (ACPI tables, AML resources and the device tree) run before
 * the GIC is set up, so this only checks the layout. It cannot know whether
 * this controller has the ID, or whether this build has a table slot for it.
 * The GIC driver checks that later, when a driver asks for the interrupt. An
 * extended SPI passes here and is refused there when the controller does not
 * report it, or on a build without extended SPIs.
 *
 * @param id GIC interrupt ID as given by firmware.
 * @return true if the ID is in one of the two SPI ranges.
 */
static inline bool
Arm64GicIsSpiId(
    _In_ uint32_t id)
{
    if (id >= ARM64_GIC_SPI_BASE && id < ARM64_GIC_SPECIAL_ID_BASE) {
        return true;
    }
    return id >= INTERRUPT_EXTENDED_SPI_BASE &&
        id - INTERRUPT_EXTENDED_SPI_BASE < ARM64_GIC_EXTENDED_SPI_COUNT;
}

#endif //!__VALI_ARM64_GIC_IDS_H__
