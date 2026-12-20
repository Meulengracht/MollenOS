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
 * ACPI event and notify handler declarations internal to firmware/acpi/.
 */

#ifndef __FIRMWARE_ACPI_EVENTS_H__
#define __FIRMWARE_ACPI_EVENTS_H__

#include <firmware/acpi/acpica.h>
#include <os/osdefs.h>

/**
 * @brief Installs the global notify handler and the global event handler
 * (events.c). Both only log in this stage. Called on the AML thread before
 * AcpiInitializeObjects.
 *
 * @return AE_OK, or the first ACPICA error, which is also logged.
 */
__EXTERN ACPI_STATUS
AcpiEventsInstall(void);

/**
 * @brief Sets up the GPEs and the fixed power button (events.c). Called on
 * the AML thread once the namespace is set up, only when the SCI is ready
 * (sci.c) and the FADT is not hardware-reduced.
 *
 * Steps: every present device with a _PRW gets its GPE marked for wake;
 * AcpiUpdateAllGpes then enables every other GPE that has a _Lxx or _Exx
 * method; the fixed power button gets a handler that logs each press,
 * unless the FADT says the button is a control method device. Failures are
 * logged, and the setup goes on.
 */
__EXTERN void
AcpiEventsEnable(void);

/**
 * @brief Turns the fixed power button event off before S5 (events.c), when
 * AcpiEventsEnable installed its handler. Called on the AML thread.
 *
 * @return AE_OK, or the error of AcpiDisableEvent, which is also logged.
 */
__EXTERN ACPI_STATUS
AcpiEventsStop(void);

#endif //!__FIRMWARE_ACPI_EVENTS_H__
