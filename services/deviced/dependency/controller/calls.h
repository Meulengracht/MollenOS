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
 * Requests from deviced to a GPIO or clock controller driver, each with a
 * deadline. This is the one way the GPIO lines (gpio.c) and the clock owner
 * (clock-owner.c) reach a controller driver. Each request:
 * 1. refuses a controller that has ended, with OS_ENOTCONNECTED, and sends
 *    nothing,
 * 2. sends the request and waits for the answer,
 * 3. ends the controller when the request found its driver gone
 *    (OS_ECONNABORTED), so later requests are refused in step 1,
 * 4. returns the status unchanged. The driver's own OS_ENOTSUPPORTED is
 *    passed on too. An owner that gives that code a meaning of its own
 *    changes it with DmOwnerDriverResult (owners/dependency.h).
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_CALLS_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_CALLS_H__

#include <os/osdefs.h>

/**
 * Longest time deviced waits for one answer from a controller driver.
 * Raspberry Pi firmware property calls through the mailbox complete in well
 * under a millisecond to a few milliseconds, including clock changes. 100 ms
 * leaves a wide margin for a busy driver process. The bound matters because
 * deviced waits with the dependency lock and the lock of a bus held, and
 * often the DMA lock too, so every device request in deviced waits as long as
 * this call does.
 */
#define DM_CONTROLLER_CALL_DEADLINE_MS 100

/**
 * How often the answer is checked while waiting. The job sleeps between
 * checks, so the service keeps running other work.
 */
#define DM_CONTROLLER_CALL_POLL_MS     1

/**
 * @brief Where a request goes: the controller driver's endpoint, and the
 * controller's device ID that the contracts take as their first argument.
 */
struct DmControllerTarget {
    uuid_t DriverHandle;
    uuid_t DeviceId;
};

struct DmController;

// Every function below sends one request to the driver of controller and
// waits for its answer. The dependency lock must be held.
// It returns the driver's own result, or one of these local errors:
// OS_ENOTCONNECTED when the controller has ended. Nothing is sent.
// OS_ECONNABORTED when the request could not be sent or the transport reports
// the request as failed. deviced treats this as a gone driver, and the
// controller ends.
// OS_ETIMEOUT when no answer arrived within DM_CONTROLLER_CALL_DEADLINE_MS.
// The request is abandoned, and a late answer is dropped.
// OS_EPROTOCOL when the answer could not be decoded.
// Output values are written only when the driver answered OS_EOK.

__EXTERN oserr_t
DmControllerGpioSetDirection(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             direction,
    _In_ uint32_t             value);

__EXTERN oserr_t
DmControllerGpioSetValue(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             value);

__EXTERN oserr_t
DmControllerGpioGetValue(
    _In_  struct DmController* controller,
    _In_  uint32_t             line,
    _Out_ uint32_t*            value);

__EXTERN oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled);

__EXTERN oserr_t
DmControllerClockSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock,
    _In_ int                  enabled);

__EXTERN oserr_t
DmControllerClockGetRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ uint64_t*            rate);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_CALLS_H__
