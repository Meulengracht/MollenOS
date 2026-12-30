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
 * The adapter of the pin contract (protocols/contracts/pins.gr).
 *
 * Each handler finds the device and takes its ServeLock, so requests of
 * other devices of the module run at the same time. It takes the device's
 * table (OS_ENOENT for a device that is unknown or does not serve,
 * OS_ENOTSUPPORTED for a type without the table or the function), converts
 * the arguments of the request, calls the chip function with the device's
 * State, gives the device back and only then sends the answer. A failed send is
 * logged. See controller-contracts.h.
 */

#include <ctt_pins_service_server.h>
#include <os/syslog.h>

#include <ddk/platform/controller-module.h>

// Finds the pin table of a serving device and takes the device's
// ServeLock. OS_ENOENT: the driver has no such device or it does not serve,
// and deviceOut is NULL with nothing held. OS_ENOTSUPPORTED: its block type
// serves no pin requests, and the device is held. deviceOut goes back
// with PlatformControllerModuleUnlock in every case.
static oserr_t
__Lock(
    _In_  uuid_t                           deviceId,
    _Out_ PlatformControllerDevice_t**     deviceOut,
    _Out_ const PlatformPinsOperations_t** operationsOut)
{
    PlatformControllerDevice_t* device;

    device = PlatformControllerModuleLock(deviceId);
    *deviceOut = device;
    if (device == NULL) {
        return OS_ENOENT;
    }
    if (device->Type->Pins == NULL) {
        return OS_ENOTSUPPORTED;
    }
    *operationsOut = device->Type->Pins;
    return OS_EOK;
}

// Converts the bias of the contract. Any other value is refused.
static oserr_t
__ConvertBias(
    _In_  enum ctt_pin_bias     bias,
    _Out_ enum PlatformPinBias* biasOut)
{
    switch (bias) {
        case CTT_PIN_BIAS_UNCHANGED: *biasOut = PlatformPinBiasUnchanged; return OS_EOK;
        case CTT_PIN_BIAS_NONE:      *biasOut = PlatformPinBiasNone; return OS_EOK;
        case CTT_PIN_BIAS_PULL_UP:   *biasOut = PlatformPinBiasPullUp; return OS_EOK;
        case CTT_PIN_BIAS_PULL_DOWN: *biasOut = PlatformPinBiasPullDown; return OS_EOK;
        default:                     return OS_EINVALPARAMS;
    }
}

void
ctt_pins_apply_invocation(
    _In_ struct gracht_message*  message,
    _In_ const uuid_t            deviceId,
    _In_ const char*             pin,
    _In_ const char*             function,
    _In_ const enum ctt_pin_bias bias)
{
    const PlatformPinsOperations_t* operations;
    PlatformControllerDevice_t*     device;
    enum PlatformPinBias            platformBias;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->Apply == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = __ConvertBias(bias, &platformBias);
            if (oserr == OS_EOK) {
                oserr = operations->Apply(device->State, pin, function, platformBias);
            }
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_pins_apply_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "pin apply", result);
}

void
ctt_pins_restore_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const char*            pin)
{
    const PlatformPinsOperations_t* operations;
    PlatformControllerDevice_t*     device;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->Restore == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->Restore(device->State, pin);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_pins_restore_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "pin restore", result);
}
