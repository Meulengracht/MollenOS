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
 * Wrappers for OSIOCTLREQUEST_GPIO_LINE. See ddk/devices/gpio-line.h.
 */

#include <ddk/devices/gpio-line.h>
#include <ddk/utils.h>
#include <os/device.h>
#include <string.h>

// Fills a request for line, and checks what deviced would refuse anyway, so
// a broken call is logged in the driver that made it.
static oserr_t
__LineRequestBuild(
    _In_  const DeviceGpioLine_t*       line,
    _In_  enum DeviceGpioLineOperation  operation,
    _In_  uint32_t                      level,
    _Out_ struct DeviceGpioLineRequest* request)
{
    size_t length;

    if (line == NULL || line->Property == NULL) {
        ERROR("DeviceGpioLine: missing line %p or property", line);
        return OS_EINVALPARAMS;
    }

    length = strlen(line->Property);
    if (length == 0 || length >= DEVICE_GPIO_LINE_PROPERTY_SIZE) {
        ERROR("DeviceGpioLine: device %u property %s has %zu characters, 1 to %u are allowed",
              line->Device, line->Property, length, DEVICE_GPIO_LINE_PROPERTY_SIZE - 1);
        return OS_EINVALPARAMS;
    }

    if (level != DEVICE_GPIO_LINE_RELEASED && level != DEVICE_GPIO_LINE_ASSERTED) {
        ERROR("DeviceGpioLine: device %u property %s entry %u asks for level %u",
              line->Device, line->Property, line->Entry, level);
        return OS_EINVALPARAMS;
    }

    memset(request, 0, sizeof(struct DeviceGpioLineRequest));
    request->Version = DEVICE_GPIO_LINE_VERSION;
    request->Depth = line->Depth;
    request->NodeIndex = line->NodeIndex;
    request->Entry = line->Entry;
    request->Operation = (uint32_t)operation;
    request->Level = level;
    memcpy(&request->Property[0], line->Property, length);
    return OS_EOK;
}

// Sends one request. deviced logs why it refuses one.
static oserr_t
__LineRequestSend(
    _In_    const DeviceGpioLine_t*       line,
    _InOut_ struct DeviceGpioLineRequest* request)
{
    return OSDeviceIOCtl(
        line->Device,
        OSIOCTLREQUEST_GPIO_LINE,
        request,
        sizeof(struct DeviceGpioLineRequest)
    );
}

oserr_t
DeviceGpioLineSetOutput(
    _In_ const DeviceGpioLine_t* line,
    _In_ uint32_t                level)
{
    struct DeviceGpioLineRequest request;
    oserr_t                      status;

    status = __LineRequestBuild(line, DeviceGpioLineOutput, level, &request);
    if (status != OS_EOK) {
        return status;
    }
    return __LineRequestSend(line, &request);
}

oserr_t
DeviceGpioLineSet(
    _In_ const DeviceGpioLine_t* line,
    _In_ uint32_t                level)
{
    struct DeviceGpioLineRequest request;
    oserr_t                      status;

    status = __LineRequestBuild(line, DeviceGpioLineSetLevel, level, &request);
    if (status != OS_EOK) {
        return status;
    }
    return __LineRequestSend(line, &request);
}

oserr_t
DeviceGpioLineGet(
    _In_  const DeviceGpioLine_t* line,
    _Out_ uint32_t*               level)
{
    struct DeviceGpioLineRequest request;
    oserr_t                      status;

    if (level == NULL) {
        ERROR("DeviceGpioLineGet: missing level");
        return OS_EINVALPARAMS;
    }

    status = __LineRequestBuild(line, DeviceGpioLineGetLevel, DEVICE_GPIO_LINE_RELEASED, &request);
    if (status != OS_EOK) {
        return status;
    }

    status = __LineRequestSend(line, &request);
    if (status != OS_EOK) {
        return status;
    }

    // deviced answers one of the two levels. Anything else is a broken answer.
    if (request.Level != DEVICE_GPIO_LINE_RELEASED && request.Level != DEVICE_GPIO_LINE_ASSERTED) {
        ERROR("DeviceGpioLineGet: device %u property %s entry %u answered level %u",
              line->Device, line->Property, line->Entry, request.Level);
        return OS_EPROTOCOL;
    }
    *level = request.Level;
    return OS_EOK;
}
