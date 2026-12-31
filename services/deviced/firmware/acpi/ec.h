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
 * ACPI Embedded Controller (ECDT / PNP0C09) interface internal to
 * services/deviced/firmware/acpi/. Handles EmbeddedControl operation regions,
 * EC command/data transactions, and EC GPE _Qxx query dispatch.
 */

#ifndef __FIRMWARE_ACPI_EC_H__
#define __FIRMWARE_ACPI_EC_H__

#include <firmware/acpi/acpica.h>
#include <os/osdefs.h>

/**
 * @brief Reads the static ECDT table through FirmwareTableRead and installs
 * the EmbeddedControl operation region handler before _INI methods execute.
 * Runs on the AML thread after AcpiEventsInstall and before
 * AcpiInitializeObjects. A missing or invalid ECDT is logged and does not
 * stop namespace setup.
 */
__EXTERN void
AcpiEcInitializeEarly(void);

/**
 * @brief Walks the namespace for present PNP0C09 Embedded Controller devices.
 * Matching devices reconcile with any ECDT entry created earlier. New devices
 * read their Data (first) and Control (second) registers from _CRS and install
 * the EmbeddedControl handler. Runs on the AML thread after
 * AcpiInitializeObjects.
 */
__EXTERN void
AcpiEcBindDevices(void);

/**
 * @brief Installs GPE handlers and enables GPEs for every bound EC device.
 * Called on the AML thread only when the SCI is ready and the platform is not
 * hardware-reduced. Queues an initial _Qxx drain if the status register is
 * valid (not 0xFF) and reports SCI_EVT.
 */
__EXTERN void
AcpiEcEnableGpes(void);

/**
 * @brief Marks all Embedded Controllers stopped before entering S5 power-off so
 * no queued _Qxx work accesses hardware or re-enables a GPE. Runs on the AML
 * thread.
 */
__EXTERN void
AcpiEcStop(void);

#endif //!__FIRMWARE_ACPI_EC_H__
