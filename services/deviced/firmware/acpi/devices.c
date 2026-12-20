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
 * The namespace walk of the ACPI device bus (stages B1 to B3 of
 * docs/acpi-device-bus-design.md). Every function here runs on the AML
 * thread. AcpiNamespaceListDevices (namespace.c) queues the walk there.
 *
 * The walk uses AcpiWalkNamespace and not AcpiGetDevices, because
 * AcpiGetDevices skips a whole subtree when one _STA fails. For each device
 * it reads, in this order:
 *   the path      padded segments (\_SB_.USB3), at most ACPI_DEVICE_MAX_PATH
 *   _STA          the rules of D13. A missing _STA means 0x0F.
 *   _HID, _CID    each ID is copied with its length and checked against the
 *                 limits of AcpiDevice_t. One that does not fit is left out.
 *   _UID          an integer is written in decimal.
 *   _ADR          only for a device without _HID (a companion, D14)
 *   _DEP          counted and logged, not used (D15)
 *   _CCA, _DMA    for a device whose children are walked (D21). Both are
 *                 inherited from the nearest device above that has them,
 *                 and a device that inherits _CCA does not read its own.
 *   _CRS          once, for a device that is published or kernel managed
 *                 (resources.c). The result is kept with the device. Its
 *                 memory ranges also tell whether the device holds the SPCR
 *                 or DBG2 console (D26).
 *   _DSM          the HID over I2C function, once, for a published device
 *                 that lists PNP0C50 or ACPI0C50 (stage N3, I7)
 *   CLKD          once, for a published device that lists QCOM0F10, the
 *                 Qualcomm I2C controller (stage N3, I11)
 * No other method is run. A method that fails never stops the walk.
 */

#include <firmware/acpi/acpica.h>
#include <firmware/acpi/devices.h>
#include <firmware/acpi/namespace.h>
#include <os/syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The list starts with room for this many devices and doubles when full.
#define __INITIAL_NODES 64

// The most console addresses kept from the SPCR and the DBG2 tables.
#define __MAX_CONSOLES 4

// The _STA value of a device without _STA: present, enabled, shown in the
// user interface and functioning (ACPI 6.5, section 6.3.7).
#define __STA_MISSING 0x0FU

// The length of a _DEP log line. Longer lists are cut.
#define __DEP_LINE_LENGTH 200

/**
 * An ID the bus treats in its own way, wherever it is in the device's list
 * of IDs (D14, D26).
 */
struct __IdRule {
    const char*       Id;
    enum AcpiNodeRole Role;
    const char*       Reason;
};

static const struct __IdRule g_idRules[] = {
    // The PCI bus finds the roots and their interrupt links itself.
    { "PNP0A03",  AcpiNodeSkipped,       "PCI root" },
    { "PNP0A08",  AcpiNodeSkipped,       "PCI root" },
    { "PNP0C0F",  AcpiNodeSkipped,       "PCI link" },
    // Containers group other devices. Their children are published.
    { "PNP0A05",  AcpiNodeSkipped,       "container" },
    { "PNP0A06",  AcpiNodeSkipped,       "container" },
    { "ACPI0004", AcpiNodeSkipped,       "container" },
    // The kernel starts the processors from the MADT.
    { "ACPI0007", AcpiNodeSkipped,       "processor" },
    { "ACPI0010", AcpiNodeSkipped,       "processor container" },
    // deviced handles the Generic Event Device itself (stage B5).
    { "ACPI0013", AcpiNodeSkipped,       "GED" },
    // The Windows power engine plug-in. No Vali driver serves it.
    { "PNP0D80",  AcpiNodeSkipped,       "power engine plug-in" },
    // Timers and the interrupt controller of a PC, which the kernel drives.
    { "PNP0103",  AcpiNodeKernelManaged, "HPET" },
    { "PNP0B00",  AcpiNodeKernelManaged, "RTC" },
    { "PNP0100",  AcpiNodeKernelManaged, "PIT" },
    { "PNP0000",  AcpiNodeKernelManaged, "PIC" },
};

/**
 * The physical addresses of the consoles the kernel uses: the serial port of
 * the SPCR and the serial ports of the DBG2. A device whose memory range
 * holds one of them is kernel managed (D26).
 */
struct __Consoles {
    uint64_t Address[__MAX_CONSOLES];
    uint32_t Count;
};

/**
 * The state of one walk.
 */
struct __Walk {
    struct AcpiNodeList*   List;
    struct __Consoles      Consoles;
    // _CCA and _DMA of \_SB, which the devices at the top inherit.
    enum AcpiNodeCoherency RootCoherency;
    int                    RootHasDmaObject;
    // OS_EOK, or OS_EOOM once the list could not grow. The walk stops then.
    oserr_t                Status;
};

/******************************************************************************
 * The consoles of the SPCR and the DBG2.
 *****************************************************************************/

// Adds the address of a generic address structure when it is in memory.
static void
__AddConsole(
    _InOut_ struct __Consoles*          consoles,
    _In_    const ACPI_GENERIC_ADDRESS* address,
    _In_    const char*                 table)
{
    if (address->SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY || address->Address == 0) {
        return;
    }
    if (consoles->Count == __MAX_CONSOLES) {
        WARNING("acpi: the %s console at 0x%llx is one too many, it is not kept from drivers",
                table, (unsigned long long)address->Address);
        return;
    }
    consoles->Address[consoles->Count++] = address->Address;
}

