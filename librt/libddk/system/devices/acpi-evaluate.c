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
 * Wrapper for OSIOCTLREQUEST_ACPI_EVALUATE: builds the packed arguments,
 * sends the request and reads the packed result (ddk/devices/acpi-evaluate.h).
 * deviced checks the arguments of a request with the same checks.
 */

#include <ddk/devices/acpi-evaluate.h>
#include <os/device.h>
#include <string.h>

// Rounds a payload length up to the next multiple of four bytes.
#define __PADDED(length) (((length) + 3U) & ~3U)

// The bytes of an integer payload.
#define __INTEGER_BYTES 8U

oserr_t
DeviceAcpiCallInitialize(
    _Out_ DeviceAcpiCall_t* call,
    _In_  const char*       name)
{
    if (call == NULL || name == NULL || strlen(name) != DEVICE_ACPI_NAME_LENGTH) {
        return OS_EINVALPARAMS;
    }

    memset(call, 0, sizeof(DeviceAcpiCall_t));
    call->Request.Version = DEVICE_ACPI_EVALUATE_VERSION;
    memcpy(call->Request.Name, name, DEVICE_ACPI_NAME_LENGTH);
    return OS_EOK;
}

// Appends one item to the arguments and counts it: as an argument when no
// package is open, otherwise as an element of the innermost open package.
// A package with elements opens: the next elements values go into it. Any
// other item may complete the innermost package, which then closes, and so
// does each package around it that is complete. The caller checks the depth
// of a package. The checks here run before anything is written, so the call
// is unchanged on failure.
static oserr_t
__Append(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    uint32_t          type,
    _In_    uint32_t          length,
    _In_    const void*       payload,
    _In_    uint32_t          payloadLength,
    _In_    uint32_t          elements)
{
    struct DeviceAcpiValueHeader header = { .Type = type, .Length = length };
    uint8_t*                     target;
    uint32_t                     size;

    if (call->OpenCount == 0 && call->Request.Count == DEVICE_ACPI_MAX_ARGUMENTS) {
        return OS_EINVALPARAMS;
    }

    size = (uint32_t)sizeof(header) + __PADDED(payloadLength);
    if (size > DEVICE_ACPI_EVALUATE_DATA_SIZE - call->Request.Length) {
        return OS_EBUFFER;
    }

    target = &call->Request.Data[call->Request.Length];
    memcpy(target, &header, sizeof(header));
    memset(target + sizeof(header), 0, __PADDED(payloadLength));
    if (payloadLength != 0) {
        memcpy(target + sizeof(header), payload, payloadLength);
    }
    call->Request.Length += size;

    if (call->OpenCount == 0) {
        call->Request.Count++;
    } else {
        call->Open[call->OpenCount - 1]--;
    }

    // A package that waits for its elements keeps the packages around it
    // open, even when it is their last element.
    if (elements != 0) {
        call->Open[call->OpenCount] = elements;
        call->OpenCount++;
        return OS_EOK;
    }
    while (call->OpenCount != 0 && call->Open[call->OpenCount - 1] == 0) {
        call->OpenCount--;
    }
    return OS_EOK;
}

oserr_t
DeviceAcpiCallAddInteger(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    uint64_t          value)
{
    if (call == NULL) {
        return OS_EINVALPARAMS;
    }
    return __Append(call, DEVICE_ACPI_VALUE_INTEGER, __INTEGER_BYTES, &value, __INTEGER_BYTES, 0);
}

oserr_t
DeviceAcpiCallAddString(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    const char*       text)
{
    size_t length;

    if (call == NULL || text == NULL) {
        return OS_EINVALPARAMS;
    }

    // The ending zero is part of the item.
    length = strlen(text);
    if (length > DEVICE_ACPI_MAX_STRING) {
        return OS_EINVALPARAMS;
    }
    return __Append(call, DEVICE_ACPI_VALUE_STRING, (uint32_t)length + 1, text, (uint32_t)length + 1, 0);
}

oserr_t
DeviceAcpiCallAddBuffer(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    const void*       data,
    _In_    uint32_t          length)
{
    if (call == NULL || (data == NULL && length != 0) || length > DEVICE_ACPI_MAX_BUFFER) {
        return OS_EINVALPARAMS;
    }
    return __Append(call, DEVICE_ACPI_VALUE_BUFFER, length, data, length, 0);
}

