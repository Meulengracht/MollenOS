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
 * GPIO and clock controller requests and platform firmware requests from
 * deviced.
 *
 * Every handler has the same shape: take the service lock and find the
 * device, run the request if the device serves, release the lock, then send
 * the answer. A device that is unknown or does not serve gives OS_ENOENT.
 *
 * deviced waits for each answer with its platform bus lock held, so these
 * handlers must never call deviced: such a call would hang until deviced's
 * deadline for the request. That is 100 ms for a GPIO or clock request. The
 * display stop is the one request that may take longer: the firmware gets up
 * to 3 seconds to answer it, and deviced waits up to 3500 ms (see mailbox.h).
 * While it waits, the service lock and CallLock are held, so every other
 * request to this driver waits until the display stop has its answer.
 * Everything the handlers reach was checked for that:
 * - g_serviceLock and the firmware's CallLock. Neither is held by anything
 *   that calls deviced (see Locking at the top of device.c).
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
#include <ctt_firmware_service_server.h>
#include <ctt_gpio_service_server.h>

#include "firmware.h"
#include "device.h"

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

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        if (direction == CTT_GPIO_DIRECTION_INPUT || direction == CTT_GPIO_DIRECTION_OUTPUT) {
            oserr = RpiGpioSetDirection(firmware, line, direction == CTT_GPIO_DIRECTION_OUTPUT, value);
        } else {
            oserr = OS_EINVALPARAMS;
        }
    }
    RpiDeviceUnlock();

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

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiGpioSetValue(firmware, line, value);
    }
    RpiDeviceUnlock();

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

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiGpioGetValue(firmware, line, &value);
    }
    RpiDeviceUnlock();

    result = ctt_gpio_get_value_response(message, oserr, value);
    __LogUnsentAnswer(deviceId, "GPIO read", result);
}

// The firmware GPIO expander has no interrupts, and it is described by the
// Device Tree, so deviced never routes a pin through it. The three
// interrupt calls of the contract answer OS_ENOTSUPPORTED.
void
ctt_gpio_interrupt_route_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags)
{
    int result;
    (void)pin;
    (void)flags;

    result = ctt_gpio_interrupt_route_response(message, OS_ENOTSUPPORTED, CTT_GPIO_ROUTE_DIRECT, 0);
    __LogUnsentAnswer(deviceId, "GPIO interrupt route", result);
}

void
ctt_gpio_interrupt_connect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags,
    _In_ const uint32_t         line)
{
    int result;
    (void)pin;
    (void)flags;
    (void)line;

    result = ctt_gpio_interrupt_connect_response(message, OS_ENOTSUPPORTED);
    __LogUnsentAnswer(deviceId, "GPIO interrupt connect", result);
}

void
ctt_gpio_interrupt_disconnect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin)
{
    int result;
    (void)pin;

    result = ctt_gpio_interrupt_disconnect_response(message, OS_ENOTSUPPORTED);
    __LogUnsentAnswer(deviceId, "GPIO interrupt disconnect", result);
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

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockGetEnabled(firmware, clock, &enabled);
    }
    RpiDeviceUnlock();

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

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockSetEnabled(firmware, clock, enabled != 0);
    }
    RpiDeviceUnlock();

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

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockGetRate(firmware, clock, &rate);
    }
    RpiDeviceUnlock();

    result = ctt_clock_get_rate_response(message, oserr, rate);
    __LogUnsentAnswer(deviceId, "clock rate", result);
}

void
ctt_clock_set_min_rate_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock,
    _In_ const uint64_t         rate)
{
    RpiFirmware_t* firmware;
    uint64_t       rateAfter = 0;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiClockSetMinRate(firmware, clock, rate, &rateAfter);
    }
    RpiDeviceUnlock();

    result = ctt_clock_set_min_rate_response(message, oserr, rateAfter);
    __LogUnsentAnswer(deviceId, "clock minimum rate", result);
}

void
ctt_firmware_stop_display_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    RpiFirmware_t* firmware;
    oserr_t        oserr = OS_ENOENT;
    int            result;

    firmware = RpiDeviceLockServing(deviceId);
    if (firmware != NULL) {
        oserr = RpiFirmwareStopDisplay(firmware);
    }
    RpiDeviceUnlock();

    result = ctt_firmware_stop_display_response(message, oserr);
    __LogUnsentAnswer(deviceId, "display stop", result);
}
