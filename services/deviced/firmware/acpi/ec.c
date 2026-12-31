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
 * ACPI Embedded Controller driver (ECDT and PNP0C09) for deviced.
 *
 * Register ordering differs between the two descriptions:
 * - ECDT table: Control (command/status) comes first, Data comes second.
 * - PNP0C09 _CRS: Data comes first, Control (command/status) comes second
 *   (ACPI 6.5, section 12.11.1).
 *
 * The GPE handler runs on the SCI job and must never touch EC I/O ports
 * (see the port window rule in sci.c). It queues _Qxx draining onto the AML
 * thread, which finishes the GPE after the query loop completes.
 */

#include <ddk/devices/acpi.h>
#include <ddk/firmware/firmware.h>
#include <firmware/acpi/ec.h>
#include <os/syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

// Maximum number of EC devices tracked at once.
#define __ACPI_EC_MAX_DEVICES               4U

// EC status register bits (ACPI 6.5, section 12.2.1).
#define ACPI_EC_STATUS_OBF                  0x01U  // Output buffer full (data ready to read).
#define ACPI_EC_STATUS_IBF                  0x02U  // Input buffer full (busy).
#define ACPI_EC_STATUS_CMD                  0x08U  // Last byte written was a command.
#define ACPI_EC_STATUS_BURST                0x10U  // Controller is in burst mode.
#define ACPI_EC_STATUS_SCI_EVT              0x20U  // SCI event pending (_Qxx query).
#define ACPI_EC_STATUS_SMI_EVT              0x40U  // SMI event pending.

// EC command bytes (ACPI 6.5, section 12.3).
#define ACPI_EC_CMD_READ                    0x80U  // RD_EC: read byte from EC space.
#define ACPI_EC_CMD_WRITE                   0x81U  // WR_EC: write byte to EC space.
#define ACPI_EC_CMD_BURST_ENABLE            0x82U  // BE_EC: enter burst mode.
#define ACPI_EC_CMD_BURST_DISABLE           0x83U  // BD_EC: leave burst mode.
#define ACPI_EC_CMD_QUERY                   0x84U  // QR_EC: query pending event code.
#define ACPI_EC_BURST_ACK                   0x90U

// EC address space covers 256 byte offsets (0x00..0xFF).
#define ACPI_EC_SPACE_SIZE                  256U

// Overridable timings so host tests can shorten waits.
#ifndef ACPI_EC_TIMEOUT_MS
#define ACPI_EC_TIMEOUT_MS                  500U
#endif
#ifndef ACPI_EC_POLL_US
#define ACPI_EC_POLL_US                     50U
#endif
#ifndef ACPI_EC_GLOBAL_LOCK_TIMEOUT_MS
#define ACPI_EC_GLOBAL_LOCK_TIMEOUT_MS      500U
#endif
#ifndef ACPI_EC_MAX_QUERIES_PER_EVENT
#define ACPI_EC_MAX_QUERIES_PER_EVENT       32U
#endif

// Number of short stall polls (~1 ms) before falling back to 1 ms sleeps.
#define __ACPI_EC_FAST_POLLS                20U

// AcpiOsGetTimer returns 100 nanosecond ticks.
#define __ACPI_EC_TICKS_PER_MS              10000ULL

// _STA default when the method is missing (present, enabled, UI, functioning).
#define __ACPI_EC_STA_MISSING               0x0FU

/**
 * Lifecycle state of one Embedded Controller record.
 */
enum __AcpiEcState {
    __AcpiEcUnused = 0,
    __AcpiEcEarly,
    __AcpiEcBound,
    __AcpiEcStopped
};

/**
 * Whether the ACPI_ADR_SPACE_EC operation region handler is installed.
 */
enum __AcpiEcHandlerState {
    __AcpiEcHandlerNone = 0,
    __AcpiEcHandlerInstalled
};

/**
 * State of the EC's GPE configuration and enablement.
 */
enum __AcpiEcGpeState {
    __AcpiEcGpeNone = 0,
    __AcpiEcGpeConfigured,
    __AcpiEcGpeEnabled
};

/**
 * Whether EC transactions must acquire the ACPI global lock (_GLK != 0).
 */
enum __AcpiEcLockMode {
    __AcpiEcLockNone = 0,
    __AcpiEcLockGlobalLock
};

/**
 * One EC register (either Control/Status or Data).
 */
struct __AcpiEcRegister {
    UINT8  SpaceId;
    UINT64 Address;
};

/**
 * Tracked Embedded Controller device state.
 */
struct __AcpiEcDevice {
    enum __AcpiEcState        State;
    enum __AcpiEcHandlerState HandlerState;
    enum __AcpiEcGpeState     GpeState;
    enum __AcpiEcLockMode     LockMode;
    ACPI_HANDLE               Handle;
    char                      Path[ACPI_DEVICE_MAX_PATH];
    UINT32                    Uid;
    struct __AcpiEcRegister   Control;
    struct __AcpiEcRegister   Data;
    ACPI_HANDLE               GpeDevice;
    UINT32                    GpeNumber;
    mtx_t                     Lock;
};