// The serial port of the SPCR. A table shorter than its SerialPort field is
// ignored.
static void
__ReadSpcr(
    _InOut_ struct __Consoles* consoles)
{
    ACPI_TABLE_HEADER* header;
    ACPI_TABLE_SPCR*   spcr;
    ACPI_STATUS        status;

    status = AcpiGetTable(ACPI_SIG_SPCR, 1, &header);
    if (ACPI_FAILURE(status)) {
        return;
    }

    spcr = (ACPI_TABLE_SPCR*)header;
    if (header->Length < ACPI_OFFSET(ACPI_TABLE_SPCR, SerialPort) + sizeof(ACPI_GENERIC_ADDRESS)) {
        WARNING("acpi: the SPCR is %u bytes, too short for its serial port", header->Length);
    } else {
        __AddConsole(consoles, &spcr->SerialPort, "SPCR");
    }
    AcpiPutTable(header);
}

// The first register of every serial port of the DBG2. Each device entry
// and its register list must lie inside the table, or the entry is ignored.
static void
__ReadDbg2(
    _InOut_ struct __Consoles* consoles)
{
    ACPI_TABLE_HEADER*    header;
    ACPI_TABLE_DBG2*      dbg2;
    ACPI_DBG2_DEVICE*     device;
    ACPI_GENERIC_ADDRESS* address;
    uint32_t              offset;
    ACPI_STATUS           status;

    status = AcpiGetTable(ACPI_SIG_DBG2, 1, &header);
    if (ACPI_FAILURE(status)) {
        return;
    }

    dbg2 = (ACPI_TABLE_DBG2*)header;
    if (header->Length < sizeof(ACPI_TABLE_DBG2)) {
        WARNING("acpi: the DBG2 is %u bytes, too short for its header", header->Length);
        AcpiPutTable(header);
        return;
    }

    offset = dbg2->InfoOffset;
    for (uint32_t i = 0; i < dbg2->InfoCount; i++) {
        if (offset > header->Length || header->Length - offset < sizeof(ACPI_DBG2_DEVICE)) {
            WARNING("acpi: DBG2 entry %u lies outside the table", i);
            break;
        }

        device = ACPI_ADD_PTR(ACPI_DBG2_DEVICE, header, offset);
        if (device->Length < sizeof(ACPI_DBG2_DEVICE) || device->Length > header->Length - offset) {
            WARNING("acpi: DBG2 entry %u has a bad length %u", i, device->Length);
            break;
        }

        if (device->PortType == ACPI_DBG2_SERIAL_PORT && device->RegisterCount != 0) {
            if (device->BaseAddressOffset > device->Length ||
                device->Length - device->BaseAddressOffset < sizeof(ACPI_GENERIC_ADDRESS)) {
                WARNING("acpi: DBG2 entry %u has its registers outside the entry", i);
            } else {
                address = ACPI_ADD_PTR(ACPI_GENERIC_ADDRESS, device, device->BaseAddressOffset);
                __AddConsole(consoles, address, "DBG2");
            }
        }
        offset += device->Length;
    }
    AcpiPutTable(header);
}

// Tells whether a memory range that the device uses holds a console. Only
// the kept ranges are checked. A device without _CRS, or whose _CRS failed,
// holds none.
static int
__HoldsConsole(
    _In_ const struct AcpiResources* resources,
    _In_ const struct __Consoles*    consoles)
{
    const struct AcpiRange* range;

    for (uint32_t i = 0; i < resources->RangeCount; i++) {
        range = &resources->Ranges[i];
        if (range->Kind != AcpiRangeMemory) {
            continue;
        }
        for (uint32_t j = 0; j < consoles->Count; j++) {
            if (consoles->Address[j] >= range->Base && consoles->Address[j] - range->Base < range->Length) {
                return 1;
            }
        }
    }
    return 0;
}

/******************************************************************************
 * Identity.
 *****************************************************************************/

// Writes the 7 character form of a compressed EISA ID (PNP0A08) and a NUL
// byte. The integer holds the bytes in the order they are stored in AML: 3
// letters of 5 bits each (1 is 'A'), then 4 hexadecimal digits.
static void
__EisaIdToString(
    _In_  uint32_t value,
    _Out_ char*    text)
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t          id;

    id = ((value & 0xFFU) << 24) | ((value & 0xFF00U) << 8) | ((value >> 8) & 0xFF00U) | (value >> 24);
    text[0] = (char)('@' + ((id >> 26) & 0x1F));
    text[1] = (char)('@' + ((id >> 21) & 0x1F));
    text[2] = (char)('@' + ((id >> 16) & 0x1F));
    text[3] = hex[(id >> 12) & 0xF];
    text[4] = hex[(id >> 8) & 0xF];
    text[5] = hex[(id >> 4) & 0xF];
    text[6] = hex[id & 0xF];
    text[7] = '\0';
}

// Appends one ID to the description. An ID must be 1 to
// ACPI_DEVICE_MAX_ID - 1 visible ASCII characters and fit the space left in
// Ids. Returns 1 when it was added. A refused ID is logged.
static int
__AddId(
    _InOut_ AcpiDevice_t* description,
    _In_    const char*   id,
    _In_    size_t        length,
    _In_    const char*   method)
{
    if (length == 0 || length >= ACPI_DEVICE_MAX_ID) {
        WARNING("acpi: %s of %s is %zu characters long, an ID must have 1 to %u, it is left out",
                method, description->Path, length, ACPI_DEVICE_MAX_ID - 1);
        return 0;
    }

    for (size_t i = 0; i < length; i++) {
        if (id[i] <= ' ' || id[i] > '~') {
            WARNING("acpi: %s of %s holds the byte 0x%02x, it is left out",
                    method, description->Path, (unsigned char)id[i]);
            return 0;
        }
    }

    if (length + 1 > ACPI_DEVICE_MAX_IDS - description->IdLength) {
        WARNING("acpi: %s of %s (%.*s) does not fit in the %u bytes of IDs, it is left out",
                method, description->Path, (int)length, id, ACPI_DEVICE_MAX_IDS);
        return 0;
    }

    memcpy(&description->Ids[description->IdLength], id, length);
    description->Ids[description->IdLength + length] = '\0';
    description->IdLength += (uint32_t)(length + 1);
    return 1;
}

