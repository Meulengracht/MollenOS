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
 * ArchInterruptResolveGsiv for x86: how an ACPI interrupt (a GSIV and the
 * trigger and polarity of its descriptor) becomes an I/O APIC line
 * (docs/acpi-device-bus-design.md, D18).
 *
 * On x86 a GSIV is an ISA IRQ (0 to 15) or a GSI (Global System Interrupt,
 * an I/O APIC pin counted from the first I/O APIC). An ISA IRQ is the GSI
 * with the same number, unless the MADT holds an interrupt source override
 * for it. The override names the GSI the IRQ is wired to and its trigger and
 * polarity (ACPI 6.5, 5.2.12.5). RegisterInterruptOverride keeps the
 * overrides in GetMachine()->Overrides, which only changes during boot.
 * This hook applies them, so the line it gives back is the exact pin.
 */

#include <arch/interrupts.h>
#include <component/ic.h>
#include <debug.h>
#include <limits.h>
#include <machine.h>

// The flags an override decides. The rest (present, fixed, shared) stay as
// the descriptor gives them.
#define __OVERRIDE_FLAGS (INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY)

oserr_t
ArchInterruptResolveGsiv(
    _In_  uint32_t      gsiv,
    _In_  unsigned int  acpiFlags,
    _Out_ int*          lineOut,
    _Out_ unsigned int* acpiFlagsOut)
{
    const SystemInterruptOverride_t* entry;

    // Lines are int in the kernel. The caller checks that a controller owns
    // the line.
    if (gsiv > INT_MAX) {
        WARNING("ArchInterruptResolveGsiv: GSIV %u is out of range", gsiv);
        return OS_EINVALPARAMS;
    }

    // Unused entries have SourceLine -1, which no GSIV matches.
    for (int i = 0; i < GetMachine()->NumberOfOverrides; i++) {
        entry = &GetMachine()->Overrides[i];
        if (entry->SourceLine == (int)gsiv) {
            *lineOut = entry->DestinationLine;
            *acpiFlagsOut = (acpiFlags & ~__OVERRIDE_FLAGS) | (entry->OverrideFlags & __OVERRIDE_FLAGS);
            TRACE("ArchInterruptResolveGsiv: IRQ %u is overridden to GSI %d, flags 0x%x",
                  gsiv, *lineOut, *acpiFlagsOut);
            return OS_EOK;
        }
    }

    *lineOut = (int)gsiv;
    *acpiFlagsOut = acpiFlags;
    return OS_EOK;
}