/**
 * Collector used when walking a PNP0C09 device's _CRS descriptors.
 */
struct __AcpiEcCrsCollector {
    UINT32                  Count;
    struct __AcpiEcRegister Registers[2];
};

static struct __AcpiEcDevice g_ecDevices[__ACPI_EC_MAX_DEVICES];
static UINT32                g_ecCount;

/******************************************************************************
 * Low-level register I/O and waiting.
 *****************************************************************************/

static int
__EcIsValidRegister(
    _In_ const struct __AcpiEcRegister* reg)
{
    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_IO) {
        return reg->Address <= 0xFFFFULL;
    }
    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        return reg->Address != 0;
    }
    return 0;
}

static ACPI_STATUS
__EcReadRegister(
    _In_  const struct __AcpiEcRegister* reg,
    _Out_ UINT8*                         valueOut)
{
    ACPI_STATUS status;

    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_IO) {
        UINT32 raw = 0;

        status = AcpiOsReadPort((ACPI_IO_ADDRESS)reg->Address, &raw, 8);
        if (ACPI_FAILURE(status)) {
            return status;
        }
        *valueOut = (UINT8)(raw & 0xFFU);
        return AE_OK;
    }

    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        UINT64 raw = 0;

        status = AcpiOsReadMemory((ACPI_PHYSICAL_ADDRESS)reg->Address, &raw, 8);
        if (ACPI_FAILURE(status)) {
            return status;
        }
        *valueOut = (UINT8)(raw & 0xFFU);
        return AE_OK;
    }

    return AE_SUPPORT;
}

static ACPI_STATUS
__EcWriteRegister(
    _In_ const struct __AcpiEcRegister* reg,
    _In_ UINT8                          value)
{
    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_IO) {
        return AcpiOsWritePort((ACPI_IO_ADDRESS)reg->Address, value, 8);
    }

    if (reg->SpaceId == ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        return AcpiOsWriteMemory((ACPI_PHYSICAL_ADDRESS)reg->Address, value, 8);
    }

    return AE_SUPPORT;
}

// Waits until (status & mask) == expected. Checks immediately, then polls
// with short stalls before falling back to 1 ms sleeps until the timeout.
static ACPI_STATUS
__EcWaitStatus(
    _In_ const struct __AcpiEcDevice* ec,
    _In_ UINT8                        mask,
    _In_ UINT8                        expected)
{
    UINT64      deadline;
    UINT32      polls = 0;
    UINT8       statusByte = 0;
    ACPI_STATUS status;

    deadline = AcpiOsGetTimer() + (UINT64)ACPI_EC_TIMEOUT_MS * __ACPI_EC_TICKS_PER_MS;
    for (;;) {
        status = __EcReadRegister(&ec->Control, &statusByte);
        if (ACPI_FAILURE(status)) {
            return status;
        }
        if ((statusByte & mask) == expected) {
            return AE_OK;
        }
        if (AcpiOsGetTimer() >= deadline) {
            return AE_TIME;
        }
        if (polls < __ACPI_EC_FAST_POLLS) {
            AcpiOsStall(ACPI_EC_POLL_US);
            polls++;
        } else {
            AcpiOsSleep(1);
        }
    }
}

static ACPI_STATUS
__EcWaitIbfClear(
    _In_ const struct __AcpiEcDevice* ec)
{
    return __EcWaitStatus(ec, ACPI_EC_STATUS_IBF, 0);
}

static ACPI_STATUS
__EcWaitObfSet(
    _In_ const struct __AcpiEcDevice* ec)
{
    return __EcWaitStatus(ec, ACPI_EC_STATUS_OBF, ACPI_EC_STATUS_OBF);
}

/******************************************************************************
 * Serialized EC transactions.
 *****************************************************************************/

static ACPI_STATUS
__EcBeginTransaction(
    _InOut_ struct __AcpiEcDevice* ec,
    _Out_   UINT32*                globalLockHandleOut)
{
    ACPI_STATUS status;
    int         lockResult;

    *globalLockHandleOut = 0;

    lockResult = mtx_lock(&ec->Lock);
    if (lockResult != thrd_success) {
        ERROR("acpi: EC %s: taking transaction lock failed (%i)", ec->Path, lockResult);
        return AE_ERROR;
    }

    if (ec->State == __AcpiEcStopped) {
        lockResult = mtx_unlock(&ec->Lock);
        if (lockResult != thrd_success) {
            ERROR("acpi: EC %s: releasing transaction lock failed (%i)", ec->Path, lockResult);
        }
        return AE_NOT_EXIST;
    }

    if (ec->LockMode == __AcpiEcLockGlobalLock) {
        status = AcpiAcquireGlobalLock(ACPI_EC_GLOBAL_LOCK_TIMEOUT_MS, globalLockHandleOut);
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: EC %s: acquiring global lock failed: %s",
                    ec->Path, AcpiFormatException(status));
            lockResult = mtx_unlock(&ec->Lock);
            if (lockResult != thrd_success) {
                ERROR("acpi: EC %s: releasing transaction lock failed (%i)", ec->Path, lockResult);
            }
            return status;
        }
    }
    return AE_OK;
}