// Appends the ID that one object of _HID or _CID holds: an EISA ID integer or
// a string. Returns 1 when it was added.
static int
__AddIdObject(
    _InOut_ AcpiDevice_t*      description,
    _In_    const ACPI_OBJECT* object,
    _In_    const char*        method)
{
    char eisa[8];

    switch (object->Type) {
        case ACPI_TYPE_INTEGER:
            if (object->Integer.Value > ACPI_UINT32_MAX) {
                WARNING("acpi: %s of %s is the integer 0x%llx, which is no EISA ID, it is left out",
                        method, description->Path, (unsigned long long)object->Integer.Value);
                return 0;
            }
            __EisaIdToString((uint32_t)object->Integer.Value, eisa);
            return __AddId(description, eisa, strlen(eisa), method);
        case ACPI_TYPE_STRING:
            return __AddId(
                description,
                object->String.Pointer,
                strnlen(object->String.Pointer, object->String.Length),
                method
            );
        default:
            WARNING("acpi: %s of %s has the object type %u, it is left out",
                    method, description->Path, object->Type);
            return 0;
    }
}

// The answer of __Evaluate.
enum __ObjectState {
    // The device has no such object. Nothing was run.
    __ObjectMissing,
    // The object exists. The status of the call tells whether it worked.
    __ObjectPresent
};

// Runs a method or reads a named object of the device. On AE_OK the buffer
// holds an object, allocated by ACPICA, that must be freed with ACPI_FREE.
// A method that returns nothing gives AE_OK without an object in ACPICA, so
// it is answered as AE_NULL_OBJECT here, and no caller reads a NULL object.
// A missing object is told apart from one that fails, as a method that
// fails may also answer AE_NOT_FOUND (a name it uses is missing).
static ACPI_STATUS
__Evaluate(
    _In_  ACPI_HANDLE         handle,
    _In_  const char*         name,
    _Out_ ACPI_BUFFER*        buffer,
    _Out_ enum __ObjectState* state)
{
    ACPI_HANDLE object;
    ACPI_STATUS status;

    buffer->Length = ACPI_ALLOCATE_BUFFER;
    buffer->Pointer = NULL;

    // Checking first also keeps ACPICA from logging a missing object.
    status = AcpiGetHandle(handle, (char*)name, &object);
    if (ACPI_FAILURE(status)) {
        *state = __ObjectMissing;
        return AE_NOT_FOUND;
    }
    *state = __ObjectPresent;
    status = AcpiEvaluateObject(handle, (char*)name, NULL, buffer);
    if (ACPI_SUCCESS(status) && buffer->Pointer == NULL) {
        return AE_NULL_OBJECT;
    }
    return status;
}

// Reads _HID. state tells whether the device has one. Returns AE_OK with an
// ID, or the error of _HID. A _HID that is not a valid ID is AE_TYPE.
static ACPI_STATUS
__ReadHid(
    _In_    ACPI_HANDLE         handle,
    _InOut_ AcpiDevice_t*       description,
    _Out_   enum __ObjectState* state)
{
    ACPI_BUFFER buffer;
    ACPI_STATUS status;

    status = __Evaluate(handle, METHOD_NAME__HID, &buffer, state);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    if (!__AddIdObject(description, buffer.Pointer, METHOD_NAME__HID)) {
        status = AE_TYPE;
    }
    ACPI_FREE(buffer.Pointer);
    return status;
}

// Reads _CID: one ID, or a package of them. Each ID that does not fit is left
// out, the others are kept.
static void
__ReadCid(
    _In_    ACPI_HANDLE   handle,
    _InOut_ AcpiDevice_t* description)
{
    ACPI_BUFFER        buffer;
    ACPI_OBJECT*       object;
    enum __ObjectState state;
    ACPI_STATUS        status;

    status = __Evaluate(handle, METHOD_NAME__CID, &buffer, &state);
    if (state == __ObjectMissing) {
        return;
    }
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: _CID of %s failed (%s)", description->Path, AcpiFormatException(status));
        return;
    }

    object = buffer.Pointer;
    if (object->Type == ACPI_TYPE_PACKAGE) {
        for (UINT32 i = 0; i < object->Package.Count; i++) {
            __AddIdObject(description, &object->Package.Elements[i], METHOD_NAME__CID);
        }
    } else {
        __AddIdObject(description, object, METHOD_NAME__CID);
    }
    ACPI_FREE(buffer.Pointer);
}

// Tells whether every byte is printable ASCII, the space included.
static int
__IsPrintable(
    _In_ const char* text,
    _In_ size_t      length)
{
    for (size_t i = 0; i < length; i++) {
        if (text[i] < ' ' || text[i] > '~') {
            return 0;
        }
    }
    return 1;
}

