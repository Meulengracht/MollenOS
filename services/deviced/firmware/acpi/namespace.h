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
 * The ACPI namespace in deviced: the AML thread, its request queue and the
 * namespace setup (stage A3 of docs/acpi-device-bus-design.md, D12 and
 * D13). Only built in builds with ACPI support.
 *
 * ACPICA waits on semaphores, sleeps and runs methods that can take a long
 * time. So one job, the AML thread, makes every ACPICA call after the table
 * step (tables.c). Other code puts a request on a queue and waits for the
 * answer. Deferred work from ACPICA (AcpiOsExecute, for notify handlers and
 * GPE methods) goes on a second queue that the same thread runs between
 * requests. The one exception is ACPICA's SCI handler on x86, which runs on
 * the SCI job (sci.c), as ACPICA runs it at interrupt level next to the
 * interpreter. It only takes ACPICA's GPE and hardware locks and queues its
 * methods for the AML thread.
 */

#ifndef __FIRMWARE_ACPI_NAMESPACE_H__
#define __FIRMWARE_ACPI_NAMESPACE_H__

#include <firmware/acpi/acpica.h>
#include <os/types/acpi_pci.h>
#include <startup.h>

/**
 * @brief Loads the ACPI namespace on the AML thread. A startup step that runs
 * after AcpiTablesStart and before the PCI step.
 *
 * The first call starts the AML thread and asks it to set up the namespace:
 * PCI configuration access from the MCFG, the SystemMemory handler,
 * AcpiLoadTables, the _OSI strings, AcpiEnableSubsystem, the notify and
 * event handlers, AcpiInitializeObjects (which runs _INI and _REG), the
 * platform _OSC and the scan of the PCI roots. A method that fails does not
 * stop the setup. The step logs one summary line with the number of
 * namespace devices and of _INI and _STA methods that failed. Later calls
 * report the result of the first call, as the namespace is loaded once.
 *
 * @param result Caller-provided storage. Complete when the namespace is
 *               loaded or the system has no ACPI tables. Failed when the table
 *               step failed or a setup step before the PCI scan failed. The
 *               failure is logged.
 */
__EXTERN void
AcpiNamespaceStart(
    _Out_ struct DmStartupResult* result);

/**
 * @brief Answers a PCI query from the namespace (pci-roots.c) on the AML
 * thread, and waits for the answer.
 *
 * The query and result have the layout of os/types/acpi_pci.h, which
 * deviced's PCI code uses (bus/pci/acpi-query.h).
 *
 * @param query  The request.
 * @param result Receives the answer. Must be zero-initialized.
 * @return OS_EOK. OS_ENOENT when the item does not exist or the namespace is
 *         not loaded. OS_EINVALPARAMS for a bad query, or another error of
 *         the namespace lookup.
 */
__EXTERN oserr_t
AcpiNamespacePciQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result);

/**
 * @brief Prepares the ACPI sleep state S5 on the AML thread, and waits for it
 * (AcpiSleepPowerOffPrepare in sleep.c: _PTS, then the ACPI events off).
 * deviced's shutdown calls it for a power-off, after every driver stopped.
 *
 * @return OS_EOK, also when there is no namespace or no \_S5 and so nothing
 *         to prepare. OS_EUNKNOWN when ACPICA failed or the request could not
 *         be queued. Failures are logged.
 */
__EXTERN oserr_t
AcpiNamespacePowerOffPrepare(void);

struct AcpiNodeList;

/**
 * @brief Walks the namespace and lists every device with the role the ACPI
 * device bus gives it (devices.c). Runs on the AML thread only:
 * AcpiNamespaceListDevices (devices.h) queues it there.
 *
 * @param list The list to fill. Must be zero-initialized.
 * @return OS_EOK, OS_EOOM when the list could not grow, or OS_EPERMISSIONS
 *         when called outside the AML thread. Errors are logged.
 */
__EXTERN oserr_t
AcpiDevicesCollect(
    _InOut_ struct AcpiNodeList* list);

/**
 * @brief Tells whether the caller runs on the AML thread (namespace.c).
 *
 * @return 1 on the AML thread, 0 elsewhere or when it is not running.
 */
__EXTERN int
AcpiAmlThreadIsCurrent(void);

/**
 * @brief Installs the _OSI strings deviced answers yes to (osl.c). Called on
 * the AML thread before AcpiEnableSubsystem.
 */
__EXTERN void
AcpiOsiInstall(void);

/**
 * @brief Runs the platform-wide _OSC handshake on \_SB (osl.c). Called on the
 * AML thread after AcpiInitializeObjects. Failures are logged.
 */
__EXTERN void
AcpiInitializeOsc(void);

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

#endif //!__FIRMWARE_ACPI_NAMESPACE_H__
