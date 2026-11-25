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

#include "controller-calls.h"

#include <ctt_clock_service_client.h>
#include <ctt_gpio_service_client.h>

static int
__TimespecBefore(
    _In_ const struct timespec* first,
    _In_ const struct timespec* second)
{
    if (first->tv_sec != second->tv_sec) {
        return first->tv_sec < second->tv_sec;
    }
    return first->tv_nsec < second->tv_nsec;
}

static void
__TimespecAddMs(
    _InOut_ struct timespec* time,
    _In_    unsigned int     milliseconds)
{
    time->tv_sec += milliseconds / 1000;
    time->tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (time->tv_nsec >= 1000000000L) {
        time->tv_sec++;
        time->tv_nsec -= 1000000000L;
    }
}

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
    if (timespec_get(&deadline, TIME_UTC) != TIME_UTC) {
        ERROR("__ControllerWait: %s could not read the clock", request);
        __ControllerAbandon(context, request);
        return OS_EUNKNOWN;
    }
    __TimespecAddMs(&deadline, PLATFORM_CONTROLLER_CALL_DEADLINE_MS);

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

        if (!__TimespecBefore(&now, &deadline)) {
            // Forget the request so a late answer is dropped instead of being
            // matched against stack memory that no longer belongs to it.
            WARNING("__ControllerWait: %s got no answer within %u ms",
                    request, (uint32_t)PLATFORM_CONTROLLER_CALL_DEADLINE_MS);
            __ControllerAbandon(context, request);
            return OS_ETIMEOUT;
        }

        wake = now;
        __TimespecAddMs(&wake, PLATFORM_CONTROLLER_CALL_POLL_MS);
        if (__TimespecBefore(&deadline, &wake)) {
            wake = deadline;
        }

        if (usched_job_sleep(&wake) != 0) {
            ERROR("__ControllerWait: %s could not sleep until the next check", request);
            __ControllerAbandon(context, request);
            return OS_EUNKNOWN;
        }
    }
}

oserr_t
PlatformControllerGpioSetDirection(
    _In_ const struct PlatformControllerTarget* target,
    _In_ uint32_t                               line,
    _In_ uint32_t                               direction,
    _In_ uint32_t                               value)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;

    sent = ctt_gpio_set_direction(
        GetGrachtClient(),
        &msg.base,
        target->DeviceId,
        line,
        (enum ctt_gpio_direction)direction,
        value
    );
    if (sent != 0) {
        WARNING("PlatformControllerGpioSetDirection: device %u line %u could not be sent (%i)",
                target->DeviceId, line, sent);
        return OS_ECONNABORTED;
    }

    status = __ControllerWait(&msg.base, "gpio set_direction");
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_gpio_set_direction_result(GetGrachtClient(), &msg.base, &result) != 0) {
        ERROR("PlatformControllerGpioSetDirection: device %u line %u answer could not be decoded",
              target->DeviceId, line);
        return OS_EPROTOCOL;
    }
    return result;
}

oserr_t
PlatformControllerGpioSetValue(
    _In_ const struct PlatformControllerTarget* target,
    _In_ uint32_t                               line,
    _In_ uint32_t                               value)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;

    sent = ctt_gpio_set_value(GetGrachtClient(), &msg.base, target->DeviceId, line, value);
    if (sent != 0) {
        WARNING("PlatformControllerGpioSetValue: device %u line %u could not be sent (%i)",
                target->DeviceId, line, sent);
        return OS_ECONNABORTED;
    }

    status = __ControllerWait(&msg.base, "gpio set_value");
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_gpio_set_value_result(GetGrachtClient(), &msg.base, &result) != 0) {
        ERROR("PlatformControllerGpioSetValue: device %u line %u answer could not be decoded",
              target->DeviceId, line);
        return OS_EPROTOCOL;
    }
    return result;
}

oserr_t
PlatformControllerGpioGetValue(
    _In_  const struct PlatformControllerTarget* target,
    _In_  uint32_t                               line,
    _Out_ uint32_t*                              value)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint32_t                 level;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;

    sent = ctt_gpio_get_value(GetGrachtClient(), &msg.base, target->DeviceId, line);
    if (sent != 0) {
        WARNING("PlatformControllerGpioGetValue: device %u line %u could not be sent (%i)",
                target->DeviceId, line, sent);
        return OS_ECONNABORTED;
    }

    status = __ControllerWait(&msg.base, "gpio get_value");
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_gpio_get_value_result(GetGrachtClient(), &msg.base, &result, &level) != 0) {
        ERROR("PlatformControllerGpioGetValue: device %u line %u answer could not be decoded",
              target->DeviceId, line);
        return OS_EPROTOCOL;
    }

    if (result == OS_EOK) {
        *value = level;
    }
    return result;
}

oserr_t
PlatformControllerClockGetEnabled(
    _In_  const struct PlatformControllerTarget* target,
    _In_  uint32_t                               clock,
    _Out_ int*                                   enabled)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint8_t                  running;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;

    sent = ctt_clock_get_enabled(GetGrachtClient(), &msg.base, target->DeviceId, clock);
    if (sent != 0) {
        WARNING("PlatformControllerClockGetEnabled: device %u clock %u could not be sent (%i)",
                target->DeviceId, clock, sent);
        return OS_ECONNABORTED;
    }

    status = __ControllerWait(&msg.base, "clock get_enabled");
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_clock_get_enabled_result(GetGrachtClient(), &msg.base, &result, &running) != 0) {
        ERROR("PlatformControllerClockGetEnabled: device %u clock %u answer could not be decoded",
              target->DeviceId, clock);
        return OS_EPROTOCOL;
    }

    if (result == OS_EOK) {
        *enabled = running != 0;
    }
    return result;
}

oserr_t
PlatformControllerClockSetEnabled(
    _In_ const struct PlatformControllerTarget* target,
    _In_ uint32_t                               clock,
    _In_ int                                    enabled)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;

    sent = ctt_clock_set_enabled(GetGrachtClient(), &msg.base, target->DeviceId, clock, enabled ? 1 : 0);
    if (sent != 0) {
        WARNING("PlatformControllerClockSetEnabled: device %u clock %u could not be sent (%i)",
                target->DeviceId, clock, sent);
        return OS_ECONNABORTED;
    }

    status = __ControllerWait(&msg.base, "clock set_enabled");
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_clock_set_enabled_result(GetGrachtClient(), &msg.base, &result) != 0) {
        ERROR("PlatformControllerClockSetEnabled: device %u clock %u answer could not be decoded",
              target->DeviceId, clock);
        return OS_EPROTOCOL;
    }
    return result;
}

oserr_t
PlatformControllerClockGetRate(
    _In_  const struct PlatformControllerTarget* target,
    _In_  uint32_t                               clock,
    _Out_ uint64_t*                              rate)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(target->DriverHandle);
    uint64_t                 hertz;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;

    sent = ctt_clock_get_rate(GetGrachtClient(), &msg.base, target->DeviceId, clock);
    if (sent != 0) {
        WARNING("PlatformControllerClockGetRate: device %u clock %u could not be sent (%i)",
                target->DeviceId, clock, sent);
        return OS_ECONNABORTED;
    }

    status = __ControllerWait(&msg.base, "clock get_rate");
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_clock_get_rate_result(GetGrachtClient(), &msg.base, &result, &hertz) != 0) {
        ERROR("PlatformControllerClockGetRate: device %u clock %u answer could not be decoded",
              target->DeviceId, clock);
        return OS_EPROTOCOL;
    }

    if (result == OS_EOK) {
        *rate = hertz;
    }
    return result;
}