// Reads _UID. An integer is written in decimal. A string must be printable
// ASCII and shorter than ACPI_DEVICE_MAX_UID. A _UID that can't be kept is
// logged, and Uid stays empty.
static void
__ReadUid(
    _In_    ACPI_HANDLE   handle,
    _InOut_ AcpiDevice_t* description)
{
    ACPI_BUFFER        buffer;
    ACPI_OBJECT*       object;
    size_t             length;
    enum __ObjectState state;
    ACPI_STATUS        status;

    status = __Evaluate(handle, METHOD_NAME__UID, &buffer, &state);
    if (state == __ObjectMissing) {
        return;
    }
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: _UID of %s failed (%s)", description->Path, AcpiFormatException(status));
        return;
    }

    object = buffer.Pointer;
    if (object->Type == ACPI_TYPE_INTEGER) {
        snprintf(description->Uid, sizeof(description->Uid), "%llu", (unsigned long long)object->Integer.Value);
    } else if (object->Type == ACPI_TYPE_STRING) {
        length = strnlen(object->String.Pointer, object->String.Length);
        if (length >= sizeof(description->Uid)) {
            WARNING("acpi: _UID of %s is %zu characters long, at most %zu fit, it is left out",
                    description->Path, length, sizeof(description->Uid) - 1);
        } else if (!__IsPrintable(object->String.Pointer, length)) {
            WARNING("acpi: _UID of %s holds a byte that is not printable ASCII, it is left out",
                    description->Path);
        } else {
            memcpy(description->Uid, object->String.Pointer, length);
            description->Uid[length] = '\0';
        }
    } else {
        WARNING("acpi: _UID of %s has the object type %u, it is left out", description->Path, object->Type);
    }
    ACPI_FREE(buffer.Pointer);
}

// Reads _ADR. Returns 1 when the device has _ADR, even when reading it
// failed. HasAddress tells whether Address holds its value.
static int
__ReadAddress(
    _In_    ACPI_HANDLE      handle,
    _InOut_ struct AcpiNode* node)
{
    ACPI_BUFFER        buffer;
    ACPI_OBJECT*       object;
    enum __ObjectState state;
    ACPI_STATUS        status;

    status = __Evaluate(handle, METHOD_NAME__ADR, &buffer, &state);
    if (state == __ObjectMissing) {
        return 0;
    }
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: _ADR of %s failed (%s)", node->Description.Path, AcpiFormatException(status));
        return 1;
    }

    object = buffer.Pointer;
    if (object->Type == ACPI_TYPE_INTEGER) {
        node->Address = object->Integer.Value;
        node->HasAddress = 1;
    } else {
        NOTICE("acpi: _ADR of %s has the object type %u", node->Description.Path, object->Type);
    }
    ACPI_FREE(buffer.Pointer);
    return 1;
}

// Counts the entries of _DEP and logs the devices it names (D15). Nothing
// waits for them.
static void
__ReadDependencies(
    _In_    ACPI_HANDLE      handle,
    _InOut_ struct AcpiNode* node)
{
    char               line[__DEP_LINE_LENGTH];
    char               target[ACPI_DEVICE_MAX_PATH];
    ACPI_BUFFER        name;
    ACPI_BUFFER        buffer;
    ACPI_OBJECT*       object;
    ACPI_OBJECT*       element;
    size_t             used = 0;
    int                written;
    enum __ObjectState state;
    ACPI_STATUS        status;

    status = __Evaluate(handle, "_DEP", &buffer, &state);
    if (state == __ObjectMissing) {
        return;
    }
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: _DEP of %s failed (%s)", node->Description.Path, AcpiFormatException(status));
        return;
    }

    object = buffer.Pointer;
    if (object->Type != ACPI_TYPE_PACKAGE) {
        NOTICE("acpi: _DEP of %s has the object type %u", node->Description.Path, object->Type);
        ACPI_FREE(buffer.Pointer);
        return;
    }

    line[0] = '\0';
    node->Dependencies = object->Package.Count;
    for (UINT32 i = 0; i < object->Package.Count; i++) {
        element = &object->Package.Elements[i];
        strcpy(target, "?");
        if (element->Type == ACPI_TYPE_LOCAL_REFERENCE && element->Reference.Handle != NULL) {
            name.Length = sizeof(target);
            name.Pointer = target;
            status = AcpiGetName(element->Reference.Handle, ACPI_FULL_PATHNAME, &name);
            if (ACPI_FAILURE(status)) {
                strcpy(target, "?");
            }
        }

        // snprintf cuts the line at its end. Once it is full, the rest of
        // the list is left out of the log, but still counted.
        written = snprintf(&line[used], sizeof(line) - used, " %s", target);
        if (written < 0 || (size_t)written >= sizeof(line) - used) {
            break;
        }
        used += (size_t)written;
    }
    NOTICE("acpi: _DEP of %s:%s", node->Description.Path, line);
    ACPI_FREE(buffer.Pointer);
}

/******************************************************************************
 * Values of HID over I2C devices and Qualcomm I2C controllers (stage N3).
 *****************************************************************************/

// The HID over I2C _DSM (Microsoft's "HID over I2C protocol specification",
// and i2c_hid_acpi_get_descriptor in Linux): UUID
// 3cdff6f7-4267-4555-ad05-b30a3d8938de, revision 1, function 1 answers the
// register of the HID descriptor. The UUID is written in the byte order of
// ToUUID: the first three groups little endian, the last two as written.
static const uint8_t g_hidDsmUuid[16] = {
    0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45,
    0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE
};
#define __HID_DSM_REVISION 1
#define __HID_DSM_FUNCTION 1

// A HID descriptor register is a 16-bit register address.
#define __HID_REGISTER_LIMIT 0xFFFFU