oserr_t
DeviceAcpiCallAddPackage(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    uint32_t          count)
{
    // The new package sits inside every package that is open now.
    if (call == NULL || count > DEVICE_ACPI_MAX_ELEMENTS || call->OpenCount == DEVICE_ACPI_MAX_DEPTH) {
        return OS_EINVALPARAMS;
    }
    return __Append(call, DEVICE_ACPI_VALUE_PACKAGE, count, NULL, 0, count);
}

oserr_t
DeviceAcpiValueParse(
    _In_  const void*        data,
    _In_  uint32_t           length,
    _In_  uint32_t           depth,
    _Out_ DeviceAcpiValue_t* value)
{
    struct DeviceAcpiValueHeader header;
    DeviceAcpiValue_t            element;
    const uint8_t*               bytes = data;
    uint32_t                     payload;
    uint32_t                     offset;
    oserr_t                      status;

    if (data == NULL || value == NULL) {
        return OS_EINVALPARAMS;
    }

    // An element of a package at the deepest level is one level deeper, so
    // depth may be one past DEVICE_ACPI_MAX_DEPTH. Only a package is refused
    // there.
    if (depth == 0 || depth > DEVICE_ACPI_MAX_DEPTH + 1 || length < sizeof(header)) {
        return OS_EPROTOCOL;
    }
    memcpy(&header, bytes, sizeof(header));

    switch (header.Type) {
        case DEVICE_ACPI_VALUE_INTEGER:
            if (header.Length != __INTEGER_BYTES) {
                return OS_EPROTOCOL;
            }
            payload = __INTEGER_BYTES;
            break;
        case DEVICE_ACPI_VALUE_STRING:
            // The first zero must be the last byte.
            if (header.Length == 0 || header.Length > DEVICE_ACPI_MAX_STRING + 1 ||
                header.Length > length - sizeof(header) ||
                memchr(bytes + sizeof(header), 0, header.Length) != bytes + sizeof(header) + header.Length - 1) {
                return OS_EPROTOCOL;
            }
            payload = header.Length;
            break;
        case DEVICE_ACPI_VALUE_BUFFER:
            if (header.Length > DEVICE_ACPI_MAX_BUFFER) {
                return OS_EPROTOCOL;
            }
            payload = header.Length;
            break;
        case DEVICE_ACPI_VALUE_PACKAGE:
            if (header.Length > DEVICE_ACPI_MAX_ELEMENTS || depth > DEVICE_ACPI_MAX_DEPTH) {
                return OS_EPROTOCOL;
            }

            // Each element is checked where it starts. The payload is the
            // elements one after another.
            offset = sizeof(header);
            for (uint32_t i = 0; i < header.Length; i++) {
                status = DeviceAcpiValueParse(bytes + offset, length - offset, depth + 1, &element);
                if (status != OS_EOK) {
                    return status;
                }
                offset += element.Size;
            }
            payload = offset - (uint32_t)sizeof(header);
            break;
        default:
            return OS_EPROTOCOL;
    }

    if (__PADDED(payload) > length - sizeof(header)) {
        return OS_EPROTOCOL;
    }

    value->Type = header.Type;
    value->Length = header.Length;
    value->Size = (uint32_t)sizeof(header) + __PADDED(payload);
    value->Depth = depth;
    value->Data = bytes + sizeof(header);
    return OS_EOK;
}

