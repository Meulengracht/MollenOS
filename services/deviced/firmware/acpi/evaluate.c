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
 * Evaluation of one object of a device for the device's driver. See
 * evaluate.h. AcpiEvaluateCheckRequest runs on the job of the request and
 * calls no ACPICA. AcpiEvaluateRun runs on the AML thread:
 *   1. The path of the device must still name the handle the walk kept, so
 *      a handle is never used after its table was unloaded.
 *   2. The name is looked up below the device. ACPICA does not search the
 *      levels above for it (AcpiGetHandle uses ACPI_NS_NO_UPSEARCH), and the
 *      parent of the object found must be the device. So only a direct
 *      child is run. The parent check matters for an alias of a method:
 *      ACPICA's lookup answers the method itself (AcpiNsSearchOneScope),
 *      whose parent is another device.
 *   3. Only a method or a data object is run. An alias of a data object is
 *      refused here, as it stands for an object somewhere else.
 *   4. The packed arguments become ACPI objects that point into the
 *      request, the object is evaluated, and the result is packed into the
 *      request. A result that does not fit, or holds another kind of value,
 *      is refused, never cut.
 */

#include <firmware/acpi/acpica.h>
#include <firmware/acpi/evaluate.h>
#include <firmware/acpi/namespace.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

// Rounds a payload length up to the next multiple of four bytes.
#define __PADDED(length) (((length) + 3U) & ~3U)

// The bytes of an integer payload.
#define __INTEGER_BYTES 8U

// The one name that starts with an underscore which a driver may evaluate.
static const char g_dsmName[DEVICE_ACPI_NAME_LENGTH] = { '_', 'D', 'S', 'M' };

/******************************************************************************
 * The check of a request, on the job of the request.
 *****************************************************************************/

// Tells whether c may stand at position index of a name segment: A to Z and
// the underscore anywhere, 0 to 9 after the first character.
static int
__IsNameCharacter(
    _In_ char     c,
    _In_ uint32_t index)
{
    if ((c >= 'A' && c <= 'Z') || c == '_') {
        return 1;
    }
    return index != 0 && c >= '0' && c <= '9';
}

