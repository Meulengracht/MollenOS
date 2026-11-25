/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * GPIO and clock controller requests from deviced.
 *
 * Every handler has the same shape: take the service lock and find the
 * device, run the request if the device serves, release the lock, then send
 * the answer. A device that is unknown or does not serve gives OS_ENOENT.
 *
 * deviced waits for each answer with its platform bus lock held, so these
 * handlers must never call deviced: such a call would hang until deviced's
 * 100 ms deadline. Everything they reach was checked for that:
 * - g_serviceLock and the firmware's CallLock. Neither is held by anything
 *   that calls deviced (see Locking at the top of main.c).
 * - The mailbox registers, mapped at setup. Accesses are plain loads and
 *   stores (DeviceIoRead and DeviceIoWrite), no system calls.
 * - The message page through the CPU address taken at setup. No DMA calls.
 * - The time helpers: DDKGetTimeUs (OSGetTime and a spinlock), DDKStallUs
 *   (OSStall) and usched_job_sleep_us (timespec_get and the job scheduler).
 * - Logging, which is the OSSysLogWrite system call.
 * - The gracht answer, which is sent to deviced without waiting for it.
 * The calls that do reach deviced (DeviceSetStage, DeviceGetResources, the
 * DMA functions and DeviceControllerEnable and Disable) run only from
 * registration, teardown and the cleanup job.
 */

#include <ddk/utils.h>

#include <ctt_clock_service_server.h>
#include <ctt_gpio_service_server.h>

#include "firmware.h"
#include "service.h"

// A failed send cannot be answered again. deviced runs into its own deadline
// for the request, so the line here only says why.
static void
__LogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("RPI-FW %u: sending the %s answer failed: %i", deviceId, answer, result);
    }
}

void
ctt_gpio_set_direction_invocation(
    _In_ struct gracht_message*        message,
    _In_ const uuid_t                  deviceId,
    _In_ const uint32_t                line,
    _In_ const enum ctt_gpio_direction direction,
    _In_ const uint32_t                value)
{
    RpiFirmware_t* firmware;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiServiceLockDevice(deviceId);
    if (firmware != NULL) {
        if (direction == CTT_GPIO_DIRECTION_INPUT || direction == CTT_GPIO_DIRECTION_OUTPUT) {
            oserr = RpiGpioSetDirection(firmware, line, direction == CTT_GPIO_DIRECTION_OUTPUT, value);
        } else {
            oserr = OS_EINVALPARAMS;
        }
    }
    RpiServiceUnlock();

    result = ctt_gpio_set_direction_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO direction", result);
}

void
ctt_gpio_set_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line,
    _In_ const uint32_t         value)
{
    RpiFirmware_t* firmware;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiServiceLockDevice(deviceId);
    if (firmware != NULL) {
        oserr = RpiGpioSetValue(firmware, line, value);
    }
    RpiServiceUnlock();

    result = ctt_gpio_set_value_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO level", result);
}

void
ctt_gpio_get_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    RpiFirmware_t* firmware;
    uint32_t       value = 0;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiServiceLockDevice(deviceId);
    if (firmware != NULL) {
        oserr = RpiGpioGetValue(firmware, line, &value);
    }
    RpiServiceUnlock();

    result = ctt_gpio_get_value_response(message, oserr, value);
    __LogUnsentAnswer(deviceId, "GPIO read", result);
}

void
ctt_clock_get_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    RpiFirmware_t* firmware;
    bool           enabled = false;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiServiceLockDevice(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockGetEnabled(firmware, clock, &enabled);
    }
    RpiServiceUnlock();

    result = ctt_clock_get_enabled_response(message, oserr, enabled ? 1 : 0);
    __LogUnsentAnswer(deviceId, "clock state", result);
}

void
ctt_clock_set_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock,
    _In_ const uint8_t          enabled)
{
    RpiFirmware_t* firmware;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiServiceLockDevice(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockSetEnabled(firmware, clock, enabled != 0);
    }
    RpiServiceUnlock();

    result = ctt_clock_set_enabled_response(message, oserr);
    __LogUnsentAnswer(deviceId, "clock switch", result);
}

void
ctt_clock_get_rate_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    RpiFirmware_t* firmware;
    uint64_t       rate = 0;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiServiceLockDevice(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockGetRate(firmware, clock, &rate);
    }
    RpiServiceUnlock();

    result = ctt_clock_get_rate_response(message, oserr, rate);
    __LogUnsentAnswer(deviceId, "clock rate", result);
}
