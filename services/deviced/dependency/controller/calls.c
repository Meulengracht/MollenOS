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
#include <os/syslog.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <time.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/gpio.h>
#include <dependency/controller/record.h>
#include <ddk/service/request_wait.h>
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

/**
 * @brief One request to the driver of a controller. Name and Number only serve
 * the log lines: Number is the line, pin, clock or domain, or 0 for a request
 * that has none. DeadlineMs is the longest wait for the answer.
 *
 * Every request below takes the same steps: __RequestBegin, the generated
 * function that sends it, __ControllerAwaitWithin, the generated function that
 * reads the answer, and __RequestEnd. The gracht client knows a request by the
 * address of Message, so the structure must stay where it is until the end.
 */
struct __Request {
    struct DmController*     Controller;
    const char*              Name;
    uint32_t                 Number;
    uint32_t                 DeadlineMs;
    struct vali_link_message Message;
};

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

// Prepares a request that waits up to deadlineMs for its answer. An ended
// controller gets no request (OS_ENOTCONNECTED). Its state is read under the
// dependency lock, which the caller does not hold.
static oserr_t
__RequestBeginWithin(
    _Out_ struct __Request*    request,
    _In_  struct DmController* controller,
    _In_  const char*          name,
    _In_  uint32_t             number,
    _In_  uint32_t             deadlineMs)
{
    if (!DmControllerIsWorking(controller)) {
        return OS_ENOTCONNECTED;
    }

    *request = (struct __Request) {
        .Controller = controller,
        .Name = name,
        .Number = number,
        .DeadlineMs = deadlineMs,
        .Message = VALI_MSG_INIT_HANDLE(controller->Target.DriverHandle)
    };
    return OS_EOK;
}

// The same with the deadline that every request but the display stop uses,
// DM_CONTROLLER_CALL_DEADLINE_MS.
static oserr_t
__RequestBegin(
    _Out_ struct __Request*    request,
    _In_  struct DmController* controller,
    _In_  const char*          name,
    _In_  uint32_t             number)
{
    return __RequestBeginWithin(request, controller, name, number, DM_CONTROLLER_CALL_DEADLINE_MS);
}

// Waits for the answer to a request, for the time that __RequestBegin set.
// sent is the result of sending the request.
//
// A request that could not be sent never gets an answer. It is reported as
// OS_ECONNABORTED, which deviced reads as a driver that is gone, and which
// ends the controller. So does a wait that the transport ended.
static oserr_t
__ControllerAwaitWithin(
    _In_ struct __Request* request,
    _In_ int               sent)
{
    oserr_t status;

    if (sent != 0) {
        WARNING("__ControllerAwaitWithin: %s %u for device %u could not be sent (%i)",
                request->Name, request->Number, request->Controller->Target.DeviceId, sent);
        status = OS_ECONNABORTED;
    } else {
        status = __ControllerWait(&request->Message.base, request->Name, request->DeadlineMs);
    }
    return DmControllerEndIfDriverLost(request->Controller, status);
}

// An answer that arrived but does not decode is a protocol error of the
// driver. The driver itself is still there, so the controller stays enabled.
static oserr_t
__ControllerUndecoded(
    _In_ const struct __Request* request)
{
    ERROR("__ControllerUndecoded: answer to %s %u for device %u could not be decoded (%u)",
          request->Name, request->Number, request->Controller->Target.DeviceId, OS_EPROTOCOL);
    return OS_EPROTOCOL;
}

// Turns an answer into the result of the request. decoded is the result of
// reading it, and result is what the driver answered.
static oserr_t
__RequestEnd(
    _In_ struct __Request* request,
    _In_ int               decoded,
    _In_ oserr_t           result)
{
    if (decoded != 0) {
        return __ControllerUndecoded(request);
    }
    return DmControllerEndIfDriverLost(request->Controller, result);
}

oserr_t
DmControllerGpioSetDirection(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             direction,
    _In_ uint32_t             value)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "gpio set_direction", line);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_gpio_set_direction(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        line,
        (enum ctt_gpio_direction)direction,
        value
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_set_direction_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerGpioSetValue(
    _In_ struct DmController* controller,
    _In_ uint32_t             line,
    _In_ uint32_t             value)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "gpio set_value", line);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_gpio_set_value(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, line, value);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_set_value_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerGpioGetValue(
    _In_  struct DmController* controller,
    _In_  uint32_t             line,
    _Out_ uint32_t*            value)
{
    struct __Request request;
    uint32_t         level;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "gpio get_value", line);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_gpio_get_value(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, line);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_get_value_result(GetGrachtClient(), &request.Message.base, &result, &level);
    status = __RequestEnd(&request, decoded, result);
    if (status == OS_EOK) {
        *value = level;
    }
    return status;
}