oserr_t
AcpiEvaluateCheckRequest(
    _In_ const char*                             path,
    _In_ const struct DeviceAcpiEvaluateRequest* request)
{
    oserr_t status;

    if (request->Version != DEVICE_ACPI_EVALUATE_VERSION) {
        WARNING("acpi: the driver of %s sent an evaluation of version %u", path, request->Version);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < DEVICE_ACPI_NAME_LENGTH; i++) {
        if (!__IsNameCharacter(request->Name[i], i)) {
            WARNING("acpi: the driver of %s asked to evaluate a name that is no name segment", path);
            return OS_EINVALPARAMS;
        }
    }

    // The bus decides when the methods with reserved names run (_INI, _STA,
    // _CRS, _PS0 and the other power methods, D22). Of those, a driver may
    // only run _DSM, whose functions belong to the device's own interface.
    if (request->Name[0] == '_' && memcmp(request->Name, g_dsmName, DEVICE_ACPI_NAME_LENGTH) != 0) {
        WARNING("acpi: the driver of %s asked to evaluate %.4s, a reserved name, refused", path, request->Name);
        return OS_EPERMISSIONS;
    }

    if (request->Count > DEVICE_ACPI_MAX_ARGUMENTS || request->Length > DEVICE_ACPI_EVALUATE_DATA_SIZE) {
        WARNING("acpi: the driver of %s sent %u arguments in %u bytes for %.4s, at most %u in %u bytes fit", path,
                request->Count, request->Length, request->Name, DEVICE_ACPI_MAX_ARGUMENTS,
                DEVICE_ACPI_EVALUATE_DATA_SIZE);
        return OS_EINVALPARAMS;
    }

    status = DeviceAcpiValuesCheck(request->Data, request->Length, request->Count);
    if (status != OS_EOK) {
        WARNING("acpi: the driver of %s sent malformed arguments for %.4s (%u)", path, request->Name, status);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

/******************************************************************************
 * The evaluation, on the AML thread.
 *****************************************************************************/

// Counts the ACPI objects that a checked value needs: one for itself and
// one for each element, at every level.
static uint32_t
__CountObjects(
    _In_ const DeviceAcpiValue_t* value)
{
    DeviceAcpiValue_t element;
    uint32_t          count = 1;

    if (value->Type != DEVICE_ACPI_VALUE_PACKAGE) {
        return 1;
    }
    for (uint32_t i = 0; i < value->Length; i++) {
        // The value was checked as a whole, so its elements are found.
        if (DeviceAcpiValueElement(value, i, &element) != OS_EOK) {
            return count;
        }
        count += __CountObjects(&element);
    }
    return count;
}

/**
 * @brief Fills one ACPI object from a checked value. The elements of a
 * package take the next free objects of pool. Strings and buffers point
 * into the value, which must outlive the evaluation.
 *
 * @param value    The value.
 * @param object   The object to fill.
 * @param pool     The objects for the elements.
 * @param used     The objects of pool already taken. Grows.
 * @param capacity The objects of pool.
 * @return OS_EOK, or OS_EPROTOCOL when the value can't be read again or the
 *         pool runs out, which a checked value never does.
 */
static oserr_t
__FillObject(
    _In_    const DeviceAcpiValue_t* value,
    _Out_   ACPI_OBJECT*             object,
    _In_    ACPI_OBJECT*             pool,
    _InOut_ uint32_t*                used,
    _In_    uint32_t                 capacity)
{
    DeviceAcpiValue_t element;
    ACPI_OBJECT*      elements;
    uint64_t          integer;
    oserr_t           status;

    switch (value->Type) {
        case DEVICE_ACPI_VALUE_INTEGER:
            status = DeviceAcpiValueInteger(value, &integer);
            if (status != OS_EOK) {
                return OS_EPROTOCOL;
            }
            object->Type = ACPI_TYPE_INTEGER;
            object->Integer.Value = integer;
            return OS_EOK;
        case DEVICE_ACPI_VALUE_STRING:
            // Length counts the ending zero, ACPICA's length does not.
            object->Type = ACPI_TYPE_STRING;
            object->String.Length = value->Length - 1;
            object->String.Pointer = (char*)value->Data;
            return OS_EOK;
        case DEVICE_ACPI_VALUE_BUFFER:
            object->Type = ACPI_TYPE_BUFFER;
            object->Buffer.Length = value->Length;
            object->Buffer.Pointer = (UINT8*)value->Data;
            return OS_EOK;
        case DEVICE_ACPI_VALUE_PACKAGE:
            if (value->Length > capacity - *used) {
                return OS_EPROTOCOL;
            }
            elements = &pool[*used];
            *used += value->Length;
            object->Type = ACPI_TYPE_PACKAGE;
            object->Package.Count = value->Length;
            object->Package.Elements = value->Length != 0 ? elements : NULL;
            for (uint32_t i = 0; i < value->Length; i++) {
                status = DeviceAcpiValueElement(value, i, &element);
                if (status != OS_EOK) {
                    return OS_EPROTOCOL;
                }
                status = __FillObject(&element, &elements[i], pool, used, capacity);
                if (status != OS_EOK) {
                    return status;
                }
            }
            return OS_EOK;
        default:
            return OS_EPROTOCOL;
    }
}

/**
 * @brief Turns the packed arguments of a checked request into the argument
 * list of ACPICA. The first Count objects of the pool are the arguments,
 * the elements of packages follow.
 *
 * @param call      The request.
 * @param arguments Receives the list. Count is 0 without arguments.
 * @param poolOut   Receives the objects, to be freed with free after the
 *                  evaluation. NULL without arguments.
 * @return OS_EOK, OS_EOOM, or OS_EPROTOCOL for arguments that can't be
 *         read. Errors are logged.
 */
static oserr_t
__UnpackArguments(
    _In_  struct DeviceAcpiEvaluateRequest* call,
    _Out_ ACPI_OBJECT_LIST*                 arguments,
    _Out_ ACPI_OBJECT**                     poolOut)
{
    DeviceAcpiValue_t values[DEVICE_ACPI_MAX_ARGUMENTS];
    ACPI_OBJECT*      pool;
    uint32_t          offset = 0;
    uint32_t          capacity = 0;
    uint32_t          used;
    oserr_t           status;

    arguments->Count = 0;
    arguments->Pointer = NULL;
    *poolOut = NULL;
    if (call->Count == 0) {
        return OS_EOK;
    }

    for (uint32_t i = 0; i < call->Count; i++) {
        status = DeviceAcpiValueParse(&call->Data[offset], call->Length - offset, 1, &values[i]);
        if (status != OS_EOK) {
            ERROR("acpi: argument %u of %.4s can't be read again (%u)", i, call->Name, status);
            return OS_EPROTOCOL;
        }
        offset += values[i].Size;
        capacity += __CountObjects(&values[i]);
    }

    pool = calloc(capacity, sizeof(ACPI_OBJECT));
    if (pool == NULL) {
        ERROR("acpi: no memory for the %u argument objects of %.4s", capacity, call->Name);
        return OS_EOOM;
    }

    used = call->Count;
    for (uint32_t i = 0; i < call->Count; i++) {
        status = __FillObject(&values[i], &pool[i], pool, &used, capacity);
        if (status != OS_EOK) {
            ERROR("acpi: argument %u of %.4s can't be turned into an ACPI object (%u)", i, call->Name, status);
            free(pool);
            return status;
        }
    }

    arguments->Count = call->Count;
    arguments->Pointer = pool;
    *poolOut = pool;
    return OS_EOK;
}

/**
 * Why a result could not be packed, for the log line.
 *   Reason  a short text.
 *   Type    the ACPICA type of the value that was refused.
 */
struct __PackFailure {
    const char*      Reason;
    ACPI_OBJECT_TYPE Type;
};

// Appends one item of the given kind to data. The payload bytes are copied
// and the rest of the item is zero padded. Fails with OS_ENOTSUPPORTED when
// the item does not fit.
static oserr_t
__AppendItem(
    _InOut_ uint8_t*    data,
    _In_    uint32_t    capacity,
    _InOut_ uint32_t*   used,
    _In_    uint32_t    type,
    _In_    uint32_t    length,
    _In_    const void* payload,
    _In_    uint32_t    payloadLength)
{
    struct DeviceAcpiValueHeader header = { .Type = type, .Length = length };
    uint32_t                     size;

    size = (uint32_t)sizeof(header) + __PADDED(payloadLength);
    if (size > capacity - *used) {
        return OS_ENOTSUPPORTED;
    }

    memcpy(&data[*used], &header, sizeof(header));
    memset(&data[*used + sizeof(header)], 0, __PADDED(payloadLength));
    if (payloadLength != 0) {
        memcpy(&data[*used + sizeof(header)], payload, payloadLength);
    }
    *used += size;
    return OS_EOK;
}

/**
 * @brief Packs one result object, with its elements, after what data
 * already holds.
 *
 * @param object   The object ACPICA returned, or one of its elements.
 * @param depth    1 for the result.
 * @param data     Where the items go.
 * @param capacity The bytes of data.
 * @param used     The bytes of data already taken. Grows.
 * @param failure  Receives the reason when the result is refused.
 * @return OS_EOK, or OS_ENOTSUPPORTED when a value is of another kind, over
 *         a limit, or does not fit.
 */
static oserr_t
__PackObject(
    _In_    const ACPI_OBJECT*    object,
    _In_    uint32_t              depth,
    _InOut_ uint8_t*              data,
    _In_    uint32_t              capacity,
    _InOut_ uint32_t*             used,
    _Out_   struct __PackFailure* failure)
{
    uint64_t integer;
    oserr_t  status;

    failure->Type = object->Type;
    switch (object->Type) {
        case ACPI_TYPE_INTEGER:
            integer = object->Integer.Value;
            status = __AppendItem(data, capacity, used, DEVICE_ACPI_VALUE_INTEGER, __INTEGER_BYTES, &integer,
                                  __INTEGER_BYTES);
            break;
        case ACPI_TYPE_STRING:
            // A zero inside the string would end it early for the driver.
            if (object->String.Length > DEVICE_ACPI_MAX_STRING ||
                memchr(object->String.Pointer, 0, object->String.Length) != NULL) {
                failure->Reason = "a string that is too long or holds a zero byte";
                return OS_ENOTSUPPORTED;
            }
            // The ending zero is part of the item. ACPICA ends its strings
            // with one.
            status = __AppendItem(data, capacity, used, DEVICE_ACPI_VALUE_STRING, object->String.Length + 1,
                                  object->String.Pointer, object->String.Length + 1);
            break;
        case ACPI_TYPE_BUFFER:
            if (object->Buffer.Length > DEVICE_ACPI_MAX_BUFFER) {
                failure->Reason = "a buffer that is too long";
                return OS_ENOTSUPPORTED;
            }
            status = __AppendItem(data, capacity, used, DEVICE_ACPI_VALUE_BUFFER, object->Buffer.Length,
                                  object->Buffer.Pointer, object->Buffer.Length);
            break;
        case ACPI_TYPE_PACKAGE:
            if (depth > DEVICE_ACPI_MAX_DEPTH || object->Package.Count > DEVICE_ACPI_MAX_ELEMENTS) {
                failure->Reason = "a package that is nested too deep or has too many elements";
                return OS_ENOTSUPPORTED;
            }
            status = __AppendItem(data, capacity, used, DEVICE_ACPI_VALUE_PACKAGE, object->Package.Count, NULL, 0);
            if (status != OS_EOK) {
                break;
            }

            // An element that is refused sets its own reason.
            for (UINT32 i = 0; i < object->Package.Count; i++) {
                status = __PackObject(&object->Package.Elements[i], depth + 1, data, capacity, used, failure);
                if (status != OS_EOK) {
                    return status;
                }
            }
            return OS_EOK;
        default:
            failure->Reason = "a value of a kind that is not handed to drivers";
            return OS_ENOTSUPPORTED;
    }

    if (status != OS_EOK) {
        failure->Reason = "a result that does not fit";
    }
    return status;
}

/**
 * @brief Finds the object below the device and checks that it may run.
 *
 * @param evaluation The evaluation.
 * @param name       The name segment, ended by a zero.
 * @param object     Receives the object.
 * @return OS_EOK. OS_ENOENT when the device has no such child, which is not
 *         logged, or the object found is no direct child. OS_ENOTSUPPORTED
 *         for an object of a kind that is not run.
 */
static oserr_t
__FindObject(
    _In_  const struct AcpiEvaluation* evaluation,
    _In_  const char*                  name,
    _Out_ ACPI_HANDLE*                 object)
{
    ACPI_HANDLE      parent;
    ACPI_OBJECT_TYPE type;
    ACPI_STATUS      acpiStatus;

    acpiStatus = AcpiGetHandle(evaluation->Device, (char*)name, object);
    if (acpiStatus == AE_NOT_FOUND) {
        return OS_ENOENT;
    }
    if (ACPI_FAILURE(acpiStatus)) {
        ERROR("acpi: looking up %s below %s failed (%s)", name, evaluation->Path, AcpiFormatException(acpiStatus));
        return OS_ENOENT;
    }

    acpiStatus = AcpiGetParent(*object, &parent);
    if (ACPI_FAILURE(acpiStatus) || parent != evaluation->Device) {
        ERROR("acpi: %s found for %s is not a child of the device, it is not evaluated", name, evaluation->Path);
        return OS_ENOENT;
    }

    acpiStatus = AcpiGetType(*object, &type);
    if (ACPI_FAILURE(acpiStatus)) {
        ERROR("acpi: the type of %s of %s can't be read (%s)", name, evaluation->Path,
              AcpiFormatException(acpiStatus));
        return OS_ENOENT;
    }
    switch (type) {
        case ACPI_TYPE_METHOD:
        case ACPI_TYPE_INTEGER:
        case ACPI_TYPE_STRING:
        case ACPI_TYPE_BUFFER:
        case ACPI_TYPE_PACKAGE:
            return OS_EOK;
        default:
            WARNING("acpi: %s of %s is an object of type %u, which is not evaluated for a driver", name,
                    evaluation->Path, type);
            return OS_ENOTSUPPORTED;
    }
}

oserr_t
AcpiEvaluateRun(
    _InOut_ struct AcpiEvaluation* evaluation)
{
    struct DeviceAcpiEvaluateRequest* call = &evaluation->Call;
    struct __PackFailure              failure = { NULL, ACPI_TYPE_ANY };
    char                              name[DEVICE_ACPI_NAME_LENGTH + 1];
    ACPI_OBJECT_LIST                  arguments;
    ACPI_OBJECT*                      pool;
    ACPI_BUFFER                       buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_HANDLE                       current;
    ACPI_HANDLE                       object;
    ACPI_STATUS                       acpiStatus;
    uint32_t                          used = 0;
    oserr_t                           status;

    if (!AcpiAmlThreadIsCurrent()) {
        ERROR("AcpiEvaluateRun: called outside the AML thread");
        return OS_EPERMISSIONS;
    }

    memcpy(name, call->Name, DEVICE_ACPI_NAME_LENGTH);
    name[DEVICE_ACPI_NAME_LENGTH] = '\0';

    // The walk kept the handle. Only an unloaded table removes a device, and
    // then the path no longer leads to it. The handle is compared, never
    // used, until the path is found to lead to it.
    acpiStatus = AcpiGetHandle(NULL, evaluation->Path, &current);
    if (ACPI_FAILURE(acpiStatus) || current != evaluation->Device) {
        WARNING("acpi: %s is no longer the device the walk found, %s is not evaluated", evaluation->Path, name);
        return OS_ENOENT;
    }

    status = __FindObject(evaluation, name, &object);
    if (status != OS_EOK) {
        return status;
    }

    status = __UnpackArguments(call, &arguments, &pool);
    if (status != OS_EOK) {
        return status;
    }

    // The handle of the object is evaluated, so the object that was checked
    // is the one that runs.
    acpiStatus = AcpiEvaluateObject(object, NULL, arguments.Count != 0 ? &arguments : NULL, &buffer);
    free(pool);
    if (ACPI_FAILURE(acpiStatus)) {
        ERROR("acpi: %s of %s failed for its driver (%s)", name, evaluation->Path, AcpiFormatException(acpiStatus));
        return OS_EDEVFAULT;
    }

    // A method that returns nothing answers no item.
    if (buffer.Pointer == NULL) {
        call->Count = 0;
        call->Length = 0;
        return OS_EOK;
    }

    status = __PackObject(buffer.Pointer, 1, call->Data, DEVICE_ACPI_EVALUATE_DATA_SIZE, &used, &failure);
    ACPI_FREE(buffer.Pointer);
    if (status != OS_EOK) {
        WARNING("acpi: %s of %s answered %s (type %u), which is not handed to its driver", name, evaluation->Path,
                failure.Reason, failure.Type);
        return status;
    }
    call->Count = 1;
    call->Length = used;
    return OS_EOK;
}
