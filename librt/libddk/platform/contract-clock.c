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
 * The adapter of the clock contract (protocols/contracts/clock.gr).
 *
 * Each handler finds the device and takes its ServeLock, so requests of
 * other devices of the module run at the same time. It takes the device's
 * table (OS_ENOENT for a device that is unknown or does not serve,
 * OS_ENOTSUPPORTED for a type without the table or the function), converts
 * the arguments of the request, calls the chip function with the device's
 * State, gives the device back and only then sends the answer. A failed send is
 * logged. See controller-contracts.h.
 */

#include <ctt_clock_service_server.h>
#include <os/syslog.h>

#include <ddk/platform/controller-module.h>

// Finds the clock table of a serving device and takes the device's
// ServeLock. OS_ENOENT: the driver has no such device or it does not serve,
// and deviceOut is NULL with nothing held. OS_ENOTSUPPORTED: its block type
// serves no clock requests, and the device is held. deviceOut goes back
// with PlatformControllerModuleUnlock in every case.
static oserr_t
__Lock(
    _In_  uuid_t                            deviceId,
    _Out_ PlatformControllerDevice_t**      deviceOut,
    _Out_ const PlatformClockOperations_t** operationsOut)
{
    PlatformControllerDevice_t* device;

    device = PlatformControllerModuleLock(deviceId);
    *deviceOut = device;
    if (device == NULL) {
        return OS_ENOENT;
    }
    if (device->Type->Clock == NULL) {
        return OS_ENOTSUPPORTED;
    }
    *operationsOut = device->Type->Clock;
    return OS_EOK;
}

void
ctt_clock_get_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    const PlatformClockOperations_t* operations;
    PlatformControllerDevice_t*      device;
    bool                             enabled = false;
    oserr_t                          oserr;
    int                              result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->GetEnabled == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->GetEnabled(device->State, clock, &enabled);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_clock_get_enabled_response(message, oserr, enabled ? 1 : 0);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "clock state", result);
}

void
ctt_clock_set_enabled_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock,
    _In_ const uint8_t          enabled)
{
    const PlatformClockOperations_t* operations;
    PlatformControllerDevice_t*      device;
    oserr_t                          oserr;
    int                              result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->SetEnabled == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->SetEnabled(device->State, clock, enabled != 0);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_clock_set_enabled_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "clock switch", result);
}

void
ctt_clock_get_rate_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock)
{
    const PlatformClockOperations_t* operations;
    PlatformControllerDevice_t*      device;
    uint64_t                         rate = 0;
    oserr_t                          oserr;
    int                              result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->GetRate == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->GetRate(device->State, clock, &rate);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_clock_get_rate_response(message, oserr, rate);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "clock rate", result);
}

void
ctt_clock_set_min_rate_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         clock,
    _In_ const uint64_t         rate)
{
    const PlatformClockOperations_t* operations;
    PlatformControllerDevice_t*      device;
    uint64_t                         rateAfter = 0;
    oserr_t                          oserr;
    int                              result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->SetMinRate == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->SetMinRate(device->State, clock, rate, &rateAfter);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_clock_set_min_rate_response(message, oserr, rateAfter);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "clock minimum rate", result);
}
