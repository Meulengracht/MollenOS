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
 * The log of the ACPI device bus (bus-log.c). bus.c calls it while it runs
 * its startup step. The calls only read: the list of the walk, and the
 * published devices through AcpiBusDeviceAt.
 *
 * Only built in builds with ACPI support.
 */

#ifndef __DEVICED_BUS_ACPI_BUS_LOG_H__
#define __DEVICED_BUS_ACPI_BUS_LOG_H__

#include <os/osdefs.h>

struct AcpiNodeList;

/**
 * @brief Logs what the walk found: every device, its resources, the devices
 * that are not published, the failures and both summaries. Also called after
 * a failed publication, so the log shows how far it got.
 *
 * @param nodes The list of the walk.
 */
__EXTERN void
AcpiBusLogDevices(
    _In_ const struct AcpiNodeList* nodes);

/**
 * @brief Logs the DMA route of every published device and the summary of the
 * routes. The routes must have been worked out.
 *
 * @param nodes The list of the walk.
 */
__EXTERN void
AcpiBusLogDma(
    _In_ const struct AcpiNodeList* nodes);

/**
 * @brief Logs the devices that wait for their controllers. Logs nothing when
 * no device waits.
 *
 * @param nodes The list of the walk.
 */
__EXTERN void
AcpiBusLogWaiting(
    _In_ const struct AcpiNodeList* nodes);

#endif //!__DEVICED_BUS_ACPI_BUS_LOG_H__