static void
__EcEndTransaction(
    _InOut_ struct __AcpiEcDevice* ec,
    _In_    UINT32                 globalLockHandle)
{
    ACPI_STATUS status;
    int         lockResult;

    if (ec->LockMode == __AcpiEcLockGlobalLock) {
        status = AcpiReleaseGlobalLock(globalLockHandle);
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: EC %s: releasing global lock failed: %s",
                    ec->Path, AcpiFormatException(status));
        }
    }

    lockResult = mtx_unlock(&ec->Lock);
    if (lockResult != thrd_success) {
        ERROR("acpi: EC %s: releasing transaction lock failed (%i)", ec->Path, lockResult);
    }
}

static ACPI_STATUS
__EcReadByte(
    _InOut_ struct __AcpiEcDevice* ec,
    _In_    UINT8                  address,
    _Out_   UINT8*                 valueOut)
{
    UINT32      globalLockHandle = 0;
    ACPI_STATUS status;

    status = __EcBeginTransaction(ec, &globalLockHandle);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    // RD_EC protocol: wait IBF clear, write command, wait IBF clear, write
    // address, wait OBF set, read data byte.
    status = __EcWaitIbfClear(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_READ);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWaitIbfClear(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWriteRegister(&ec->Data, address);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWaitObfSet(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcReadRegister(&ec->Data, valueOut);

done:
    __EcEndTransaction(ec, globalLockHandle);
    return status;
}

static ACPI_STATUS
__EcWriteByte(
    _InOut_ struct __AcpiEcDevice* ec,
    _In_    UINT8                  address,
    _In_    UINT8                  value)
{
    UINT32      globalLockHandle = 0;
    ACPI_STATUS status;

    status = __EcBeginTransaction(ec, &globalLockHandle);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    // WR_EC protocol: wait IBF clear, write command, wait IBF clear, write
    // address, wait IBF clear, write value, wait IBF clear.
    status = __EcWaitIbfClear(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_WRITE);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWaitIbfClear(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWriteRegister(&ec->Data, address);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWaitIbfClear(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWriteRegister(&ec->Data, value);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWaitIbfClear(ec);

done:
    __EcEndTransaction(ec, globalLockHandle);
    return status;
}

static ACPI_STATUS
__EcQuery(
    _InOut_ struct __AcpiEcDevice* ec,
    _Out_   UINT8*                 queryOut)
{
    UINT32      globalLockHandle = 0;
    UINT8       statusByte = 0;
    ACPI_STATUS status;

    *queryOut = 0;
    status = __EcBeginTransaction(ec, &globalLockHandle);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    status = __EcReadRegister(&ec->Control, &statusByte);
    if (ACPI_FAILURE(status)) {
        goto done;
    }

    if (!(statusByte & ACPI_EC_STATUS_SCI_EVT)) {
        goto done;
    }

    // QR_EC protocol: wait IBF clear, write command, wait OBF set, read code.
    status = __EcWaitIbfClear(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWriteRegister(&ec->Control, ACPI_EC_CMD_QUERY);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcWaitObfSet(ec);
    if (ACPI_FAILURE(status)) {
        goto done;
    }
    status = __EcReadRegister(&ec->Data, queryOut);

done:
    __EcEndTransaction(ec, globalLockHandle);
    return status;
}

/******************************************************************************
 * EmbeddedControl operation region handler.
 *****************************************************************************/

static ACPI_STATUS
__EcRegionHandler(
    UINT32                function,
    ACPI_PHYSICAL_ADDRESS address,
    UINT32                bitWidth,
    UINT64*               value,
    void*                 handlerContext,
    void*                 regionContext)
{
    struct __AcpiEcDevice* ec = handlerContext;
    UINT32                 bytes;
    UINT64                 result = 0;
    UINT8                  byte = 0;
    ACPI_STATUS            status;

    _CRT_UNUSED(regionContext);

    if (ec == NULL || value == NULL) {
        return AE_BAD_PARAMETER;
    }

    if (function != ACPI_READ && function != ACPI_WRITE) {
        return AE_BAD_PARAMETER;
    }

    if (bitWidth == 0 || (bitWidth % 8U) != 0 || bitWidth > 64U) {
        WARNING("acpi: EC %s: unsupported access width %u bits", ec->Path, bitWidth);
        return AE_BAD_PARAMETER;
    }

    bytes = bitWidth / 8U;
    if (address >= ACPI_EC_SPACE_SIZE || bytes > ACPI_EC_SPACE_SIZE - (UINT32)address) {
        WARNING("acpi: EC %s: access at 0x%llx (%u bytes) exceeds EC space",
                ec->Path, (unsigned long long)address, bytes);
        return AE_BAD_ADDRESS;
    }

    if (function == ACPI_READ) {
        for (UINT32 i = 0; i < bytes; i++) {
            status = __EcReadByte(ec, (UINT8)(address + i), &byte);
            if (ACPI_FAILURE(status)) {
                return status;
            }
            result |= ((UINT64)byte) << (i * 8U);
        }
        *value = result;
        return AE_OK;
    }

    for (UINT32 i = 0; i < bytes; i++) {
        byte = (UINT8)((*value >> (i * 8U)) & 0xFFU);
        status = __EcWriteByte(ec, (UINT8)(address + i), byte);
        if (ACPI_FAILURE(status)) {
            return status;
        }
    }
    return AE_OK;
}

/******************************************************************************
 * EC GPE handler and _Qxx query dispatch.
 *****************************************************************************/

// Runs on the AML thread. Drains queued EC query events and evaluates each
// _Qxx method, then finishes the GPE so it can fire again.
static void
__EcQueryWork(
    _In_ void* context)
{
    struct __AcpiEcDevice* ec = context;
    char                   methodName[5];
    UINT8                  queryCode;
    UINT32                 queries;
    ACPI_STATUS            status;

    if (ec == NULL || ec->State == __AcpiEcStopped) {
        return;
    }

    for (queries = 0; queries < ACPI_EC_MAX_QUERIES_PER_EVENT; queries++) {
        if (ec->State == __AcpiEcStopped) {
            return;
        }

        status = __EcQuery(ec, &queryCode);
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: EC %s: query command failed: %s", ec->Path, AcpiFormatException(status));
            break;
        }
        if (queryCode == 0) {
            break;
        }

        snprintf(methodName, sizeof(methodName), "_Q%02X", queryCode);
        status = AcpiEvaluateObject(ec->Handle, methodName, NULL, NULL);
        if (status == AE_NOT_FOUND) {
            TRACE("acpi: EC %s: no %s method for query 0x%02x", ec->Path, methodName, queryCode);
        } else if (ACPI_FAILURE(status)) {
            WARNING("acpi: EC %s: %s failed: %s", ec->Path, methodName, AcpiFormatException(status));
        }
    }

    if (ec->State == __AcpiEcStopped) {
        return;
    }

    status = AcpiFinishGpe(ec->GpeDevice, ec->GpeNumber);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: EC %s: finishing GPE 0x%x failed: %s",
                ec->Path, ec->GpeNumber, AcpiFormatException(status));
    }
}

// Runs on the SCI job. Never touches EC I/O ports (see sci.c port window rule).
static UINT32
__EcGpeHandler(
    _In_ ACPI_HANDLE gpeDevice,
    _In_ UINT32      gpeNumber,
    _In_ void*       context)
{
    struct __AcpiEcDevice* ec = context;
    ACPI_STATUS            status;

    _CRT_UNUSED(gpeDevice);
    _CRT_UNUSED(gpeNumber);

    if (ec == NULL || ec->State == __AcpiEcStopped) {
        return ACPI_INTERRUPT_HANDLED;
    }

    status = AcpiOsExecute(OSL_GPE_HANDLER, __EcQueryWork, ec);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: EC %s: queueing query work failed: %s",
                ec->Path, AcpiFormatException(status));
    }

    // Do not set ACPI_REENABLE_GPE. __EcQueryWork calls AcpiFinishGpe after
    // draining the event queue.
    return ACPI_INTERRUPT_HANDLED;
}

