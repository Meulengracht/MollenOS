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
 *
 * Callers hold the operation lock of the controller while a request is out
 * (record.h), and neither the dependency lock nor a bus lock. A device
 * request makes it with its device marked busy. The release of a device that
 * leaves the registry marks the device busy in the same way. A device
 * request that turns DMA on makes no such request, so the DMA lock is never
 * held here. Who waits while a request is out is listed in calls.h. A
 * controller driver must not send deviced a request that waits for one of
 * those while it handles a request: deviced would answer it only after the
 * deadline. The deadline bounds the damage of a driver that breaks this
 * rule, hangs or died without deviced noticing.
 */

#include <ddk/devices/connections.h>
#include <ddk/utils.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <time.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/gpio.h>
#include <dependency/controller/record.h>
#include <ddk/request-wait.h>
#include <time-point.h>

#include <ctt_clock_service_client.h>
#include <ctt_firmware_service_client.h>
#include <ctt_gpio_service_client.h>
#include <ctt_pins_service_client.h>
#include <ctt_power_domain_service_client.h>
#include <ctt_reset_service_client.h>

// gpio.h defines the line directions for code that must not see the contract.
// They are sent as the contract's values, so both must be equal.
_Static_assert(DM_GPIO_INPUT == CTT_GPIO_DIRECTION_INPUT,
               "DM_GPIO_INPUT must equal CTT_GPIO_DIRECTION_INPUT");
_Static_assert(DM_GPIO_OUTPUT == CTT_GPIO_DIRECTION_OUTPUT,
               "DM_GPIO_OUTPUT must equal CTT_GPIO_DIRECTION_OUTPUT");

// The ACPI bus passes the flags of a GpioInt connection as they are kept
// (ddk/devices/connections.h), which must be the contract's values.
_Static_assert(DEVICE_CONNECTION_GPIO_LEVEL == CTT_GPIO_INTERRUPT_FLAGS_LEVEL &&
               DEVICE_CONNECTION_GPIO_ACTIVE_LOW == CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_LOW &&
               DEVICE_CONNECTION_GPIO_ACTIVE_BOTH == CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_BOTH &&
               DEVICE_CONNECTION_GPIO_SHARED == CTT_GPIO_INTERRUPT_FLAGS_SHARED &&
               DEVICE_CONNECTION_GPIO_WAKE == CTT_GPIO_INTERRUPT_FLAGS_WAKE,
               "the GpioInt flags must equal ctt_gpio_interrupt_flags");

_Static_assert(DM_PIN_BIAS_UNCHANGED == CTT_PIN_BIAS_UNCHANGED &&
               DM_PIN_BIAS_NONE == CTT_PIN_BIAS_NONE &&
               DM_PIN_BIAS_PULL_UP == CTT_PIN_BIAS_PULL_UP &&
               DM_PIN_BIAS_PULL_DOWN == CTT_PIN_BIAS_PULL_DOWN,
               "the pin bias values must equal ctt_pin_bias");

// Waits up to deadlineMs milliseconds from now for the answer.
static oserr_t
__ControllerWait(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request,
    _In_ uint32_t                       deadlineMs)
{
    struct timespec deadline;

    // RequestWait takes a time on the monotonic clock.
    if (DmTimeFromNow((uint64_t)deadlineMs * DM_USEC_PER_MSEC, &deadline) != TIME_MONOTONIC) {
        ERROR("__ControllerWait: %s could not read the clock", request);
        RequestAbandon(context, request);
        return OS_EUNKNOWN;
    }
    return RequestWait(context, request, &deadline, DM_CONTROLLER_CALL_POLL_MS);
}

// Both halves of a request share these two steps. The request name and the
// line or clock number only serve the log line. deadlineMs is the longest
// wait for the answer, in milliseconds.
//
// A request that could not be sent never gets an answer. It is reported as
// OS_ECONNABORTED, which deviced reads as a driver that is gone.
static oserr_t
__ControllerAwaitWithin(
    _In_ int                              sent,
    _In_ struct gracht_message_context*   context,
    _In_ const struct DmControllerTarget* target,
    _In_ const char*                      request,
    _In_ uint32_t                         number,
    _In_ uint32_t                         deadlineMs)
{
    if (sent != 0) {
        WARNING("__ControllerAwaitWithin: %s %u for device %u could not be sent (%i)",
                request, number, target->DeviceId, sent);
        return OS_ECONNABORTED;
    }
    return __ControllerWait(context, request, deadlineMs);
}