oserr_t
DeviceAcpiValuesCheck(
    _In_ const void* data,
    _In_ uint32_t    length,
    _In_ uint32_t    count)
{
    DeviceAcpiValue_t value;
    const uint8_t*    bytes = data;
    uint32_t          offset = 0;
    oserr_t           status;

    if (data == NULL) {
        return OS_EPROTOCOL;
    }

    for (uint32_t i = 0; i < count; i++) {
        status = DeviceAcpiValueParse(bytes + offset, length - offset, 1, &value);
        if (status != OS_EOK) {
            return OS_EPROTOCOL;
        }
        offset += value.Size;
    }

    // Bytes after the last item would be ignored by one side and not by
    // the other, so they are refused.
    if (offset != length) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

oserr_t
DeviceAcpiEvaluate(
    _In_    uuid_t             device,
    _InOut_ DeviceAcpiCall_t*  call,
    _Out_   DeviceAcpiValue_t* result)
{
    oserr_t status;

    if (call == NULL || result == NULL) {
        return OS_EINVALPARAMS;
    }
    memset(result, 0, sizeof(DeviceAcpiValue_t));

    if (call->OpenCount != 0) {
        return OS_EINVALPARAMS;
    }

    status = OSDeviceIOCtl(
        device,
        OSIOCTLREQUEST_ACPI_EVALUATE,
        &call->Request,
        sizeof(struct DeviceAcpiEvaluateRequest)
    );
    if (status != OS_EOK) {
        return status;
    }

    // The result must be one item that fills Length exactly, or nothing,
    // before the driver reads it.
    if (call->Request.Version != DEVICE_ACPI_EVALUATE_VERSION || call->Request.Count > 1 ||
        call->Request.Length > DEVICE_ACPI_EVALUATE_DATA_SIZE) {
        return OS_EPROTOCOL;
    }
    status = DeviceAcpiValuesCheck(call->Request.Data, call->Request.Length, call->Request.Count);
    if (status != OS_EOK) {
        return OS_EPROTOCOL;
    }
    if (call->Request.Count == 0) {
        return OS_EOK;
    }
    return DeviceAcpiValueParse(call->Request.Data, call->Request.Length, 1, result);
}

oserr_t
DeviceAcpiEvaluateDsm(
    _In_  uuid_t             device,
    _In_  const uint8_t      uuid[16],
    _In_  uint64_t           revision,
    _In_  uint64_t           function,
    _Out_ DeviceAcpiCall_t*  call,
    _Out_ DeviceAcpiValue_t* result)
{
    oserr_t status;

    if (uuid == NULL) {
        return OS_EINVALPARAMS;
    }

    status = DeviceAcpiCallInitialize(call, "_DSM");
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceAcpiCallAddBuffer(call, uuid, 16);
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceAcpiCallAddInteger(call, revision);
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceAcpiCallAddInteger(call, function);
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceAcpiCallAddPackage(call, 0);
    if (status != OS_EOK) {
        return status;
    }
    return DeviceAcpiEvaluate(device, call, result);
}

oserr_t
DeviceAcpiValueInteger(
    _In_  const DeviceAcpiValue_t* value,
    _Out_ uint64_t*                integer)
{
    if (value == NULL || integer == NULL || value->Type != DEVICE_ACPI_VALUE_INTEGER) {
        return OS_EINVALPARAMS;
    }

    // The payload starts at a multiple of four bytes only.
    memcpy(integer, value->Data, sizeof(uint64_t));
    return OS_EOK;
}

oserr_t
DeviceAcpiValueString(
    _In_  const DeviceAcpiValue_t* value,
    _Out_ const char**             text)
{
    if (value == NULL || text == NULL || value->Type != DEVICE_ACPI_VALUE_STRING) {
        return OS_EINVALPARAMS;
    }
    *text = (const char*)value->Data;
    return OS_EOK;
}

oserr_t
DeviceAcpiValueBuffer(
    _In_  const DeviceAcpiValue_t* value,
    _Out_ const uint8_t**          data,
    _Out_ uint32_t*                length)
{
    if (value == NULL || data == NULL || length == NULL || value->Type != DEVICE_ACPI_VALUE_BUFFER) {
        return OS_EINVALPARAMS;
    }
    *data = value->Data;
    *length = value->Length;
    return OS_EOK;
}

oserr_t
DeviceAcpiValueElement(
    _In_  const DeviceAcpiValue_t* package,
    _In_  uint32_t                 index,
    _Out_ DeviceAcpiValue_t*       element)
{
    DeviceAcpiValue_t current;
    uint32_t          offset = 0;
    uint32_t          payload;
    oserr_t           status;

    if (package == NULL || element == NULL || package->Type != DEVICE_ACPI_VALUE_PACKAGE) {
        return OS_EINVALPARAMS;
    }
    if (index >= package->Length) {
        return OS_ENOENT;
    }

    // The package was checked as a whole, so each element parses again. The
    // elements before index are stepped over.
    payload = package->Size - (uint32_t)sizeof(struct DeviceAcpiValueHeader);
    for (uint32_t i = 0; i <= index; i++) {
        status = DeviceAcpiValueParse(package->Data + offset, payload - offset, package->Depth + 1, &current);
        if (status != OS_EOK) {
            return status;
        }
        offset += current.Size;
    }
    *element = current;
    return OS_EOK;
}