// One CLKD row, as the Asus Zenbook A16 has it: seven integers. The first is
// 0 in every row there, and its meaning is not known, so it is not handed
// over. Then the source clock in kHz (19200), the bus speed in kHz (100, 400,
// 1000), the clock divider and the cycle, high and low counts of SCL, the
// fields of Linux's geni_i2c_clk_map for a 19.2 MHz source.
#define __I2C_CLOCK_FIELDS 7

// Runs the HID over I2C _DSM once (I7). A missing or failing _DSM, and an
// answer that is no 16-bit integer, leave the device without the value. Each
// such device gets one NOTICE line, which only the serial port shows, and
// the bus logs one warning for all of them (bus.c). The driver then fails its start with its own line.
static void
__ReadHidDescriptor(
    _In_    ACPI_HANDLE      handle,
    _InOut_ struct AcpiNode* node)
{
    ACPI_OBJECT_LIST arguments;
    ACPI_OBJECT      values[4];
    ACPI_BUFFER      buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT*     object;
    ACPI_HANDLE      method;
    ACPI_STATUS      status;

    status = AcpiGetHandle(handle, "_DSM", &method);
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: %s has no _DSM, the register of its HID descriptor is not known", node->Description.Path);
        node->HidDescriptorState = AcpiValueMissing;
        return;
    }

    values[0].Type = ACPI_TYPE_BUFFER;
    values[0].Buffer.Length = sizeof(g_hidDsmUuid);
    values[0].Buffer.Pointer = (UINT8*)g_hidDsmUuid;
    values[1].Type = ACPI_TYPE_INTEGER;
    values[1].Integer.Value = __HID_DSM_REVISION;
    values[2].Type = ACPI_TYPE_INTEGER;
    values[2].Integer.Value = __HID_DSM_FUNCTION;
    values[3].Type = ACPI_TYPE_PACKAGE;
    values[3].Package.Count = 0;
    values[3].Package.Elements = NULL;
    arguments.Count = 4;
    arguments.Pointer = values;

    status = AcpiEvaluateObject(handle, "_DSM", &arguments, &buffer);
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: the HID _DSM of %s failed (%s), the register of its HID descriptor is not known",
               node->Description.Path, AcpiFormatException(status));
        node->HidDescriptorState = AcpiValueFailed;
        return;
    }

    object = buffer.Pointer;
    if (object == NULL || object->Type != ACPI_TYPE_INTEGER || object->Integer.Value > __HID_REGISTER_LIMIT) {
        NOTICE("acpi: the HID _DSM of %s answered no 16-bit register (type %u), the register of its HID "
               "descriptor is not known", node->Description.Path, object != NULL ? object->Type : 0);
        node->HidDescriptorState = AcpiValueFailed;
        ACPI_FREE(buffer.Pointer);
        return;
    }

    node->HidDescriptorAddress = (uint32_t)object->Integer.Value;
    node->HidDescriptorState = AcpiValueRead;
    ACPI_FREE(buffer.Pointer);
}

// Copies one CLKD row of seven integers. Returns 0 when one of them is no
// 32-bit integer.
static int
__CopyI2cClock(
    _In_  const ACPI_OBJECT*     values,
    _Out_ struct DeviceI2cClock* clock)
{
    uint32_t fields[__I2C_CLOCK_FIELDS];

    for (int i = 0; i < __I2C_CLOCK_FIELDS; i++) {
        if (values[i].Type != ACPI_TYPE_INTEGER || values[i].Integer.Value > ACPI_UINT32_MAX) {
            return 0;
        }
        fields[i] = (uint32_t)values[i].Integer.Value;
    }
    clock->SourceKhz = fields[1];
    clock->BusKhz = fields[2];
    clock->Divider = fields[3];
    clock->Cycle = fields[4];
    clock->High = fields[5];
    clock->Low = fields[6];
    return 1;
}

// Keeps the rows of a CLKD package, the form of the Zenbook's DSDT: a
// package of rows, each a package of seven integers, ended by a row of
// zeroes, which is not kept. Returns 0 for any other form. Rows past
// DEVICE_CONNECTIONS_MAX_I2C_CLOCKS are left out with one NOTICE line.
static int
__KeepI2cClocks(
    _In_    const ACPI_OBJECT* package,
    _InOut_ struct AcpiNode*   node)
{
    const ACPI_OBJECT*    row;
    struct DeviceI2cClock clock;
    uint32_t              kept = 0;

    if (package->Package.Count == 0) {
        return 0;
    }

    for (uint32_t i = 0; i < package->Package.Count; i++) {
        row = &package->Package.Elements[i];
        if (row->Type != ACPI_TYPE_PACKAGE || row->Package.Count != __I2C_CLOCK_FIELDS) {
            return 0;
        }
        if (!__CopyI2cClock(row->Package.Elements, &clock)) {
            return 0;
        }

        // The row of zeroes ends the table. It is checked before the count,
        // so a full table with its row of zeroes is no table that is too long.
        if (clock.SourceKhz == 0 && clock.BusKhz == 0) {
            break;
        }
        if (kept == DEVICE_CONNECTIONS_MAX_I2C_CLOCKS) {
            NOTICE("acpi: CLKD of %s has more than %u rows, the first %u are kept", node->Description.Path,
                   DEVICE_CONNECTIONS_MAX_I2C_CLOCKS, DEVICE_CONNECTIONS_MAX_I2C_CLOCKS);
            break;
        }
        node->I2cClocks[kept] = clock;
        kept++;
    }
    if (kept == 0) {
        return 0;
    }
    node->I2cClockCount = kept;
    return 1;
}