/******************************************************************************
 * Device table management and handler installation.
 *****************************************************************************/

static struct __AcpiEcDevice*
__EcFindByHandleOrPath(
    _In_ ACPI_HANDLE handle,
    _In_ const char* path)
{
    for (UINT32 i = 0; i < g_ecCount; i++) {
        if (g_ecDevices[i].State == __AcpiEcUnused) {
            continue;
        }
        if (g_ecDevices[i].Handle == handle || !strcmp(g_ecDevices[i].Path, path)) {
            return &g_ecDevices[i];
        }
    }
    return NULL;
}

static struct __AcpiEcDevice*
__EcAllocateSlot(
    _In_ ACPI_HANDLE handle,
    _In_ const char* path)
{
    struct __AcpiEcDevice* ec;
    int                    lockResult;

    if (g_ecCount >= __ACPI_EC_MAX_DEVICES) {
        WARNING("acpi: EC %s: maximum of %u EC devices reached", path, __ACPI_EC_MAX_DEVICES);
        return NULL;
    }

    ec = &g_ecDevices[g_ecCount];
    memset(ec, 0, sizeof(*ec));

    lockResult = mtx_init(&ec->Lock, mtx_plain);
    if (lockResult != thrd_success) {
        ERROR("acpi: EC %s: creating transaction lock failed (%i)", path, lockResult);
        return NULL;
    }

    ec->Handle = handle;
    strncpy(ec->Path, path, sizeof(ec->Path) - 1);
    ec->Path[sizeof(ec->Path) - 1] = '\0';
    g_ecCount++;
    return ec;
}

