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
 * ArchInterruptResolveGsiv for AArch64: how an ACPI interrupt (a GSIV and the
 * trigger and polarity of its descriptor) becomes a GIC line
 * (docs/acpi-device-bus-design.md, D18).
 *
 * On Arm the GSIV is the GIC interrupt ID, so the line is the GSIV. A device
 * line from firmware must be a shared peripheral interrupt (SPI), classic
 * (32 to 1019) or extended (4096 to 5119), and the interrupt table must have
 * a slot for it. The GIC can only be told level high or rising edge for an
 * SPI (GICD_ICFGR, ARM IHI 0069, 12.9.9). Active low and falling edge need an
 * inverter outside the GIC, which firmware would have to describe as active
 * high, so they are refused. ISA IRQs only exist on x86, so a GSIV that is marked
 * as one is refused too.
 */

#include <arch/interrupts.h>
#include <debug.h>

#include <arm64/gic-ids.h>
#include "gic-table.h"

oserr_t
ArchInterruptResolveGsiv(
    _In_  uint32_t      gsiv,
    _In_  unsigned int  acpiFlags,
    _Out_ int*          lineOut,
    _Out_ unsigned int* acpiFlagsOut)
{
    if (acpiFlags & INTERRUPT_ACPICONFORM_ISA_IRQ) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u with flags 0x%x is marked as an ISA IRQ, which only x86 has",
                gsiv, acpiFlags);
        return OS_EINVALPARAMS;
    }

    // SGIs and PPIs belong to one CPU, and IDs between the ranges or above
    // what this GIC reports have no table slot.
    if (!Arm64GicIsSpiId(gsiv) || !Arm64GicHasTableSlot(gsiv)) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u is not an SPI of this GIC", gsiv);
        return OS_EINVALPARAMS;
    }

    if (acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u is active low (%s), the GIC only takes active high",
                gsiv, (acpiFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level low" : "falling edge");
        return OS_ENOTSUPPORTED;
    }

    // Nothing in the firmware replaces the flags of a descriptor on Arm.
    *lineOut = (int)gsiv;
    *acpiFlagsOut = acpiFlags;
    return OS_EOK;
}
