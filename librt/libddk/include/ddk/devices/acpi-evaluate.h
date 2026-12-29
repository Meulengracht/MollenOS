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
 * Evaluating an object of the driver's own ACPI device.
 *
 * A driver of an ACPI device may ask deviced to evaluate one object that
 * sits directly below its device in the namespace, with
 * OSIOCTLREQUEST_ACPI_EVALUATE. deviced runs it on its AML thread and hands
 * the result back. The object is named by one name segment of four
 * characters, for example "_DSM" or "CLKD". Allowed names:
 *   _DSM   the device specific method.
 *   Any name that does not start with an underscore, such as a vendor
 *   method or a named package.
 * Every other name that starts with an underscore is refused with
 * OS_EPERMISSIONS (_PS0, _PS3, _ON_, _EJ0, _SRS, _INI, _STA, _CRS and so
 * on): the ACPI device bus decides when those run. A name above the device,
 * or below another device, is never found (OS_ENOENT). Only a method or a
 * named integer, string, buffer or package is evaluated. Any other object
 * (a device, a field, an alias of a named value) is refused with
 * OS_ENOTSUPPORTED.
 *
 * The method runs with deviced's rights. It reaches memory through its
 * SystemMemory regions, PCI configuration space through its PCI regions
 * and, on x86, I/O ports through its SystemIO regions. A region of any
 * other space (an embedded controller, GPIO, a serial bus) has no handler
 * in deviced, and AML that touches one fails.
 *
 * deviced waits at most 5 seconds for the answer, counted from when the
 * request was queued, as the AML thread runs one request at a time. A
 * request that does not finish in time answers OS_ETIMEOUT, its result is
 * dropped, and nothing of it is written to the driver later. A method that
 * was running then still runs to its end on the AML thread. The request
 * may be sent again, and a retry then waits in the queue behind that
 * method, so it can time out too.
 *
 * Two buses answer the request. For a device of the ACPI device bus, the device
 * itself is meant. For a PCI function it is the ACPI node of the function: the
 * device in the ACPI tables whose _ADR names it. deviced finds that node, so the
 * driver needs no path and can't reach another one. A PCI function without a
 * node and every other bus answer OS_ENOTSUPPORTED. One evaluation per device
 * runs at a time: a second request for the same device while the first runs
 * answers OS_EBUSY.
 *
 * Values. The arguments go in and the result comes back in Data, packed as
 * a list of items. The fields of an item are 32-bit values and an integer is
 * a 64-bit value, all in the byte order of the machine. Every item starts at
 * a multiple of four bytes:
 *   uint32_t Type    DEVICE_ACPI_VALUE_*
 *   uint32_t Length  Integer: 8. String: the bytes including the zero that
 *                    ends it. Buffer: the bytes. Package: the number of
 *                    elements.
 *   payload          Integer: 8 bytes. String and buffer: Length bytes,
 *                    zero padded to a multiple of four bytes. Package: its
 *                    elements, each a complete item.
 * Limits: a string has at most DEVICE_ACPI_MAX_STRING characters, a buffer
 * at most DEVICE_ACPI_MAX_BUFFER bytes and a package at most
 * DEVICE_ACPI_MAX_ELEMENTS elements. A package may hold packages, whose
 * elements may not be packages again (DEVICE_ACPI_MAX_DEPTH). A result that
 * does not fit in Data, or that holds another kind of value (a reference
 * to an object, for example), is refused with OS_ENOTSUPPORTED. It is never
 * cut.
 *
 * Example: the HID over I2C _DSM, function 1. The four arguments take 64
 * bytes (Count 4, Length 64):
 *   03 00 00 00  10 00 00 00  <16 bytes of the UUID>   buffer of 16 bytes
 *   01 00 00 00  08 00 00 00  01 00 00 00 00 00 00 00  integer 1 (revision)
 *   01 00 00 00  08 00 00 00  01 00 00 00 00 00 00 00  integer 1 (function)
 *   04 00 00 00  00 00 00 00                           empty package
 * An answer of the register 0x0001 is one integer (Count 1, Length 16):
 *   01 00 00 00  08 00 00 00  01 00 00 00 00 00 00 00
 */

#ifndef __DDK_ACPI_EVALUATE_H__
#define __DDK_ACPI_EVALUATE_H__

#include <ddk/ddkdefs.h>

_CODE_BEGIN

#define DEVICE_ACPI_EVALUATE_VERSION 1U

// Bytes of Data, the room for the arguments and for the result. The whole
// request must fit in one IPC message (2048 bytes by default).
#define DEVICE_ACPI_EVALUATE_DATA_SIZE 1024U

// Characters of a name segment.
#define DEVICE_ACPI_NAME_LENGTH 4U

// The most arguments one request carries. _DSM takes four.
#define DEVICE_ACPI_MAX_ARGUMENTS 4U

// Size limits of one value.
#define DEVICE_ACPI_MAX_STRING   255U // characters, without the ending zero
#define DEVICE_ACPI_MAX_BUFFER   256U // bytes
#define DEVICE_ACPI_MAX_ELEMENTS 64U  // elements of one package
#define DEVICE_ACPI_MAX_DEPTH    2U   // a package in a package, no deeper