static ACPI_STATUS
__EcInstallHandler(
    _InOut_ struct __AcpiEcDevice* ec)
{
    ACPI_STATUS status;

    if (ec->HandlerState == __AcpiEcHandlerInstalled) {
        return AE_OK;
    }

    status = AcpiInstallAddressSpaceHandler(
        ec->Handle,
        ACPI_ADR_SPACE_EC,
        __EcRegionHandler,
        NULL,
        ec
    );
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: EC %s: installing EmbeddedControl handler failed: %s",
                ec->Path, AcpiFormatException(status));
        return status;
    }

    ec->HandlerState = __AcpiEcHandlerInstalled;
    return AE_OK;
}

static ACPI_STATUS
__EcGetCanonicalPath(
    _In_  ACPI_HANDLE handle,
    _Out_ char*       pathOut,
    _In_  size_t      pathSize)
{
    ACPI_BUFFER buffer = { pathSize, pathOut };
    ACPI_STATUS status;

    status = AcpiGetName(handle, ACPI_FULL_PATHNAME, &buffer);
    if (ACPI_FAILURE(status)) {
        return status;
    }
    pathOut[pathSize - 1] = '\0';
    return AE_OK;
}

/******************************************************************************
 * ECDT early initialization.
 *****************************************************************************/

void
AcpiEcInitializeEarly(void)
{
    OSFirmwareTableKey_t   key = { .Source = OSFIRMWARE_ACPI };
    OSFirmwareTable_t      tableInfo;
    ACPI_TABLE_ECDT*       ecdt = NULL;
    size_t                 readLength = 0;
    size_t                 idMaxLength;
    size_t                 idLength;
    char                   canonicalPath[ACPI_DEVICE_MAX_PATH];
    ACPI_HANDLE            handle;
    struct __AcpiEcDevice*  ec;
    struct __AcpiEcRegister controlReg;
    struct __AcpiEcRegister dataReg;
    oserr_t                 osStatus;
    ACPI_STATUS             acpiStatus;

    memcpy(key.Signature, ACPI_SIG_ECDT, sizeof(key.Signature));
    osStatus = FirmwareTableLocate(&key, &tableInfo);
    if (osStatus == OS_ENOENT) {
        return;
    }
    if (osStatus != OS_EOK) {
        WARNING("acpi: ECDT lookup failed: %u", osStatus);
        return;
    }

    if (tableInfo.Length < sizeof(ACPI_TABLE_ECDT) + 1) {
        WARNING("acpi: ECDT is too short (%u bytes)", tableInfo.Length);
        return;
    }

    ecdt = malloc(tableInfo.Length);
    if (ecdt == NULL) {
        ERROR("acpi: no memory to read ECDT (%u bytes)", tableInfo.Length);
        return;
    }

    osStatus = FirmwareTableRead(&key, ecdt, tableInfo.Length, &readLength);
    if (osStatus != OS_EOK || readLength < sizeof(ACPI_TABLE_ECDT) + 1) {
        WARNING("acpi: reading ECDT failed (%u, %zu bytes)", osStatus, readLength);
        free(ecdt);
        return;
    }

    idMaxLength = readLength - sizeof(ACPI_TABLE_ECDT);
    if (idMaxLength > ACPI_DEVICE_MAX_PATH) {
        idMaxLength = ACPI_DEVICE_MAX_PATH;
    }
    idLength = strnlen((const char*)ecdt->Id, idMaxLength);
    if (idLength == 0 || idLength == idMaxLength) {
        WARNING("acpi: ECDT has an invalid EC namespace path");
        free(ecdt);
        return;
    }

    if (ecdt->Control.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO &&
        ecdt->Control.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        WARNING("acpi: ECDT control register uses unsupported address space %u",
                ecdt->Control.SpaceId);
        free(ecdt);
        return;
    }
    if (ecdt->Data.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO &&
        ecdt->Data.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY) {
        WARNING("acpi: ECDT data register uses unsupported address space %u",
                ecdt->Data.SpaceId);
        free(ecdt);
        return;
    }

    controlReg.SpaceId = ecdt->Control.SpaceId;
    controlReg.Address = ecdt->Control.Address;
    dataReg.SpaceId = ecdt->Data.SpaceId;
    dataReg.Address = ecdt->Data.Address;
    if (!__EcIsValidRegister(&controlReg) || !__EcIsValidRegister(&dataReg)) {
        WARNING("acpi: ECDT register address is invalid (cmd=0x%llx data=0x%llx)",
                (unsigned long long)controlReg.Address, (unsigned long long)dataReg.Address);
        free(ecdt);
        return;
    }

    acpiStatus = AcpiGetHandle(NULL, (ACPI_STRING)ecdt->Id, &handle);
    if (ACPI_FAILURE(acpiStatus)) {
        WARNING("acpi: ECDT target %s not found in namespace: %s",
                (const char*)ecdt->Id, AcpiFormatException(acpiStatus));
        free(ecdt);
        return;
    }

    acpiStatus = __EcGetCanonicalPath(handle, canonicalPath, sizeof(canonicalPath));
    if (ACPI_FAILURE(acpiStatus)) {
        strncpy(canonicalPath, (const char*)ecdt->Id, sizeof(canonicalPath) - 1);
        canonicalPath[sizeof(canonicalPath) - 1] = '\0';
    }

    ec = __EcAllocateSlot(handle, canonicalPath);
    if (ec == NULL) {
        free(ecdt);
        return;
    }

    ec->State = __AcpiEcEarly;
    ec->Control = controlReg;
    ec->Data = dataReg;
    ec->Uid = ecdt->Uid;
    ec->GpeDevice = NULL;
    ec->GpeNumber = ecdt->Gpe;
    ec->GpeState = __AcpiEcGpeConfigured;

    acpiStatus = __EcInstallHandler(ec);
    if (ACPI_FAILURE(acpiStatus)) {
        ec->State = __AcpiEcStopped;
        free(ecdt);
        return;
    }

    DEBUG("acpi: EC %s from ECDT (cmd=0x%llx data=0x%llx gpe=0x%x uid=%u)",
          ec->Path, (unsigned long long)ec->Control.Address,
          (unsigned long long)ec->Data.Address, ec->GpeNumber, ec->Uid);
    free(ecdt);
}