oserr_t
DmControllerGpioInterruptRoute(
    _In_  struct DmController* controller,
    _In_  uint32_t             pin,
    _In_  uint32_t             flags,
    _Out_ uint32_t*            kind,
    _Out_ uint32_t*            resourceIndex)
{
    struct __Request    request;
    enum ctt_gpio_route route;
    uint32_t            index;
    oserr_t             result;
    oserr_t             status;
    int                 sent;
    int                 decoded;

    status = __RequestBegin(&request, controller, "gpio interrupt_route", pin);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_gpio_interrupt_route(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        pin,
        flags
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_interrupt_route_result(GetGrachtClient(), &request.Message.base, &result, &route, &index);
    status = __RequestEnd(&request, decoded, result);
    if (status == OS_EOK) {
        *kind = (uint32_t)route;
        *resourceIndex = index;
    }
    return status;
}

oserr_t
DmControllerGpioInterruptConnect(
    _In_ struct DmController* controller,
    _In_ uint32_t             pin,
    _In_ uint32_t             flags,
    _In_ uint32_t             line)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "gpio interrupt_connect", pin);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_gpio_interrupt_connect(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        pin,
        flags,
        line
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_interrupt_connect_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerGpioInterruptDisconnect(
    _In_ struct DmController* controller,
    _In_ uint32_t             pin)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "gpio interrupt_disconnect", pin);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_gpio_interrupt_disconnect(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, pin);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_gpio_interrupt_disconnect_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerClockGetEnabled(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ int*                 enabled)
{
    struct __Request request;
    uint8_t          running;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "clock get_enabled", clock);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_clock_get_enabled(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, clock);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_get_enabled_result(GetGrachtClient(), &request.Message.base, &result, &running);
    status = __RequestEnd(&request, decoded, result);
    if (status == OS_EOK) {
        *enabled = running != 0;
    }
    return status;
}

oserr_t
DmControllerClockSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock,
    _In_ int                  enabled)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "clock set_enabled", clock);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_clock_set_enabled(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        clock,
        enabled ? 1 : 0
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_set_enabled_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerClockGetRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _Out_ uint64_t*            rate)
{
    struct __Request request;
    uint64_t         hertz;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "clock get_rate", clock);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_clock_get_rate(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, clock);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_get_rate_result(GetGrachtClient(), &request.Message.base, &result, &hertz);
    status = __RequestEnd(&request, decoded, result);
    if (status == OS_EOK) {
        *rate = hertz;
    }
    return status;
}

oserr_t
DmControllerClockSetMinRate(
    _In_  struct DmController* controller,
    _In_  uint32_t             clock,
    _In_  uint64_t             minimum,
    _Out_ uint64_t*            rate)
{
    struct __Request request;
    uint64_t         hertz;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "clock set_min_rate", clock);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_clock_set_min_rate(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        clock,
        minimum
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_clock_set_min_rate_result(GetGrachtClient(), &request.Message.base, &result, &hertz);
    status = __RequestEnd(&request, decoded, result);
    if (status == OS_EOK) {
        *rate = hertz;
    }
    return status;
}

// The firmware request names no line or clock. The log lines of the shared
// steps show 0 in their place. The firmware may take long to answer the stop
// while it has a picture up, so this request waits
// DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS (see calls.h).
oserr_t
DmControllerFirmwareStopDisplay(
    _In_ struct DmController* controller)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBeginWithin(
        &request,
        controller,
        "firmware stop_display",
        0,
        DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS
    );
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_firmware_stop_display(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_firmware_stop_display_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerPinsApply(
    _In_ struct DmController* controller,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ uint32_t             bias)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "pins apply", 0);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_pins_apply(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        pin,
        function,
        (enum ctt_pin_bias)bias
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_pins_apply_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerPinsRestore(
    _In_ struct DmController* controller,
    _In_ const char*          pin)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "pins restore", 0);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_pins_restore(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, pin);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_pins_restore_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerResetAssert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "reset assert", line);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_reset_assert(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, line);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_reset_assert_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerResetDeassert(
    _In_ struct DmController* controller,
    _In_ uint32_t             line)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "reset deassert", line);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_reset_deassert(GetGrachtClient(), &request.Message.base, controller->Target.DeviceId, line);
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_reset_deassert_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}

oserr_t
DmControllerPowerDomainSetEnabled(
    _In_ struct DmController* controller,
    _In_ uint32_t             domain,
    _In_ int                  enabled)
{
    struct __Request request;
    oserr_t          result;
    oserr_t          status;
    int              sent;
    int              decoded;

    status = __RequestBegin(&request, controller, "power domain set_enabled", domain);
    if (status != OS_EOK) {
        return status;
    }

    sent = ctt_power_domain_set_enabled(
        GetGrachtClient(),
        &request.Message.base,
        controller->Target.DeviceId,
        domain,
        enabled ? 1 : 0
    );
    status = __ControllerAwaitWithin(&request, sent);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_power_domain_set_enabled_result(GetGrachtClient(), &request.Message.base, &result);
    return __RequestEnd(&request, decoded, result);
}