// The two steps with the deadline that every request but the display stop
// uses, DM_CONTROLLER_CALL_DEADLINE_MS.
static oserr_t
__ControllerAwait(
    _In_ int                              sent,
    _In_ struct gracht_message_context*   context,
    _In_ const struct DmControllerTarget* target,
    _In_ const char*                      request,
    _In_ uint32_t                         number)
{
    return __ControllerAwaitWithin(sent, context, target, request, number, DM_CONTROLLER_CALL_DEADLINE_MS);
}

// An answer that arrived but does not decode is a protocol error of the
// driver. The driver itself is still there, so the controller stays enabled.
static oserr_t
__ControllerUndecoded(
    _In_ const struct DmControllerTarget* target,
    _In_ const char*                      request,
    _In_ uint32_t                         number)
{
    ERROR("__ControllerUndecoded: answer to %s %u for device %u could not be decoded (%u)",
          request, number, target->DeviceId, OS_EPROTOCOL);
    return OS_EPROTOCOL;
}

static oserr_t
__SendGpioSetDirection(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         line,
    _In_ uint32_t                         direction,
    _In_ uint32_t                         value)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_gpio_set_direction(
        GetGrachtClient(),
        &msg.base,
        target->DeviceId,
        line,
        (enum ctt_gpio_direction)direction,
        value
    );
    status = __ControllerAwait(sent, &msg.base, target, "gpio set_direction", line);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_set_direction_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "gpio set_direction", line);
    }
    return result;
}

static oserr_t
__SendGpioSetValue(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         line,
    _In_ uint32_t                         value)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_gpio_set_value(GetGrachtClient(), &msg.base, target->DeviceId, line, value);
    status = __ControllerAwait(sent, &msg.base, target, "gpio set_value", line);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_set_value_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "gpio set_value", line);
    }
    return result;
}

static oserr_t
__SendGpioGetValue(
    _In_  const struct DmControllerTarget* target,
    _In_  uint32_t                         line,
    _Out_ uint32_t*                        value)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint32_t                 level;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_gpio_get_value(GetGrachtClient(), &msg.base, target->DeviceId, line);
    status = __ControllerAwait(sent, &msg.base, target, "gpio get_value", line);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_get_value_result(GetGrachtClient(), &msg.base, &result, &level);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "gpio get_value", line);
    }

    if (result == OS_EOK) {
        *value = level;
    }
    return result;
}

static oserr_t
__SendClockGetEnabled(
    _In_  const struct DmControllerTarget* target,
    _In_  uint32_t                         clock,
    _Out_ int*                             enabled)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint8_t                  running;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_clock_get_enabled(GetGrachtClient(), &msg.base, target->DeviceId, clock);
    status = __ControllerAwait(sent, &msg.base, target, "clock get_enabled", clock);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_get_enabled_result(GetGrachtClient(), &msg.base, &result, &running);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "clock get_enabled", clock);
    }

    if (result == OS_EOK) {
        *enabled = running != 0;
    }
    return result;
}

static oserr_t
__SendClockSetEnabled(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         clock,
    _In_ int                              enabled)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_clock_set_enabled(GetGrachtClient(), &msg.base, target->DeviceId, clock, enabled ? 1 : 0);
    status = __ControllerAwait(sent, &msg.base, target, "clock set_enabled", clock);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_set_enabled_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "clock set_enabled", clock);
    }
    return result;
}

static oserr_t
__SendClockGetRate(
    _In_  const struct DmControllerTarget* target,
    _In_  uint32_t                         clock,
    _Out_ uint64_t*                        rate)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint64_t                 hertz;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_clock_get_rate(GetGrachtClient(), &msg.base, target->DeviceId, clock);
    status = __ControllerAwait(sent, &msg.base, target, "clock get_rate", clock);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_get_rate_result(GetGrachtClient(), &msg.base, &result, &hertz);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "clock get_rate", clock);
    }

    if (result == OS_EOK) {
        *rate = hertz;
    }
    return result;
}