/******************************************************************************
 * PNP0C09 namespace binding.
 *****************************************************************************/

static ACPI_STATUS
__EcCollectCrsResource(
    _In_ ACPI_RESOURCE* resource,
    _In_ void*          context)
{
    struct __AcpiEcCrsCollector* collector = context;
    struct __AcpiEcRegister*     reg;

    if (collector->Count >= 2) {
        return AE_OK;
    }
    reg = &collector->Registers[collector->Count];

    switch (resource->Type) {
        case ACPI_RESOURCE_TYPE_IO:
            if (resource->Data.Io.AddressLength == 0) {
                return AE_OK;
            }
            reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_IO;
            reg->Address = resource->Data.Io.Minimum;
            collector->Count++;
            break;
        case ACPI_RESOURCE_TYPE_FIXED_IO:
            if (resource->Data.FixedIo.AddressLength == 0) {
                return AE_OK;
            }
            reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_IO;
            reg->Address = resource->Data.FixedIo.Address;
            collector->Count++;
            break;
        case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
            if (resource->Data.FixedMemory32.AddressLength == 0) {
                return AE_OK;
            }
            reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
            reg->Address = resource->Data.FixedMemory32.Address;
            collector->Count++;
            break;
        case ACPI_RESOURCE_TYPE_MEMORY32:
            if (resource->Data.Memory32.AddressLength == 0) {
                return AE_OK;
            }
            reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
            reg->Address = resource->Data.Memory32.Minimum;
            collector->Count++;
            break;
        case ACPI_RESOURCE_TYPE_ADDRESS16:
            if (resource->Data.Address16.Address.AddressLength == 0) {
                return AE_OK;
            }
            if (resource->Data.Address16.ResourceType == ACPI_IO_RANGE) {
                reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_IO;
            } else if (resource->Data.Address16.ResourceType == ACPI_MEMORY_RANGE) {
                reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
            } else {
                return AE_OK;
            }
            reg->Address = resource->Data.Address16.Address.Minimum;
            collector->Count++;
            break;
        case ACPI_RESOURCE_TYPE_ADDRESS32:
            if (resource->Data.Address32.Address.AddressLength == 0) {
                return AE_OK;
            }
            if (resource->Data.Address32.ResourceType == ACPI_IO_RANGE) {
                reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_IO;
            } else if (resource->Data.Address32.ResourceType == ACPI_MEMORY_RANGE) {
                reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
            } else {
                return AE_OK;
            }
            reg->Address = resource->Data.Address32.Address.Minimum;
            collector->Count++;
            break;
        case ACPI_RESOURCE_TYPE_ADDRESS64:
            if (resource->Data.Address64.Address.AddressLength == 0) {
                return AE_OK;
            }
            if (resource->Data.Address64.ResourceType == ACPI_IO_RANGE) {
                reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_IO;
            } else if (resource->Data.Address64.ResourceType == ACPI_MEMORY_RANGE) {
                reg->SpaceId = ACPI_ADR_SPACE_SYSTEM_MEMORY;
            } else {
                return AE_OK;
            }
            reg->Address = resource->Data.Address64.Address.Minimum;
            collector->Count++;
            break;
        default:
            break;
    }
    return AE_OK;
}

static ACPI_STATUS
__EcEvaluateInteger(
    _In_  ACPI_HANDLE handle,
    _In_  const char* name,
    _Out_ UINT64*     valueOut)
{
    ACPI_BUFFER  buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT* object;
    ACPI_STATUS  status;

    status = AcpiEvaluateObject(handle, (ACPI_STRING)name, NULL, &buffer);
    if (ACPI_FAILURE(status)) {
        return status;
    }
    object = buffer.Pointer;
    if (object == NULL || object->Type != ACPI_TYPE_INTEGER) {
        if (object != NULL) {
            AcpiOsFree(object);
        }
        return AE_TYPE;
    }
    *valueOut = object->Integer.Value;
    AcpiOsFree(object);
    return AE_OK;
}