// Reads the bus speed table CLKD of a Qualcomm I2C controller once (I11).
// A missing or failing CLKD, or one of another form, leaves the device
// without the table. Each such device gets one NOTICE line, which only the
// serial port shows, and the bus logs one warning for all of them (bus.c),
// so the screen loses one line.
static void
__ReadI2cClocks(
    _In_    ACPI_HANDLE      handle,
    _InOut_ struct AcpiNode* node)
{
    ACPI_BUFFER        buffer;
    enum __ObjectState state;
    ACPI_STATUS        status;

    status = __Evaluate(handle, "CLKD", &buffer, &state);
    if (state == __ObjectMissing) {
        NOTICE("acpi: %s has no CLKD, its bus speed table is not known", node->Description.Path);
        node->I2cClockState = AcpiValueMissing;
        return;
    }
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: CLKD of %s failed (%s), its bus speed table is not known", node->Description.Path,
               AcpiFormatException(status));
        node->I2cClockState = AcpiValueFailed;
        return;
    }

    // __Evaluate answers a method that returns nothing as a failure, so
    // the object is there.
    if (((ACPI_OBJECT*)buffer.Pointer)->Type != ACPI_TYPE_PACKAGE || !__KeepI2cClocks(buffer.Pointer, node)) {
        NOTICE("acpi: CLKD of %s is no table of rows of seven integers, its bus speed table is not known",
               node->Description.Path);
        node->I2cClockCount = 0;
        node->I2cClockState = AcpiValueFailed;
        ACPI_FREE(buffer.Pointer);
        return;
    }
    node->I2cClockState = AcpiValueRead;
    ACPI_FREE(buffer.Pointer);
}

// Reads the values that only some published devices have. Kernel-managed
// devices never get a driver, so nothing is read for them.
static void
__ReadDeviceValues(
    _In_    ACPI_HANDLE      handle,
    _InOut_ struct AcpiNode* node)
{
    if (node->Role != AcpiNodePublished) {
        return;
    }
    if (AcpiDeviceHasId(&node->Description, "PNP0C50") || AcpiDeviceHasId(&node->Description, "ACPI0C50")) {
        __ReadHidDescriptor(handle, node);
    }
    if (AcpiDeviceHasId(&node->Description, "QCOM0F10")) {
        __ReadI2cClocks(handle, node);
    }
}

/******************************************************************************
 * The walk.
 *****************************************************************************/

// Adds an empty node at the end of the list. Returns NULL when the list
// can't grow.
static struct AcpiNode*
__AppendNode(
    _InOut_ struct AcpiNodeList* list)
{
    struct AcpiNode* nodes;
    uint32_t         capacity;

    if (list->Count == list->Capacity) {
        capacity = list->Capacity == 0 ? __INITIAL_NODES : list->Capacity * 2;
        if (capacity <= list->Capacity) {
            return NULL;
        }
        nodes = realloc(list->Nodes, capacity * sizeof(struct AcpiNode));
        if (nodes == NULL) {
            return NULL;
        }
        list->Nodes = nodes;
        list->Capacity = capacity;
    }

    nodes = &list->Nodes[list->Count++];
    memset(nodes, 0, sizeof(struct AcpiNode));
    return nodes;
}

// Finds the node of a handle, from the end, as a parent was added shortly
// before its children.
static uint32_t
__FindNode(
    _In_ const struct AcpiNodeList* list,
    _In_ ACPI_HANDLE                handle)
{
    for (uint32_t i = list->Count; i > 0; i--) {
        if (list->Nodes[i - 1].Handle == handle) {
            return i - 1;
        }
    }
    return ACPI_NODE_NONE;
}

// Sets Parent and Owner of the newest node. Objects that are not devices
// (a processor or thermal zone object, \_SB_ itself) are passed by.
static void
__FindAncestors(
    _In_    const struct AcpiNodeList* list,
    _In_    ACPI_HANDLE                handle,
    _InOut_ struct AcpiNode*           node)
{
    ACPI_HANDLE current = handle;
    uint32_t    index;

    node->Parent = ACPI_NODE_NONE;
    node->Owner = ACPI_NODE_NONE;
    while (ACPI_SUCCESS(AcpiGetParent(current, &current))) {
        index = __FindNode(list, current);
        if (index == ACPI_NODE_NONE) {
            continue;
        }
        if (node->Parent == ACPI_NODE_NONE) {
            node->Parent = index;
        }
        if (list->Nodes[index].Description.IdLength != 0) {
            node->Owner = index;
            return;
        }
    }
}

// Applies the _STA rules of D13. Returns 1 when _STA settled the role.
static int
__ApplyStatus(
    _In_    ACPI_HANDLE      handle,
    _InOut_ struct AcpiNode* node)
{
    ACPI_BUFFER        buffer;
    ACPI_OBJECT*       object;
    UINT32             value;
    enum __ObjectState state;
    ACPI_STATUS        status;

    status = __Evaluate(handle, METHOD_NAME__STA, &buffer, &state);
    if (state == __ObjectMissing) {
        node->Description.Status = __STA_MISSING;
        return 0;
    }
    if (ACPI_FAILURE(status)) {
        node->Role = AcpiNodeStatusFailed;
        node->Failure = AcpiFormatException(status);
        return 1;
    }

    object = buffer.Pointer;
    if (object->Type != ACPI_TYPE_INTEGER) {
        ACPI_FREE(buffer.Pointer);
        node->Role = AcpiNodeStatusFailed;
        node->Failure = AcpiFormatException(AE_TYPE);
        return 1;
    }
    value = (UINT32)object->Integer.Value;
    ACPI_FREE(buffer.Pointer);

    node->Description.Status = value;
    if ((value & ACPI_STA_DEVICE_PRESENT) && (value & ACPI_STA_DEVICE_ENABLED)) {
        return 0;
    }

    // Present but not enabled, or not present but functioning: the device is
    // not published, but its children are walked. Neither present nor
    // functioning: the children are hidden too.
    if ((value & ACPI_STA_DEVICE_PRESENT) || (value & ACPI_STA_DEVICE_FUNCTIONING)) {
        node->Role = AcpiNodeHidden;
    } else {
        node->Role = AcpiNodeAbsent;
    }
    return 1;
}