static oserr_t
__SendClockSetMinRate(
    _In_  const struct DmControllerTarget* target,
    _In_  uint32_t                         clock,
    _In_  uint64_t                         minimum,
    _Out_ uint64_t*                        rate)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint64_t                 hertz;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_clock_set_min_rate(GetGrachtClient(), &msg.base, target->DeviceId, clock, minimum);
    status = __ControllerAwait(sent, &msg.base, target, "clock set_min_rate", clock);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_set_min_rate_result(GetGrachtClient(), &msg.base, &result, &hertz);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "clock set_min_rate", clock);
    }

    if (result == OS_EOK) {
        *rate = hertz;
    }
    return result;
}

// The firmware request names no line or clock. The log lines of the shared
// steps show 0 in their place. The firmware may take long to answer the stop
// while it has a picture up, so this request waits
// DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS (see calls.h).
static oserr_t
__SendFirmwareStopDisplay(
    _In_ const struct DmControllerTarget* target)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_firmware_stop_display(GetGrachtClient(), &msg.base, target->DeviceId);
    status = __ControllerAwaitWithin(
        sent,
        &msg.base,
        target,
        "firmware stop_display",
        0,
        DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS
    );
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_firmware_stop_display_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "firmware stop_display", 0);
    }
    return result;
}

static oserr_t
__SendGpioInterruptRoute(
    _In_  const struct DmControllerTarget* target,
    _In_  uint32_t                         pin,
    _In_  uint32_t                         flags,
    _Out_ uint32_t*                        kind,
    _Out_ uint32_t*                        resourceIndex)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    enum ctt_gpio_route      route;
    uint32_t                 index;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_gpio_interrupt_route(GetGrachtClient(), &msg.base, target->DeviceId, pin, flags);
    status = __ControllerAwait(sent, &msg.base, target, "gpio interrupt_route", pin);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_interrupt_route_result(GetGrachtClient(), &msg.base, &result, &route, &index);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "gpio interrupt_route", pin);
    }

    if (result == OS_EOK) {
        *kind = (uint32_t)route;
        *resourceIndex = index;
    }
    return result;
}

static oserr_t
__SendGpioInterruptConnect(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         pin,
    _In_ uint32_t                         flags,
    _In_ uint32_t                         line)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_gpio_interrupt_connect(GetGrachtClient(), &msg.base, target->DeviceId, pin, flags, line);
    status = __ControllerAwait(sent, &msg.base, target, "gpio interrupt_connect", pin);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_interrupt_connect_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "gpio interrupt_connect", pin);
    }
    return result;
}

static oserr_t
__SendGpioInterruptDisconnect(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         pin)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_gpio_interrupt_disconnect(GetGrachtClient(), &msg.base, target->DeviceId, pin);
    status = __ControllerAwait(sent, &msg.base, target, "gpio interrupt_disconnect", pin);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_interrupt_disconnect_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "gpio interrupt_disconnect", pin);
    }
    return result;
}

// The first step of every request: an ended controller gets no request.
// State is read under the dependency lock, which the caller does not hold.
static oserr_t
__ControllerReachable(
    _In_ struct DmController* controller)
{
    if (!DmControllerIsWorking(controller)) {
        return OS_ENOTCONNECTED;
    }
    return OS_EOK;
}

