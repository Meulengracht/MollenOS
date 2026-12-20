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
 * Clock controller requests from deviced (protocols/contracts/clock.gr).
 *
 * Every handler has the same shape: take the service lock and find the
 * clock block, run the request if the block serves, release the lock, then
 * send the answer. A device that is unknown, is not a clock block or does
 * not serve gives OS_ENOENT.
 *
 * deviced waits for each answer with a bus lock and its dependency lock
 * held, so these handlers must never call deviced. They reach only
 * g_serviceLock of device.c, the mapped registers (DeviceIoRead and
 * DeviceIoWrite are plain loads and stores), logging, and the gracht answer,
 * which is sent without waiting.
 */

#include <ddk/utils.h>

#include <ctt_clock_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_pins_service_server.h>

#include "clocks.h"
#include "device.h"
#include "gpio.h"

// A failed send cannot be answered again. deviced runs into its own deadline
// for the request, so the line here only says why.
static void
__LogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("RP1 %u: sending the %s answer failed: %i", deviceId, answer, result);
    }
}

void
ctt_clock_get_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    Rp1ClockBlock_t* block;
    bool             enabled = false;
    oserr_t          oserr = OS_ENOENT;
    int              result;

    block = Rp1DeviceLockClocks(deviceId);
    if (block != NULL) {
        oserr = Rp1ClocksGetEnabled(block, clock, &enabled);
    }
    Rp1DeviceUnlock();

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
    Rp1ClockBlock_t* block;
    oserr_t          oserr = OS_ENOENT;
    int              result;

    block = Rp1DeviceLockClocks(deviceId);
    if (block != NULL) {
        oserr = Rp1ClocksSetEnabled(block, clock, enabled != 0);
    }
    Rp1DeviceUnlock();

    result = ctt_clock_set_enabled_response(message, oserr);
    __LogUnsentAnswer(deviceId, "clock switch", result);
}

void
ctt_clock_get_rate_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    Rp1ClockBlock_t* block;
    uint64_t         rate = 0;
    oserr_t          oserr = OS_ENOENT;
    int              result;

    block = Rp1DeviceLockClocks(deviceId);
    if (block != NULL) {
        oserr = Rp1ClocksGetRate(block, clock, &rate);
    }
    Rp1DeviceUnlock();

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
    Rp1ClockBlock_t* block;
    uint64_t         rateAfter = 0;
    oserr_t          oserr = OS_ENOENT;
    int              result;

    block = Rp1DeviceLockClocks(deviceId);
    if (block != NULL) {
        oserr = Rp1ClocksSetMinRate(block, clock, rate, &rateAfter);
    }
    Rp1DeviceUnlock();

    result = ctt_clock_set_min_rate_response(message, oserr, rateAfter);
    __LogUnsentAnswer(deviceId, "clock minimum rate", result);
}

void
ctt_gpio_set_direction_invocation(
    _In_ struct gracht_message*        message,
    _In_ const uuid_t                  deviceId,
    _In_ const uint32_t                line,
    _In_ const enum ctt_gpio_direction direction,
    _In_ const uint32_t                value)
{
    Rp1GpioBlock_t* block;
    oserr_t         oserr = OS_ENOENT;
    int             result;

    block = Rp1DeviceLockGpio(deviceId);
    if (block != NULL) {
        if (direction == CTT_GPIO_DIRECTION_OUTPUT) {
            oserr = Rp1GpioSetDirection(block, line, 1, value);
        } else if (direction == CTT_GPIO_DIRECTION_INPUT) {
            oserr = Rp1GpioSetDirection(block, line, 0, 0);
        } else {
            oserr = OS_EINVALPARAMS;
        }
    }
    Rp1DeviceUnlock();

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
    Rp1GpioBlock_t* block;
    oserr_t         oserr = OS_ENOENT;
    int             result;

    block = Rp1DeviceLockGpio(deviceId);
    if (block != NULL) {
        oserr = Rp1GpioSetValue(block, line, value);
    }
    Rp1DeviceUnlock();

    result = ctt_gpio_set_value_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO level", result);
}

void
ctt_gpio_get_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    Rp1GpioBlock_t* block;
    uint32_t        value = 0;
    oserr_t         oserr = OS_ENOENT;
    int             result;

    block = Rp1DeviceLockGpio(deviceId);
    if (block != NULL) {
        oserr = Rp1GpioGetValue(block, line, &value);
    }
    Rp1DeviceUnlock();

    result = ctt_gpio_get_value_response(message, oserr, value);
    __LogUnsentAnswer(deviceId, "GPIO read", result);
}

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
ctt_pins_apply_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const char*            pin,
    _In_ const char*            function,
    _In_ const enum ctt_pin_bias bias)
{
    Rp1GpioBlock_t* block;
    oserr_t         oserr = OS_ENOENT;
    int             result;

    block = Rp1DeviceLockGpio(deviceId);
    if (block != NULL) {
        oserr = Rp1PinsApply(block, pin, function, (enum Rp1PinBias)bias);
    }
    Rp1DeviceUnlock();

    result = ctt_pins_apply_response(message, oserr);
    __LogUnsentAnswer(deviceId, "pin apply", result);
}

void
ctt_pins_restore_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const char*            pin)
{
    Rp1GpioBlock_t* block;
    oserr_t         oserr = OS_ENOENT;
    int             result;

    block = Rp1DeviceLockGpio(deviceId);
    if (block != NULL) {
        oserr = Rp1PinsRestore(block, pin);
    }
    Rp1DeviceUnlock();

    result = ctt_pins_restore_response(message, oserr);
    __LogUnsentAnswer(deviceId, "pin restore", result);
}