// Reads _CCA of one object (a device, or \_SB). A missing _CCA is
// AcpiCoherencyMissing. One that fails or is not the integer 0 or 1 is
// AcpiCoherencyInvalid, with a warning that names the object.
static enum AcpiNodeCoherency
__ReadCoherency(
    _In_ ACPI_HANDLE handle,
    _In_ const char* path)
{
    ACPI_BUFFER            buffer;
    ACPI_OBJECT*           object;
    enum __ObjectState     state;
    enum AcpiNodeCoherency coherency;
    ACPI_STATUS            status;

    status = __Evaluate(handle, "_CCA", &buffer, &state);
    if (state == __ObjectMissing) {
        return AcpiCoherencyMissing;
    }
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: _CCA of %s failed (%s), the device gets no DMA", path, AcpiFormatException(status));
        return AcpiCoherencyInvalid;
    }

    object = buffer.Pointer;
    if (object->Type != ACPI_TYPE_INTEGER || object->Integer.Value > 1) {
        WARNING("acpi: _CCA of %s is not 0 or 1 (type %u), the device gets no DMA", path, object->Type);
        coherency = AcpiCoherencyInvalid;
    } else {
        coherency = object->Integer.Value != 0 ? AcpiCoherencyCoherent : AcpiCoherencyNonCoherent;
    }
    ACPI_FREE(buffer.Pointer);
    return coherency;
}

// Tells whether an object has a child named _DMA.
static int
__HasDmaObject(
    _In_ ACPI_HANDLE handle)
{
    ACPI_HANDLE object;

    return ACPI_SUCCESS(AcpiGetHandle(handle, (char*)METHOD_NAME__DMA, &object));
}

// Reads the DMA properties of a device (D21). The first _CCA found going
// down from \_SB decides, as ACPI 6.5 (section 6.2.17) says, so a device
// below one with _CCA does not read its own. A _DMA on the device or on any
// device above it is noted. The walk visits a parent before its children,
// so the parent's values are final here.
static void
__ReadDmaProperties(
    _In_    ACPI_HANDLE          handle,
    _In_    const struct __Walk* walk,
    _InOut_ struct AcpiNode*     node)
{
    enum AcpiNodeCoherency inherited = walk->RootCoherency;
    int                    hasDmaObject = walk->RootHasDmaObject;

    if (node->Parent != ACPI_NODE_NONE) {
        inherited = walk->List->Nodes[node->Parent].Coherency;
        hasDmaObject = walk->List->Nodes[node->Parent].HasDmaObject;
    }

    if (inherited != AcpiCoherencyMissing) {
        node->Coherency = inherited;
    } else {
        node->Coherency = __ReadCoherency(handle, node->Description.Path);
    }
    node->HasDmaObject = hasDmaObject || __HasDmaObject(handle);
}

// Applies the ID rules of D14 and D26 to a device with a _HID. The first ID
// of the list that has a rule decides, so the _HID comes before each _CID.
static void
__ApplyIdRules(
    _InOut_ struct AcpiNode* node)
{
    const AcpiDevice_t* description = &node->Description;
    const char*         id;
    uint32_t            offset = 0;

    while (offset < description->IdLength) {
        id = &description->Ids[offset];
        for (size_t i = 0; i < sizeof(g_idRules) / sizeof(g_idRules[0]); i++) {
            if (!strcmp(id, g_idRules[i].Id)) {
                node->Role = g_idRules[i].Role;
                node->Reason = g_idRules[i].Reason;
                return;
            }
        }
        offset += (uint32_t)strlen(id) + 1;
    }
    node->Role = AcpiNodePublished;
}