static ACPI_STATUS
__EcReadGpeObject(
    _In_  ACPI_HANDLE  handle,
    _Out_ ACPI_HANDLE* gpeDeviceOut,
    _Out_ UINT32*      gpeNumberOut)
{
    ACPI_BUFFER  buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT* object;
    ACPI_STATUS  status;

    status = AcpiEvaluateObject(handle, "_GPE", NULL, &buffer);
    if (ACPI_FAILURE(status)) {
        return status;
    }
    object = buffer.Pointer;
    if (object == NULL) {
        return AE_NULL_OBJECT;
    }

    if (object->Type == ACPI_TYPE_INTEGER) {
        *gpeDeviceOut = NULL;
        *gpeNumberOut = (UINT32)object->Integer.Value;
        AcpiOsFree(object);
        return AE_OK;
    }

    if (object->Type == ACPI_TYPE_PACKAGE && object->Package.Count == 2 &&
        object->Package.Elements[0].Type == ACPI_TYPE_LOCAL_REFERENCE &&
        object->Package.Elements[1].Type == ACPI_TYPE_INTEGER) {
        *gpeDeviceOut = object->Package.Elements[0].Reference.Handle;
        *gpeNumberOut = (UINT32)object->Package.Elements[1].Integer.Value;
        AcpiOsFree(object);
        return AE_OK;
    }

    AcpiOsFree(object);
    return AE_TYPE;
}

static ACPI_STATUS
__EcBindCallback(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      returnValue)
{
    char                        path[ACPI_DEVICE_MAX_PATH];
    struct __AcpiEcCrsCollector crs = { 0 };
    UINT64                      sta = __ACPI_EC_STA_MISSING;
    UINT64                      glk = 0;
    UINT64                      uid = 0;
    ACPI_HANDLE                 gpeDevice = NULL;
    UINT32                      gpeNumber = 0;
    int                         hasGpe = 0;
    struct __AcpiEcDevice*      ec;
    ACPI_STATUS                 status;

    _CRT_UNUSED(level);
    _CRT_UNUSED(context);
    _CRT_UNUSED(returnValue);

    status = __EcGetCanonicalPath(handle, path, sizeof(path));
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: EC device path lookup failed: %s", AcpiFormatException(status));
        return AE_OK;
    }

    status = __EcEvaluateInteger(handle, METHOD_NAME__STA, &sta);
    if (ACPI_SUCCESS(status) &&
        (!(sta & ACPI_STA_DEVICE_PRESENT) || !(sta & ACPI_STA_DEVICE_ENABLED))) {
        return AE_OK;
    }

    // In PNP0C09 _CRS, Data is first and Control (command/status) is second.
    status = AcpiWalkResources(handle, METHOD_NAME__CRS, __EcCollectCrsResource, &crs);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
        WARNING("acpi: EC %s: reading _CRS failed: %s", path, AcpiFormatException(status));
    }

    status = __EcReadGpeObject(handle, &gpeDevice, &gpeNumber);
    if (ACPI_SUCCESS(status)) {
        hasGpe = 1;
    } else if (status != AE_NOT_FOUND) {
        WARNING("acpi: EC %s: reading _GPE failed: %s", path, AcpiFormatException(status));
    }

    status = __EcEvaluateInteger(handle, "_GLK", &glk);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) {
        WARNING("acpi: EC %s: reading _GLK failed: %s", path, AcpiFormatException(status));
    }

    (void)__EcEvaluateInteger(handle, METHOD_NAME__UID, &uid);

    ec = __EcFindByHandleOrPath(handle, path);
    if (ec != NULL) {
        ec->Handle = handle;
        ec->LockMode = glk != 0 ? __AcpiEcLockGlobalLock : __AcpiEcLockNone;
        if (hasGpe) {
            ec->GpeDevice = gpeDevice;
            ec->GpeNumber = gpeNumber;
            if (ec->GpeState == __AcpiEcGpeNone) {
                ec->GpeState = __AcpiEcGpeConfigured;
            }
        }
        if (crs.Count >= 2 &&
            (crs.Registers[0].Address != ec->Data.Address ||
             crs.Registers[1].Address != ec->Control.Address ||
             crs.Registers[0].SpaceId != ec->Data.SpaceId ||
             crs.Registers[1].SpaceId != ec->Control.SpaceId)) {
            WARNING("acpi: EC %s: _CRS registers (data=0x%llx cmd=0x%llx) differ from ECDT (data=0x%llx cmd=0x%llx)",
                    path,
                    (unsigned long long)crs.Registers[0].Address,
                    (unsigned long long)crs.Registers[1].Address,
                    (unsigned long long)ec->Data.Address,
                    (unsigned long long)ec->Control.Address);
        }
        ec->State = __AcpiEcBound;
        DEBUG("acpi: EC %s bound (ECDT matched, cmd=0x%llx data=0x%llx gpe=0x%x glk=%u)",
              ec->Path, (unsigned long long)ec->Control.Address,
              (unsigned long long)ec->Data.Address, ec->GpeNumber, glk != 0 ? 1U : 0U);
        return AE_OK;
    }

    if (crs.Count < 2 ||
        !__EcIsValidRegister(&crs.Registers[0]) ||
        !__EcIsValidRegister(&crs.Registers[1])) {
        WARNING("acpi: EC %s: _CRS does not provide valid Data and Control registers", path);
        return AE_OK;
    }

    ec = __EcAllocateSlot(handle, path);
    if (ec == NULL) {
        return AE_OK;
    }

    ec->Data = crs.Registers[0];
    ec->Control = crs.Registers[1];
    ec->Uid = (UINT32)uid;
    ec->LockMode = glk != 0 ? __AcpiEcLockGlobalLock : __AcpiEcLockNone;
    if (hasGpe) {
        ec->GpeDevice = gpeDevice;
        ec->GpeNumber = gpeNumber;
        ec->GpeState = __AcpiEcGpeConfigured;
    }

    status = __EcInstallHandler(ec);
    if (ACPI_FAILURE(status)) {
        ec->State = __AcpiEcStopped;
        return AE_OK;
    }

    ec->State = __AcpiEcBound;
    DEBUG("acpi: EC %s bound (cmd=0x%llx data=0x%llx gpe=0x%x glk=%u)",
          ec->Path, (unsigned long long)ec->Control.Address,
          (unsigned long long)ec->Data.Address, ec->GpeNumber, glk != 0 ? 1U : 0U);
    return AE_OK;
}

