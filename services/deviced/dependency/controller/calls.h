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
 * Requests from deviced to a GPIO, clock, pin, reset or power domain
 * controller driver, or to a platform firmware driver, each with a deadline.
 * This is the one way the GPIO lines (gpio.c), the clock owner
 * (clock-owner.c), the pin owner (pins-owner.c), the reset and power domain
 * owners (reset-owner.c, power-domain-owner.c) and the firmware requests
 * (firmware.c) reach a controller driver. Each request:
 * 1. refuses a controller that has ended, with OS_ENOTCONNECTED, and sends
 *    nothing,
 * 2. sends the request and waits for the answer,
 * 3. ends the controller when the request found its driver gone
 *    (OS_ECONNABORTED), so later requests are refused in step 1,
 * 4. returns the status unchanged. The driver's own OS_ENOTSUPPORTED is
 *    passed on too. An owner that gives that code a meaning of its own
 *    changes it with DmOwnerDriverResult (dependency/owners.h).
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_CALLS_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_CALLS_H__

#include <os/osdefs.h>

/**
 * Longest time deviced waits for one answer from a controller driver.
 * Raspberry Pi firmware property calls through the mailbox complete in well
 * under a millisecond to a few milliseconds, including clock changes. The
 * wait is much longer than that, because the answer also needs the driver
 * process to get its turn. With 100 ms a Pi 4 boot failed on 2026-12-21: the
 * firmware driver answered a clock state request too late while the network,
 * USB hub, SD host and V3D drivers started at the same time and the trace
 * log kept the serial line busy, so DevicePrepare of the scaler failed and
 * the display never started. 1000 ms leaves a wide margin for such a boot.
 * Linux waits 3 seconds for every firmware call (rpi_firmware_transaction).
 * The bound matters because deviced holds the controller's operation lock
 * while it waits (record.h), and these wait as long as the call does:
 * - The other requests of the device that made the call, which wait until
 *   the device is idle again (dependency/consumer/consumer.h).
 * - Every other operation on the same controller: an acquire, release or
 *   rate request of its clocks, reset lines, power domains or pin states, a
 *   GPIO line request, an interrupt route or connect, the display stop, and
 *   the pin restore of a disable of that controller.
 * - When the call is a GPIO request of a regulator, every other operation on
 *   that regulator (owners/regulator.c).
 * The dependency lock and the bus locks are not held, so requests of other
 * devices that use other controllers, and every request that needs no
 * controller, are served meanwhile.
 * The firmware display stop has its own, longer deadline below.
 */
#define DM_CONTROLLER_CALL_DEADLINE_MS 1000

/**
 * Longest time deviced waits for the answer to a firmware display stop
 * request (DmControllerFirmwareStopDisplay). Every other request waits
 * DM_CONTROLLER_CALL_DEADLINE_MS.
 * A Raspberry Pi firmware that has a picture up can take much longer than
 * 100 ms to answer the stop: on a Pi 4 with a screen (2026-12-20) it gave no
 * answer within 20 ms and then nothing for at least 240 ms more. The firmware
 * driver gives the firmware 3 seconds (RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US),
 * as Linux does for every firmware call. The extra 500 ms here cover IPC and
 * scheduling of the driver.
 * The operation lock of the firmware controller stays held for the whole
 * wait, and neither the dependency lock nor a bus lock, so everything that
 * DM_CONTROLLER_CALL_DEADLINE_MS lists may wait up to this long. That is
 * accepted because the display driver sends the stop once when it starts,
 * and a slow answer comes only when the firmware has a picture to take down.
 */
#define DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS 3500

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
// waits for its answer. Hold the controller's OperationLock (record.h), and
// neither the dependency lock nor a bus lock. The caller keeps the record
// alive as a user or a call in flight.
// It returns the driver's own result, or one of these local errors:
// OS_ENOTCONNECTED when the controller has ended. Nothing is sent.
// OS_ECONNABORTED when the request could not be sent or the transport reports
// the request as failed. deviced treats this as a gone driver, and the
// controller ends.
// OS_ETIMEOUT when no answer arrived within DM_CONTROLLER_CALL_DEADLINE_MS,
// or within DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS for the display stop.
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

// minimum is the lowest acceptable rate in Hz. rate receives the rate the
// clock has afterwards, as the driver answered it.
__EXTERN oserr_t
DmControllerClockSetMinRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _In_  uint64_t             minimum,
    _Out_ uint64_t*            rate);

// Asks the platform firmware to stop driving the display. controller must
// have DEVICE_CONTROLLER_FIRMWARE enabled. Waits up to
// DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS for the answer.
__EXTERN oserr_t
DmControllerFirmwareStopDisplay(
    _In_ struct DmController* controller);

// Asks how the interrupt of a GpioInt pin reaches the CPU (stage N3 of
// docs/acpi-input-design.md). flags holds the DEVICE_CONNECTION_GPIO_*
// bits of the pin. On OS_EOK, kind is the route (1, direct) and
// resourceIndex the interrupt resource of the controller's device that
// carries the pin. OS_ENOTSUPPORTED from the driver means no route.
__EXTERN oserr_t
DmControllerGpioInterruptRoute(
    _In_  struct DmController* controller,
    _In_  uint32_t             pin,
    _In_  uint32_t             flags,
    _Out_ uint32_t*            kind,
    _Out_ uint32_t*            resourceIndex);

// Has the driver set up the hardware between a routed pin and its line.
// line is the GSIV the consumer gets.
__EXTERN oserr_t
DmControllerGpioInterruptConnect(
    _In_ struct DmController* controller,
    _In_ uint32_t             pin,
    _In_ uint32_t             flags,
    _In_ uint32_t             line);

// Pin bias values matching ctt_pin_bias in contracts/pins.gr.
#define DM_PIN_BIAS_UNCHANGED 0U
#define DM_PIN_BIAS_NONE      1U
#define DM_PIN_BIAS_PULL_UP   2U
#define DM_PIN_BIAS_PULL_DOWN 3U

// Undoes DmControllerGpioInterruptConnect.
__EXTERN oserr_t
DmControllerGpioInterruptDisconnect(
    _In_ struct DmController* controller,
    _In_ uint32_t             pin);

// Applies one pin function and bias setting through contracts/pins.gr.
__EXTERN oserr_t
DmControllerPinsApply(
    _In_ struct DmController* controller,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ uint32_t             bias);

// Restores the saved register values of one pin through contracts/pins.gr.
__EXTERN oserr_t
DmControllerPinsRestore(
    _In_ struct DmController* controller,
    _In_ const char*          pin);

// Puts one reset line into reset through contracts/reset.gr. line is the
// cell of the consumer's "resets" reference.
__EXTERN oserr_t
DmControllerResetAssert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line);

// Lets the device on one reset line run through contracts/reset.gr.
__EXTERN oserr_t
DmControllerResetDeassert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line);

// Switches one power domain on or off through contracts/power_domain.gr.
// domain is the cell of the consumer's "power-domains" reference.
__EXTERN oserr_t
DmControllerPowerDomainSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             domain,
    _In_ int                  enabled);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_CALLS_H__