// Called by AcpiWalkNamespace for each device, parents before children.
// Always answers AE_OK, so a device that fails never stops the walk. Only a
// list that can't grow stops it.
static ACPI_STATUS
__VisitDevice(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      result)
{
    struct __Walk*     walk = context;
    struct AcpiNode*   node;
    char               name[ACPI_NAMESEG_SIZE + 1];
    ACPI_BUFFER        buffer = { sizeof(name), name };
    enum __ObjectState hidState;
    ACPI_STATUS        status;
    oserr_t            readStatus;
    int                pathFits;

    _CRT_UNUSED(result);

    // ACPICA creates \_SB_ and \_TZ_ itself. They are scopes, not devices of
    // the tables, and devices below them start at the bus root.
    if (level == 1) {
        status = AcpiGetName(handle, ACPI_SINGLE_NAME, &buffer);
        if (ACPI_SUCCESS(status) && (!strcmp(name, "_SB_") || !strcmp(name, "_TZ_"))) {
            return AE_OK;
        }
    }

    node = __AppendNode(walk->List);
    if (node == NULL) {
        ERROR("acpi: no memory to list more than %u namespace devices", walk->List->Count);
        walk->Status = OS_EOOM;
        return AE_CTRL_TERMINATE;
    }
    node->Handle = handle;
    node->Description.Base.Length = sizeof(AcpiDevice_t);
    node->Description.Version = ACPI_DEVICE_VERSION;
    __FindAncestors(walk->List, handle, node);

    buffer.Length = sizeof(node->Description.Path);
    buffer.Pointer = node->Description.Path;
    status = AcpiGetName(handle, ACPI_FULL_PATHNAME, &buffer);
    pathFits = ACPI_SUCCESS(status);
    if (!pathFits) {
        node->Description.Path[0] = '\0';
    }

    // Nothing below an absent device is run (D13).
    if (node->Parent != ACPI_NODE_NONE &&
        (walk->List->Nodes[node->Parent].Role == AcpiNodeAbsent ||
         walk->List->Nodes[node->Parent].Role == AcpiNodeBelowAbsent)) {
        node->Role = AcpiNodeBelowAbsent;
        return AE_OK;
    }

    // _STA comes first. The _HID of a device that _STA hides is still read,
    // so the log can name it, and a failing _HID is then ignored.
    if (__ApplyStatus(handle, node)) {
        (void)__ReadHid(handle, &node->Description, &hidState);
        __ReadDependencies(handle, node);
        // The children of a hidden device or one whose _STA failed are
        // walked and inherit its DMA properties. Nothing is run below an
        // absent device.
        if (node->Role != AcpiNodeAbsent) {
            __ReadDmaProperties(handle, walk, node);
        }
        return AE_OK;
    }
    __ReadDmaProperties(handle, walk, node);

    if (!pathFits) {
        node->Role = AcpiNodeRefused;
        node->Reason = "path too long";
        return AE_OK;
    }

    status = __ReadHid(handle, &node->Description, &hidState);
    if (hidState == __ObjectMissing) {
        node->Role = __ReadAddress(handle, node) ? AcpiNodeCompanion : AcpiNodeNoIdentity;
        __ReadDependencies(handle, node);
        return AE_OK;
    }
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: _HID of %s is not usable (%s), the device is not published",
                node->Description.Path, AcpiFormatException(status));
        node->Description.IdLength = 0;
        node->Role = AcpiNodeRefused;
        node->Reason = status == AE_TYPE ? "bad _HID" : "_HID failed";
        return AE_OK;
    }

    __ReadCid(handle, &node->Description);
    __ReadUid(handle, &node->Description);
    __ReadDependencies(handle, node);

    __ApplyIdRules(node);
    if (node->Role != AcpiNodePublished && node->Role != AcpiNodeKernelManaged) {
        return AE_OK;
    }

    // _CRS runs once here, and the bus serves every later request from the
    // kept result. A _CRS that fails is recorded in it, and the bus logs it.
    readStatus = AcpiResourcesRead(handle, node->Description.Path, &node->Resources);
    if (readStatus != OS_EOK) {
        ERROR("acpi: the resources of %s could not be read (%u)", node->Description.Path, readStatus);
    }

    if (node->Role == AcpiNodePublished && __HoldsConsole(&node->Resources, &walk->Consoles)) {
        node->Role = AcpiNodeKernelManaged;
        node->Reason = "console";
    }

    // The HID descriptor register and the bus speed table are read once
    // here, like _CRS, and kept for the device's driver.
    __ReadDeviceValues(handle, node);
    return AE_OK;
}

// Reads _CCA and _DMA of \_SB, the scope of every device of the system bus.
// Linux reads them too, as \_SB is a device there (LNXSYBUS).
static void
__ReadRootDmaProperties(
    _InOut_ struct __Walk* walk)
{
    ACPI_HANDLE systemBus;
    ACPI_STATUS status;

    walk->RootCoherency = AcpiCoherencyMissing;
    walk->RootHasDmaObject = 0;
    status = AcpiGetHandle(NULL, "\\_SB", &systemBus);
    if (ACPI_FAILURE(status)) {
        return;
    }
    walk->RootCoherency = __ReadCoherency(systemBus, "\\_SB_");
    walk->RootHasDmaObject = __HasDmaObject(systemBus);
}

oserr_t
AcpiDevicesCollect(
    _InOut_ struct AcpiNodeList* list)
{
    struct __Walk walk = { .List = list, .Status = OS_EOK };
    ACPI_STATUS   status;

    // ACPICA must only run on the AML thread (D12).
    if (!AcpiAmlThreadIsCurrent()) {
        ERROR("acpi: the namespace walk was called outside the AML thread");
        return OS_EPERMISSIONS;
    }

    __ReadSpcr(&walk.Consoles);
    __ReadDbg2(&walk.Consoles);
    __ReadRootDmaProperties(&walk);

    status = AcpiWalkNamespace(
        ACPI_TYPE_DEVICE,
        ACPI_ROOT_OBJECT,
        ACPI_UINT32_MAX,
        __VisitDevice,
        NULL,
        &walk,
        NULL
    );
    if (walk.Status != OS_EOK) {
        return walk.Status;
    }

    // A walk that ACPICA ends early keeps the devices it listed.
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: the namespace walk ended early after %u devices: %s",
                list->Count, AcpiFormatException(status));
    }
    return OS_EOK;
}

void
AcpiNodeListDestroy(
    _InOut_ struct AcpiNodeList* list)
{
    for (uint32_t i = 0; i < list->Count; i++) {
        AcpiResourcesDestroy(&list->Nodes[i].Resources);
    }
    free(list->Nodes);
    list->Nodes = NULL;
    list->Count = 0;
    list->Capacity = 0;
}
