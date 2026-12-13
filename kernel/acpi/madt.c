/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Reads the trigger mode and polarity bits of MADT interrupt entries
 * (interrupt source overrides and NMI entries). These helpers only read
 * static tables.
 */

#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#include <interrupts/interrupts.h>

// An interrupt that "conforms to the bus" is the SCI when it is the FADT's
// SCI interrupt, which is level triggered and active low. Every other one is
// an ISA interrupt, edge triggered and active high. Without an FADT there is
// no SCI.
static int
__IsSciInterrupt(
        _In_ int source)
{
    const ACPI_TABLE_FADT* fadt;

    if (AcpiTableGetFadt(&fadt) != OS_EOK) {
        return 0;
    }
    return source == (int)fadt->SciInterrupt;
}

int
AcpiGetPolarityMode(
        _In_ uint16_t intiFlags,
        _In_ int      source)
{
    // Parse the different polarity flags
    switch (intiFlags & ACPI_MADT_POLARITY_MASK) {
        case ACPI_MADT_POLARITY_CONFORMS: {
            return __IsSciInterrupt(source);
        } break;
        case ACPI_MADT_POLARITY_ACTIVE_HIGH:
            return 0;
        case ACPI_MADT_POLARITY_ACTIVE_LOW:
            return 1;
    }
    return 0;
}

int
AcpiGetTriggerMode(
        _In_ uint16_t intiFlags,
        _In_ int      source)
{
    // Parse the different trigger mode flags
    switch (intiFlags & ACPI_MADT_TRIGGER_MASK) {
        case ACPI_MADT_TRIGGER_CONFORMS: {
            return __IsSciInterrupt(source);
        } break;
        case ACPI_MADT_TRIGGER_EDGE:
            return 0;
        case ACPI_MADT_TRIGGER_LEVEL:
            return 1;
    }
    return 0;
}

unsigned int
ConvertAcpiFlagsToConformFlags(
        _In_ uint16_t intiFlags,
        _In_ int      source)
{
    unsigned int conformFlags = 0;

    if (AcpiGetPolarityMode(intiFlags, source) == 1) {
        conformFlags |= INTERRUPT_ACPICONFORM_POLARITY;
    }
    if (AcpiGetTriggerMode(intiFlags, source) == 1) {
        conformFlags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }
    return conformFlags;
}
