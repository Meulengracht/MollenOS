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
 * The controller requests from deviced: GPIO requests for a GPIO block
 * (protocols/contracts/gpio.gr), reset and clock requests for a dvp block
 * (protocols/contracts/reset.gr, clock.gr), and power domain and reset
 * requests for a pm block (power_domain.gr, reset.gr).
 *
 * Every handler has the same shape: take the service lock and find the
 * block, run the request if the block serves, release the lock, then send
 * the answer. A device that is unknown, is not a block of the kind the
 * request needs, or does not serve gives OS_ENOENT.
 *
 * deviced waits for each answer with a bus lock and its dependency lock
 * held, so these handlers must never call deviced. They reach only the
 * service lock of the shared controller host, the mapped registers
 * (DeviceIoRead and DeviceIoWrite are plain loads and stores), logging, and
 * the gracht answer, which is sent without waiting.
 */

#include <ddk/utils.h>

#include <ctt_clock_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_power_domain_service_server.h>
#include <ctt_reset_service_server.h>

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
        ERROR("BRCM-SOC %u: sending the %s answer failed: %i", deviceId, answer, result);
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
    GioBlock_t* block;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockGpio(deviceId);
    if (block != NULL) {
        // The contract ignores value for an input.
        if (direction == CTT_GPIO_DIRECTION_OUTPUT) {
            oserr = GioSetDirection(block, line, 1, value);
        } else if (direction == CTT_GPIO_DIRECTION_INPUT) {
            oserr = GioSetDirection(block, line, 0, 0);
        } else {
            oserr = OS_EINVALPARAMS;
        }
    }
    BrcmSocDeviceUnlock();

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
    GioBlock_t* block;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockGpio(deviceId);
    if (block != NULL) {
        oserr = GioSetValue(block, line, value);
    }
    BrcmSocDeviceUnlock();

    result = ctt_gpio_set_value_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO level", result);
}

void
ctt_gpio_get_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    GioBlock_t* block;
    uint32_t    value = 0;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockGpio(deviceId);
    if (block != NULL) {
        oserr = GioGetValue(block, line, &value);
    }
    BrcmSocDeviceUnlock();

    result = ctt_gpio_get_value_response(message, oserr, value);
    __LogUnsentAnswer(deviceId, "GPIO read", result);
}

// The STB GPIO blocks are described by the Device Tree and the driver
// uses no interrupts, so deviced never routes a pin through it. The three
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
ctt_reset_assert_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    BrcmSocResetBlock_t block;
    oserr_t             oserr = OS_ENOENT;
    int                 result;

    block = BrcmSocDeviceLockReset(deviceId);
    if (block.Dvp != NULL) {
        oserr = DvpResetSet(block.Dvp, line, 1);
    } else if (block.Pm != NULL) {
        oserr = PmResetSet(block.Pm, line, 1);
    }
    BrcmSocDeviceUnlock();

    result = ctt_reset_assert_response(message, oserr);
    __LogUnsentAnswer(deviceId, "reset assert", result);
}

void
ctt_reset_deassert_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    BrcmSocResetBlock_t block;
    oserr_t             oserr = OS_ENOENT;
    int                 result;

    block = BrcmSocDeviceLockReset(deviceId);
    if (block.Dvp != NULL) {
        oserr = DvpResetSet(block.Dvp, line, 0);
    } else if (block.Pm != NULL) {
        oserr = PmResetSet(block.Pm, line, 0);
    }
    BrcmSocDeviceUnlock();

    result = ctt_reset_deassert_response(message, oserr);
    __LogUnsentAnswer(deviceId, "reset deassert", result);
}

void
ctt_clock_get_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    DvpBlock_t* block;
    int         enabled = 0;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockDvp(deviceId);
    if (block != NULL) {
        oserr = DvpClockGetEnabled(block, clock, &enabled);
    }
    BrcmSocDeviceUnlock();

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
    DvpBlock_t* block;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockDvp(deviceId);
    if (block != NULL) {
        oserr = DvpClockSetEnabled(block, clock, enabled != 0);
    }
    BrcmSocDeviceUnlock();

    result = ctt_clock_set_enabled_response(message, oserr);
    __LogUnsentAnswer(deviceId, "clock switch", result);
}

void
ctt_clock_get_rate_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    DvpBlock_t* block;
    uint64_t    rate = 0;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockDvp(deviceId);
    if (block != NULL) {
        oserr = DvpClockGetRate(block, clock, &rate);
    }
    BrcmSocDeviceUnlock();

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
    DvpBlock_t* block;
    uint64_t    rateAfter = 0;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = BrcmSocDeviceLockDvp(deviceId);
    if (block != NULL) {
        oserr = DvpClockSetMinRate(block, clock, rate, &rateAfter);
    }
    BrcmSocDeviceUnlock();

    result = ctt_clock_set_min_rate_response(message, oserr, rateAfter);
    __LogUnsentAnswer(deviceId, "clock minimum rate", result);
}

void
ctt_power_domain_set_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         domain,
    _In_ const uint8_t          enabled)
{
    PmBlock_t* block;
    oserr_t    oserr = OS_ENOENT;
    int        result;

    block = BrcmSocDeviceLockPm(deviceId);
    if (block != NULL) {
        oserr = PmDomainSetEnabled(block, domain, enabled != 0);
    }
    BrcmSocDeviceUnlock();

    result = ctt_power_domain_set_enabled_response(message, oserr);
    __LogUnsentAnswer(deviceId, "power domain switch", result);
}
