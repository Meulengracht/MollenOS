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
 *
 * deviced's part of a system shutdown (sys_device shutdown): every started
 * driver is asked to stop its hardware. See core/shutdown.c and
 * docs/system-shutdown-design.md, step 2.
 */

#ifndef __DEVICED_SHUTDOWN_H__
#define __DEVICED_SHUTDOWN_H__

#include <os/osdefs.h>
#include <os/types/power.h>

struct gracht_security_context;

// Longest time one driver has to answer its stop request.
#define DM_SHUTDOWN_DRIVER_LIMIT_MS 30000

// Longest time all drivers together have. A driver that is reached after
// this is not asked any more.
#define DM_SHUTDOWN_TOTAL_LIMIT_MS  120000

// How often the answer of a driver is checked while waiting for it.
#define DM_SHUTDOWN_POLL_MS         10

/**
 * @brief Stop every started driver for a system shutdown, then prepare the
 * power-off when kind asks for one.
 *
 * Only the first request runs the shutdown. From then on, deviced starts no
 * driver (DmDriversShutdownBegin). Each driver that has reported its endpoint
 * gets the driver contract's stop request, one driver at a time, in this
 * order:
 * 1. A driver goes before the driver of any device above one of its devices
 *    in the device registry (the ParentId links, DmDevicesDriverLinks). So
 *    USB devices stop before their USB host controller.
 * 2. A driver that serves no controller (GPIO, clock, pin, reset or the
 *    platform firmware) goes before a driver that does
 *    (DmControllerServedBy), unless its device is above the controller's
 *    device. The devices of the first may use the GPIO lines, clocks, pin
 *    states, reset lines and supplies of the second.
 * 3. Between drivers with no such order, the one that started last goes
 *    first.
 *
 * Each driver has DM_SHUTDOWN_DRIVER_LIMIT_MS to answer, and all of them
 * together DM_SHUTDOWN_TOTAL_LIMIT_MS. A driver that does not answer in time
 * is logged, and the next one is asked. The request job sleeps while it
 * waits, so deviced keeps answering the requests of the drivers that stop.
 *
 * When every driver was asked and kind is OSSYSTEMPOWER_OFF, a deviced that
 * runs the AML interpreter runs _PTS and turns the ACPI events off
 * (AcpiNamespacePowerOffPrepare, docs/acpi-device-bus-design.md D10). The
 * kernel then only writes the sleep registers. A reboot needs nothing. A
 * request after a finished shutdown does nothing, whatever its kind.
 *
 * @param caller Credentials of the request. The caller needs the
 *               POWER_CONTROL capability.
 * @param kind   OSSYSTEMPOWER_OFF or OSSYSTEMPOWER_REBOOT.
 * @return OS_EOK when every driver answered OS_EOK, or when a shutdown
 *         finished before. OS_EBUSY while a shutdown runs. OS_EPERMISSIONS
 *         for a caller without POWER_CONTROL. OS_EINVALPARAMS for another
 *         kind, and nothing is done. Otherwise the first error:
 *         OS_ETIMEOUT for a driver that did not answer in time or was not
 *         reached in time, OS_ECONNABORTED for a request that could not be
 *         sent or failed in the transport, OS_EPROTOCOL for an answer that
 *         did not decode, OS_EOOM when the order could not be worked out
 *         (the drivers are then stopped in reverse start order), the error
 *         a driver answered with, or the error of the power-off preparation.
 */
__EXTERN oserr_t
DmShutdown(
    _In_ const struct gracht_security_context* caller,
    _In_ unsigned int                          kind);

#endif //!__DEVICED_SHUTDOWN_H__
