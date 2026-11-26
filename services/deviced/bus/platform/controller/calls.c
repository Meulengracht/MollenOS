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
 * Requests from deviced to a GPIO or clock controller driver, each with a deadline.
 *
 * Callers hold the platform bus lock, and usually the DMA lock, while a
 * request is out. That is why a controller driver must never call deviced
 * while it handles one of these requests: deviced cannot answer it until the
 * request returns. The deadline bounds the damage of a driver that breaks
 * this rule, hangs or died without deviced noticing.
 */

#include <ddk/utils.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/usched/job.h>
#include <time.h>

#include <bus/platform/controller/calls.h>
#include <bus/platform/controller/gpio.h>
#include <bus/platform/controller/record.h>
#include <time-point.h>

#include <ctt_clock_service_client.h>
#include <ctt_gpio_service_client.h>

// gpio.h defines the line directions for code that must not see the contract.
// They are sent as the contract's values, so both must be equal.
_Static_assert(PLATFORM_GPIO_INPUT == CTT_GPIO_DIRECTION_INPUT,
               "PLATFORM_GPIO_INPUT must equal CTT_GPIO_DIRECTION_INPUT");
_Static_assert(PLATFORM_GPIO_OUTPUT == CTT_GPIO_DIRECTION_OUTPUT,
               "PLATFORM_GPIO_OUTPUT must equal CTT_GPIO_DIRECTION_OUTPUT");

static void
__ControllerAbandon(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request)
{
    // A failure here leaves the request tracked by the client. Its late answer
    // is then kept until the client is shut down, which costs memory only.
    if (gracht_client_abandon(GetGrachtClient(), context) != 0) {
        WARNING("__ControllerAbandon: %s could not be forgotten by the IPC client", request);
    }
}

static oserr_t
__ControllerWait(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request)
{
    struct timespec deadline;
    struct timespec now;
    struct timespec wake;
    int             status;

    // usched_job_sleep takes a UTC time point, so the deadline uses the same clock.
    if (DmTimeFromNow(PLATFORM_CONTROLLER_CALL_DEADLINE_MS * DM_USEC_PER_MSEC, &deadline) != TIME_UTC) {
        ERROR("__ControllerWait: %s could not read the clock", request);
        __ControllerAbandon(context, request);
        return OS_EUNKNOWN;
    }

    // The service loop receives the answer on another job. This job only
    // checks the request state, so it never takes the answer from that loop.
    for (;;) {
        status = gracht_client_get_status(GetGrachtClient(), context);
        if (status == GRACHT_MESSAGE_COMPLETED) {
            return OS_EOK;
        }

        if (status != GRACHT_MESSAGE_INPROGRESS) {
            // Inspecting a failed request does not consume it. Forget it, so
            // the client does not keep its record.
            WARNING("__ControllerWait: %s failed in the transport (%i)", request, status);
            __ControllerAbandon(context, request);
            return OS_ECONNABORTED;
        }

        if (timespec_get(&now, TIME_UTC) != TIME_UTC) {
            ERROR("__ControllerWait: %s could not read the clock", request);
            __ControllerAbandon(context, request);
            return OS_EUNKNOWN;
        }

        if (!DmTimeBefore(&now, &deadline)) {
            // Forget the request so a late answer is dropped instead of being
            // matched against stack memory that no longer belongs to it.
            WARNING("__ControllerWait: %s got no answer within %u ms",
                    request, (uint32_t)PLATFORM_CONTROLLER_CALL_DEADLINE_MS);
            __ControllerAbandon(context, request);
            return OS_ETIMEOUT;
        }

        wake = now;
        DmTimeAddUs(&wake, PLATFORM_CONTROLLER_CALL_POLL_MS * DM_USEC_PER_MSEC);
        if (DmTimeBefore(&deadline, &wake)) {
            wake = deadline;
        }

        if (usched_job_sleep(&wake) != 0) {
            ERROR("__ControllerWait: %s could not sleep until the next check", request);
            __ControllerAbandon(context, request);
            return OS_EUNKNOWN;
        }
    }
}