oserr_t
DmControllerGpioSetDirection(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             direction,
    _In_ uint32_t             value)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioSetDirection(&controller->Target, line, direction, value);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerGpioSetValue(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             value)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioSetValue(&controller->Target, line, value);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerGpioGetValue(
    _In_  struct DmController* controller,
    _In_  uint32_t             line,
    _Out_ uint32_t*            value)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioGetValue(&controller->Target, line, value);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockGetEnabled(&controller->Target, clock, enabled);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerClockSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock,
    _In_ int                  enabled)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockSetEnabled(&controller->Target, clock, enabled);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerClockGetRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ uint64_t*            rate)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockGetRate(&controller->Target, clock, rate);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerClockSetMinRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _In_  uint64_t             minimum,
    _Out_ uint64_t*            rate)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockSetMinRate(&controller->Target, clock, minimum, rate);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerFirmwareStopDisplay(
    _In_ struct DmController* controller)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendFirmwareStopDisplay(&controller->Target);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerGpioInterruptRoute(
    _In_  struct DmController* controller,
    _In_  uint32_t             pin,
    _In_  uint32_t             flags,
    _Out_ uint32_t*            kind,
    _Out_ uint32_t*            resourceIndex)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioInterruptRoute(&controller->Target, pin, flags, kind, resourceIndex);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerGpioInterruptConnect(
    _In_ struct DmController* controller,
    _In_ uint32_t             pin,
    _In_ uint32_t             flags,
    _In_ uint32_t             line)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioInterruptConnect(&controller->Target, pin, flags, line);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerGpioInterruptDisconnect(
    _In_ struct DmController* controller,
    _In_ uint32_t             pin)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioInterruptDisconnect(&controller->Target, pin);
    return DmControllerEndIfDriverLost(controller, status);
}

static oserr_t
__SendPinsApply(
    _In_ const struct DmControllerTarget* target,
    _In_ const char*                      pin,
    _In_ const char*                      function,
    _In_ uint32_t                         bias)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_pins_apply(
        GetGrachtClient(),
        &msg.base,
        target->DeviceId,
        pin,
        function,
        (enum ctt_pin_bias)bias
    );
    status = __ControllerAwait(sent, &msg.base, target, "pins apply", 0);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_pins_apply_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "pins apply", 0);
    }
    return result;
}

static oserr_t
__SendPinsRestore(
    _In_ const struct DmControllerTarget* target,
    _In_ const char*                      pin)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_pins_restore(GetGrachtClient(), &msg.base, target->DeviceId, pin);
    status = __ControllerAwait(sent, &msg.base, target, "pins restore", 0);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_pins_restore_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "pins restore", 0);
    }
    return result;
}

oserr_t
DmControllerPinsApply(
    _In_ struct DmController* controller,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ uint32_t             bias)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendPinsApply(&controller->Target, pin, function, bias);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerPinsRestore(
    _In_ struct DmController* controller,
    _In_ const char*          pin)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendPinsRestore(&controller->Target, pin);
    return DmControllerEndIfDriverLost(controller, status);
}

static oserr_t
__SendResetAssert(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         line)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_reset_assert(GetGrachtClient(), &msg.base, target->DeviceId, line);
    status = __ControllerAwait(sent, &msg.base, target, "reset assert", line);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_reset_assert_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "reset assert", line);
    }
    return result;
}

static oserr_t
__SendResetDeassert(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         line)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_reset_deassert(GetGrachtClient(), &msg.base, target->DeviceId, line);
    status = __ControllerAwait(sent, &msg.base, target, "reset deassert", line);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_reset_deassert_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "reset deassert", line);
    }
    return result;
}

oserr_t
DmControllerResetAssert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendResetAssert(&controller->Target, line);
    return DmControllerEndIfDriverLost(controller, status);
}

oserr_t
DmControllerResetDeassert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendResetDeassert(&controller->Target, line);
    return DmControllerEndIfDriverLost(controller, status);
}

static oserr_t
__SendPowerDomainSetEnabled(
    _In_ const struct DmControllerTarget* target,
    _In_ uint32_t                         domain,
    _In_ int                              enabled)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    sent = ctt_power_domain_set_enabled(GetGrachtClient(), &msg.base, target->DeviceId, domain, enabled ? 1 : 0);
    status = __ControllerAwait(sent, &msg.base, target, "power domain set_enabled", domain);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_power_domain_set_enabled_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        return __ControllerUndecoded(target, "power domain set_enabled", domain);
    }
    return result;
}

oserr_t
DmControllerPowerDomainSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             domain,
    _In_ int                  enabled)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendPowerDomainSetEnabled(&controller->Target, domain, enabled);
    return DmControllerEndIfDriverLost(controller, status);
}