// The kinds of value, in the Type field of an item.
#define DEVICE_ACPI_VALUE_INTEGER 1U
#define DEVICE_ACPI_VALUE_STRING  2U
#define DEVICE_ACPI_VALUE_BUFFER  3U
#define DEVICE_ACPI_VALUE_PACKAGE 4U

/**
 * @brief Wire format of OSIOCTLREQUEST_ACPI_EVALUATE.
 * The driver sets Version to DEVICE_ACPI_EVALUATE_VERSION, Name to the four
 * characters of the name segment (no ending zero), Count to the number of
 * arguments in Data and Length to the bytes they take. On success deviced
 * writes the result: Count is 1 and Data holds one item of Length bytes, or
 * Count and Length are 0 when the object returned nothing. On failure the
 * request comes back as it was sent.
 */
struct DeviceAcpiEvaluateRequest {
    uint32_t Version;
    char     Name[DEVICE_ACPI_NAME_LENGTH];
    uint32_t Count;
    uint32_t Length;
    uint8_t  Data[DEVICE_ACPI_EVALUATE_DATA_SIZE];
};

/**
 * @brief The first eight bytes of each item of Data.
 */
struct DeviceAcpiValueHeader {
    uint32_t Type;
    uint32_t Length;
};

/**
 * @brief A request being built and, after DeviceAcpiEvaluate, its result.
 * The Add functions append arguments to Request. A package argument is
 * followed by its elements: Open holds, for each package that still waits
 * for elements, how many it still needs, the innermost last. OpenCount is
 * the number of such packages. Fill it with DeviceAcpiCallInitialize only.
 */
typedef struct DeviceAcpiCall {
    struct DeviceAcpiEvaluateRequest Request;
    uint32_t                         Open[DEVICE_ACPI_MAX_DEPTH];
    uint32_t                         OpenCount;
} DeviceAcpiCall_t;

/**
 * @brief One checked value. Data points to the payload inside the buffer
 * that was checked, which must stay valid while the value is used.
 *   Type    DEVICE_ACPI_VALUE_*
 *   Length  the Length field of the item (see the top of this file).
 *   Size    the bytes of the whole item: header, payload and padding.
 *   Depth   1 for an argument or a result, 2 for an element of a package
 *           of depth 1, and so on.
 */
typedef struct DeviceAcpiValue {
    uint32_t       Type;
    uint32_t       Length;
    uint32_t       Size;
    uint32_t       Depth;
    const uint8_t* Data;
} DeviceAcpiValue_t;

/**
 * @brief Start a request for one object of the device.
 *
 * @param call Receives the empty request.
 * @param name The name segment, exactly four characters, such as "_DSM" or
 *             "CLKD".
 * @return OS_EOK. OS_EINVALPARAMS for a NULL pointer or a name that is not
 *         four characters long.
 */
DDKDECL(oserr_t,
DeviceAcpiCallInitialize(
    _Out_ DeviceAcpiCall_t* call,
    _In_  const char*       name));

/**
 * @brief Append an integer argument, or an element of the open package.
 *
 * @return OS_EOK. OS_EINVALPARAMS for a NULL call or one more argument than
 *         DEVICE_ACPI_MAX_ARGUMENTS. OS_EBUFFER when Data is full. The call
 *         is unchanged on failure.
 */
DDKDECL(oserr_t,
DeviceAcpiCallAddInteger(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    uint64_t          value));

/**
 * @brief Append a string argument, or an element of the open package.
 *
 * @param text A string of at most DEVICE_ACPI_MAX_STRING characters.
 * @return As DeviceAcpiCallAddInteger, and OS_EINVALPARAMS for a NULL or
 *         too long string.
 */
DDKDECL(oserr_t,
DeviceAcpiCallAddString(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    const char*       text));

/**
 * @brief Append a buffer argument, or an element of the open package.
 *
 * @param data   The bytes. May be NULL when length is 0.
 * @param length At most DEVICE_ACPI_MAX_BUFFER bytes.
 * @return As DeviceAcpiCallAddInteger, and OS_EINVALPARAMS for a buffer
 *         that is too long.
 */
DDKDECL(oserr_t,
DeviceAcpiCallAddBuffer(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    const void*       data,
    _In_    uint32_t          length));

/**
 * @brief Append a package argument, or a package in the open package. The
 * next count values added are its elements. An empty package is complete at
 * once.
 *
 * @param count The number of elements, at most DEVICE_ACPI_MAX_ELEMENTS.
 * @return As DeviceAcpiCallAddInteger, and OS_EINVALPARAMS for too many
 *         elements or a package deeper than DEVICE_ACPI_MAX_DEPTH.
 */
DDKDECL(oserr_t,
DeviceAcpiCallAddPackage(
    _InOut_ DeviceAcpiCall_t* call,
    _In_    uint32_t          count));

