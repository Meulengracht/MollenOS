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
 * The adapter of the reset contract (protocols/contracts/reset.gr).
 *
 * Each handler finds the device and takes its ServeLock, so requests of
 * other devices of the module run at the same time. It takes the device's
 * table (OS_ENOENT for a device that is unknown or does not serve,
 * OS_ENOTSUPPORTED for a type without the table or the function), converts
 * the arguments of the request, calls the chip function with the device's
 * State, gives the device back and only then sends the answer. A failed send is
 * logged. See controller-contracts.h.
 */

#include <ctt_reset_service_server.h>
#include <ddk/utils.h>

#include <ddk/platform/controller-module.h>

// Finds the reset table of a serving device and takes the device's
// ServeLock. OS_ENOENT: the driver has no such device or it does not serve,
// and deviceOut is NULL with nothing held. OS_ENOTSUPPORTED: its block type
// serves no reset requests, and the device is held. deviceOut goes back
// with PlatformControllerModuleUnlock in every case.
static oserr_t
__Lock(
    _In_  uuid_t                            deviceId,
    _Out_ PlatformControllerDevice_t**      deviceOut,
    _Out_ const PlatformResetOperations_t** operationsOut)
{
    PlatformControllerDevice_t* device;

    device = PlatformControllerModuleLock(deviceId);
    *deviceOut = device;
    if (device == NULL) {
        return OS_ENOENT;
    }
    if (device->Type->Reset == NULL) {
        return OS_ENOTSUPPORTED;
    }
    *operationsOut = device->Type->Reset;
    return OS_EOK;
}

// assert and deassert differ only in the state they ask for.
static oserr_t
__SetReset(
    _In_ uuid_t   deviceId,
    _In_ uint32_t line,
    _In_ bool     asserted)
{
    const PlatformResetOperations_t* operations;
    PlatformControllerDevice_t*      device;
    oserr_t                          oserr;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->Set == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->Set(device->State, line, asserted);
        }
    }
    PlatformControllerModuleUnlock(device);
    return oserr;
}

void
ctt_reset_assert_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    oserr_t oserr;
    int     result;

    oserr = __SetReset(deviceId, line, true);
    result = ctt_reset_assert_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "reset assert", result);
}

void
ctt_reset_deassert_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    oserr_t oserr;
    int     result;

    oserr = __SetReset(deviceId, line, false);
    result = ctt_reset_deassert_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "reset deassert", result);
}