void
AcpiEcBindDevices(void)
{
    ACPI_STATUS status;

    status = AcpiGetDevices("PNP0C09", __EcBindCallback, NULL, NULL);
    if (ACPI_FAILURE(status)) {
        WARNING("acpi: walking namespace for PNP0C09 EC devices failed: %s",
                AcpiFormatException(status));
    }
}

/******************************************************************************
 * GPE enablement and S5 stop.
 *****************************************************************************/

void
AcpiEcEnableGpes(void)
{
    struct __AcpiEcDevice* ec;
    UINT8                  statusByte = 0;
    ACPI_STATUS            status;

    for (UINT32 i = 0; i < g_ecCount; i++) {
        ec = &g_ecDevices[i];
        if (ec->State != __AcpiEcEarly && ec->State != __AcpiEcBound) {
            continue;
        }
        if (ec->GpeState != __AcpiEcGpeConfigured) {
            continue;
        }

        status = AcpiInstallGpeHandler(
            ec->GpeDevice,
            ec->GpeNumber,
            ACPI_GPE_LEVEL_TRIGGERED,
            __EcGpeHandler,
            ec
        );
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: EC %s: installing GPE 0x%x handler failed: %s",
                    ec->Path, ec->GpeNumber, AcpiFormatException(status));
            continue;
        }

        status = AcpiEnableGpe(ec->GpeDevice, ec->GpeNumber);
        if (ACPI_FAILURE(status)) {
            WARNING("acpi: EC %s: enabling GPE 0x%x failed: %s",
                    ec->Path, ec->GpeNumber, AcpiFormatException(status));
            continue;
        }

        ec->GpeState = __AcpiEcGpeEnabled;

        // Drain pending query events only when the status port responds with a
        // real value. On QEMU without EC hardware, port 0x66 reads 0xFF and
        // attempting QR_EC would stall for the full timeout.
        status = __EcReadRegister(&ec->Control, &statusByte);
        if (ACPI_SUCCESS(status) && statusByte != 0xFFU &&
            (statusByte & ACPI_EC_STATUS_SCI_EVT)) {
            status = AcpiOsExecute(OSL_GPE_HANDLER, __EcQueryWork, ec);
            if (ACPI_FAILURE(status)) {
                WARNING("acpi: EC %s: queueing initial query drain failed: %s",
                        ec->Path, AcpiFormatException(status));
            }
        }
    }
}

void
AcpiEcStop(void)
{
    struct __AcpiEcDevice* ec;
    int                    lockResult;

    for (UINT32 i = 0; i < g_ecCount; i++) {
        ec = &g_ecDevices[i];
        if (ec->State == __AcpiEcUnused) {
            continue;
        }
        lockResult = mtx_lock(&ec->Lock);
        if (lockResult != thrd_success) {
            ERROR("acpi: EC %s: taking lock during stop failed (%i)", ec->Path, lockResult);
        }
        ec->State = __AcpiEcStopped;
        if (lockResult == thrd_success) {
            lockResult = mtx_unlock(&ec->Lock);
            if (lockResult != thrd_success) {
                ERROR("acpi: EC %s: releasing lock during stop failed (%i)", ec->Path, lockResult);
            }
        }
    }
}