/**
 * @brief Send the request and check the result.
 *
 * @param device The ACPI device, or the PCI function with an ACPI node, assigned
 *               to this driver.
 * @param call   A request whose packages have all their elements.
 *               Receives the result in Request, so a new request starts
 *               with DeviceAcpiCallInitialize again.
 * @param result Receives the result. Its Type is 0 when the object returned
 *               nothing. Points into call.
 * @return OS_EOK.
 *         OS_EINVALPARAMS for a NULL pointer or a package that still waits
 *         for elements, both found before anything is sent, or for a name
 *         with characters a name segment can't hold (A to Z, 0 to 9 and
 *         the underscore, no digit first) or arguments deviced finds
 *         malformed.
 *         OS_EPERMISSIONS for a name that is refused, or when the caller is
 *         not the device's driver.
 *         OS_ENOENT when the device has no object of that name below it.
 *         OS_ENOTSUPPORTED when the device is neither of the two, the object is
 *         of a kind that is not evaluated, or the result does not fit.
 *         OS_EBUSY while another evaluation of the device runs.
 *         OS_ETIMEOUT when the result did not come in time.
 *         OS_EDEVFAULT when the AML of the object failed.
 *         OS_EPROTOCOL when the answer is malformed or could not be
 *         transported.
 *         On failure, result is cleared.
 */
DDKDECL(oserr_t,
DeviceAcpiEvaluate(
    _In_    uuid_t             device,
    _InOut_ DeviceAcpiCall_t*  call,
    _Out_   DeviceAcpiValue_t* result));

/**
 * @brief Evaluate the _DSM of the device with an empty package as its fourth
 * argument, as most _DSM functions take it. A _DSM that takes a package with
 * elements is built with the Add functions instead.
 *
 * @param device   The device, as for DeviceAcpiEvaluate.
 * @param uuid     The 16 bytes of the UUID, in the byte order of ToUUID.
 * @param revision The revision of the _DSM interface.
 * @param function The function index.
 * @param call     Storage for the request and the result.
 * @param result   Receives the result, which points into call.
 * @return See DeviceAcpiEvaluate.
 */
DDKDECL(oserr_t,
DeviceAcpiEvaluateDsm(
    _In_  uuid_t             device,
    _In_  const uint8_t      uuid[16],
    _In_  uint64_t           revision,
    _In_  uint64_t           function,
    _Out_ DeviceAcpiCall_t*  call,
    _Out_ DeviceAcpiValue_t* result));

/**
 * @brief Check one item at the start of data, with its elements, against
 * the limits at the top of this file.
 *
 * @param data   The bytes.
 * @param length The bytes data holds. The item may be shorter.
 * @param depth  1 for an argument or a result.
 * @param value  Receives the item. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL pointer, or OS_EPROTOCOL for an
 *         item that is malformed or over a limit.
 */
DDKDECL(oserr_t,
DeviceAcpiValueParse(
    _In_  const void*        data,
    _In_  uint32_t           length,
    _In_  uint32_t           depth,
    _Out_ DeviceAcpiValue_t* value));

/**
 * @brief Check that data holds exactly count items of depth 1 and nothing
 * after them. deviced checks the arguments of a request with it, and
 * DeviceAcpiEvaluate checks the result.
 *
 * @return OS_EOK, or OS_EPROTOCOL.
 */
DDKDECL(oserr_t,
DeviceAcpiValuesCheck(
    _In_ const void* data,
    _In_ uint32_t    length,
    _In_ uint32_t    count));

/**
 * @brief Read an integer value.
 *
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer or a value of
 *         another type.
 */
DDKDECL(oserr_t,
DeviceAcpiValueInteger(
    _In_  const DeviceAcpiValue_t* value,
    _Out_ uint64_t*                integer));

/**
 * @brief Read a string value. text points into the checked buffer and ends
 * with a zero.
 *
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer or a value of
 *         another type.
 */
DDKDECL(oserr_t,
DeviceAcpiValueString(
    _In_  const DeviceAcpiValue_t* value,
    _Out_ const char**             text));

/**
 * @brief Read a buffer value. data points into the checked buffer.
 *
 * @return OS_EOK, or OS_EINVALPARAMS for a NULL pointer or a value of
 *         another type.
 */
DDKDECL(oserr_t,
DeviceAcpiValueBuffer(
    _In_  const DeviceAcpiValue_t* value,
    _Out_ const uint8_t**          data,
    _Out_ uint32_t*                length));

/**
 * @brief Read one element of a package value.
 *
 * @param package A package value.
 * @param index   The element, from 0.
 * @param element Receives the element.
 * @return OS_EOK. OS_EINVALPARAMS for a NULL pointer or a value that is no
 *         package. OS_ENOENT for an index past the last element.
 */
DDKDECL(oserr_t,
DeviceAcpiValueElement(
    _In_  const DeviceAcpiValue_t* package,
    _In_  uint32_t                 index,
    _Out_ DeviceAcpiValue_t*       element));

_CODE_END

#endif //!__DDK_ACPI_EVALUATE_H__