// Both halves of a request share these two steps. The request name and the
// line or clock number only serve the log line.
//
// A request that could not be sent never gets an answer. It is reported as
// OS_ECONNABORTED, which deviced reads as a driver that is gone.
static oserr_t
__ControllerAwait(
    _In_ int                                    sent,
    _In_ struct gracht_message_context*         context,
    _In_ const struct PlatformControllerTarget* target,
    _In_ const char*                            request,
    _In_ uint32_t                               number)
{
    if (sent != 0) {
        WARNING("__ControllerAwait: %s %u for device %u could not be sent (%i)",
                request, number, target->DeviceId, sent);
        return OS_ECONNABORTED;
    }
    return __ControllerWait(context, request);
}

// An answer that arrived but does not decode is a protocol error of the
// driver. The driver itself is still there, so the controller stays enabled.
static oserr_t
__ControllerUndecoded(
    _In_ const struct PlatformControllerTarget* target,
    _In_ const char*                            request,
    _In_ uint32_t                               number)
{
    ERROR("__ControllerUndecoded: answer to %s %u for device %u could not be decoded (%u)",
          request, number, target->DeviceId, OS_EPROTOCOL);
    return OS_EPROTOCOL;
}

static oserr_t
__SendGpioSetDirection(
    _In_ const struct PlatformControllerTarget* target,
    _In_ uint32_t                               line,
    _In_ uint32_t                               direction,
    _In_ uint32_t                               value)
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
    _In_ const struct PlatformControllerTarget* target,
    _In_ uint32_t                               line,
    _In_ uint32_t                               value)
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
    _In_  const struct PlatformControllerTarget* target,
    _In_  uint32_t                               line,
    _Out_ uint32_t*                              value)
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
    _In_  const struct PlatformControllerTarget* target,
    _In_  uint32_t                               clock,
    _Out_ int*                                   enabled)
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
    _In_ const struct PlatformControllerTarget* target,
    _In_ uint32_t                               clock,
    _In_ int                                    enabled)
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
    _In_  const struct PlatformControllerTarget* target,
    _In_  uint32_t                               clock,
    _Out_ uint64_t*                              rate)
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

// The first step of every request: an ended controller gets no request.
static oserr_t
__ControllerReachable(
    _In_ const struct PlatformController* controller)
{
    if (controller->State == PlatformControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    return OS_EOK;
}

oserr_t
PlatformControllerGpioSetDirection(
    _In_ struct PlatformController* controller,
    _In_ uint32_t                   line,
    _In_ uint32_t                   direction,
    _In_ uint32_t                   value)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioSetDirection(&controller->Target, line, direction, value);
    return PlatformControllerEndIfDriverLost(controller, status);
}

oserr_t
PlatformControllerGpioSetValue(
    _In_ struct PlatformController* controller,
    _In_ uint32_t                   line,
    _In_ uint32_t                   value)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioSetValue(&controller->Target, line, value);
    return PlatformControllerEndIfDriverLost(controller, status);
}

oserr_t
PlatformControllerGpioGetValue(
    _In_  struct PlatformController* controller,
    _In_  uint32_t                   line,
    _Out_ uint32_t*                  value)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendGpioGetValue(&controller->Target, line, value);
    return PlatformControllerEndIfDriverLost(controller, status);
}

oserr_t
PlatformControllerClockGetEnabled(
    _In_  struct PlatformController* controller,
    _In_  uint32_t                   clock,
    _Out_ int*                       enabled)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockGetEnabled(&controller->Target, clock, enabled);
    return PlatformControllerEndIfDriverLost(controller, status);
}

oserr_t
PlatformControllerClockSetEnabled(
    _In_ struct PlatformController* controller,
    _In_ uint32_t                   clock,
    _In_ int                        enabled)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockSetEnabled(&controller->Target, clock, enabled);
    return PlatformControllerEndIfDriverLost(controller, status);
}

oserr_t
PlatformControllerClockGetRate(
    _In_  struct PlatformController* controller,
    _In_  uint32_t                   clock,
    _Out_ uint64_t*                  rate)
{
    oserr_t status;

    status = __ControllerReachable(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendClockGetRate(&controller->Target, clock, rate);
    return PlatformControllerEndIfDriverLost(controller, status);
}
