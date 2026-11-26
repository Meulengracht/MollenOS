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
 * Supply requests from the driver of a platform device.
 *
 * A driver names a supply by its property name without "-supply". The name
 * is resolved to an entry of the device's dependency plan, and only entries
 * that come from the device's own node count. Supplies of parent buses or
 * linked nodes are not the driver's to control.
 *
 * DmHandleIoctl has already checked that the caller is the device's driver.
 */

#include <ddk/devices/supply.h>
#include <ddk/utils.h>
#include <string.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/plan.h>
#include <bus/platform/requests/prepare.h>
#include <bus/platform/requests/supply.h>

// Length of the "-supply" suffix of a supply property name.
#define PLATFORM_SUPPLY_SUFFIX_LENGTH 7

static oserr_t
__SupplyRequestName(
    _In_  const struct DeviceSupplyRequest* request,
    _Out_ size_t*                           length)
{
    const char* end = memchr(&request->Name[0], 0, DEVICE_SUPPLY_NAME_MAX);

    // The name must be terminated inside the field, and every byte after the
    // terminator must be zero, so no stale data rides along in the request.
    if (end == NULL || end == &request->Name[0]) {
        return OS_EINVALPARAMS;
    }

    *length = (size_t)(end - &request->Name[0]);
    for (size_t i = *length; i < DEVICE_SUPPLY_NAME_MAX; i++) {
        if (request->Name[i] != 0) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// The supply name a request gives, without the "-supply" suffix.
struct __SupplyName {
    const char* Name;
    size_t      Length;
};

static int
__SupplyEntryMatches(
    _In_ const struct FdtPlatformDependency* dependency,
    _In_ void*                               context)
{
    const struct __SupplyName* supply = context;
    const char*                property = dependency->Property;

    if (dependency->Kind != FdtPlatformSupply || property == NULL) {
        return 0;
    }

    // "vmmc" matches "vmmc-supply" and nothing else.
    return strlen(property) == supply->Length + PLATFORM_SUPPLY_SUFFIX_LENGTH &&
           !strncmp(property, supply->Name, supply->Length) && !strcmp(property + supply->Length, "-supply");
}

static oserr_t
__SupplyEntryFind(
    _In_  struct PlatformEntry* entry,
    _In_  const char*           name,
    _In_  size_t                length,
    _Out_ uint32_t*             index)
{
    struct __SupplyName supply = { .Name = name, .Length = length };

    return PlatformPlanFindOwn(entry, __SupplyEntryMatches, &supply, index);
}

void
PlatformSupplyChoicesFor(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal)
{
    if (entry->SupplyPrincipal != principal) {
        entry->SupplyPrincipal = principal;
        entry->SupplyManaged = 0;
    }
}

void
PlatformSupplyChoicesClear(
    _InOut_ struct PlatformEntry* entry)
{
    entry->SupplyManaged = 0;
    entry->SupplyPrincipal = UUID_INVALID;
}

static oserr_t
__SupplyRecordManaged(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    uint32_t              index)
{
    // The choice must be known before DevicePrepare decides what to switch.
    // A partial preparation also counts, since it already holds supplies.
    if (entry->Preparation != NULL) {
        WARNING("__SupplyRecordManaged: node %u is already prepared (%u)", entry->Firmware.FirmwareNode, OS_EBUSY);
        return OS_EBUSY;
    }

    PlatformSupplyChoicesFor(entry, principal);
    entry->SupplyManaged |= 1U << index;
    return OS_EOK;
}

// Checks the buffer, the supply name and the value of each operation.
// Stores the name length in nameLength. Changes nothing.
static oserr_t
__SupplyCheckRequest(
    _In_  struct PlatformEntry* entry,
    _In_  void*                 buffer,
    _In_  size_t                length,
    _Out_ size_t*               nameLength)
{
    struct DeviceSupplyRequest* request = buffer;
    int                         valueValid;
    oserr_t                     status;

    if (buffer == NULL || length != sizeof(struct DeviceSupplyRequest)) {
        ERROR("__SupplyCheckRequest: node %u has invalid buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    status = __SupplyRequestName(request, nameLength);
    if (status != OS_EOK) {
        ERROR("__SupplyCheckRequest: node %u request has an invalid supply name (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // Check each operation's argument before anything is looked up.
    switch (request->Operation) {
        case DeviceSupplyOperationManage:
        case DeviceSupplyOperationGetVoltage:
            valueValid = request->Value == 0;
            break;
        case DeviceSupplyOperationSetState:
            valueValid = request->Value <= 1;
            break;
        case DeviceSupplyOperationSetVoltage:
            valueValid = request->Value != 0;
            break;
        default:
            valueValid = 0;
            break;
    }
    if (!valueValid) {
        ERROR("__SupplyCheckRequest: node %u supply %s has invalid operation %u value %u (%u)",
              entry->Firmware.FirmwareNode, request->Name, request->Operation, request->Value, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Runs a checked supply operation on plan entry index. A voltage read
// stores the result in request->Value.
static oserr_t
__SupplyRunOperation(
    _InOut_ struct PlatformEntry*       entry,
    _In_    uuid_t                      principal,
    _InOut_ struct DeviceSupplyRequest* request,
    _In_    uint32_t                    index)
{
    uint32_t microvolts;
    oserr_t  status;

    switch (request->Operation) {
        case DeviceSupplyOperationManage:
            status = __SupplyRecordManaged(entry, principal, index);
            if (status != OS_EOK) {
                WARNING("__SupplyRunOperation: node %u supply %s could not be marked as managed (%u)",
                        entry->Firmware.FirmwareNode, request->Name, status);
                return status;
            }
            return OS_EOK;

        case DeviceSupplyOperationSetState:
            status = PlatformPreparedSupplySwitch(entry, principal, index, (int)request->Value);
            if (status != OS_EOK) {
                WARNING("__SupplyRunOperation: node %u supply %s could not be switched %s (%u)",
                        entry->Firmware.FirmwareNode, request->Name, request->Value ? "on" : "off", status);
                return status;
            }
            return OS_EOK;

        case DeviceSupplyOperationGetVoltage:
            status = PlatformPreparedSupplyVoltage(entry, principal, index, &microvolts);
            if (status != OS_EOK) {
                WARNING("__SupplyRunOperation: node %u supply %s voltage could not be read (%u)",
                        entry->Firmware.FirmwareNode, request->Name, status);
                return status;
            }
            request->Value = microvolts;
            return OS_EOK;

        case DeviceSupplyOperationSetVoltage:
            status = PlatformPreparedSupplySetVoltage(entry, principal, index, request->Value, request->Value);
            if (status != OS_EOK) {
                WARNING("__SupplyRunOperation: node %u supply %s could not be set to %u uV (%u)",
                        entry->Firmware.FirmwareNode, request->Name, request->Value, status);
                return status;
            }
            return OS_EOK;

        default:
            // The argument check above rejects every other operation.
            ERROR("__SupplyRunOperation: node %u supply %s has unknown operation %u",
                  entry->Firmware.FirmwareNode, request->Name, request->Operation);
            return OS_EINVALPARAMS;
    }
}

// Steps:
// 1. Check the request (__SupplyCheckRequest).
// 2. Check that this driver prepared the device, except for the opt-out.
// 3. Find the supply in the plan.
// 4. Run the operation (__SupplyRunOperation).
// Nothing is looked up or changed before the request is checked.
oserr_t
PlatformSupplyControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceSupplyRequest* request = buffer;
    size_t                      nameLength;
    uint32_t                    index;
    oserr_t                     status;

    status = __SupplyCheckRequest(entry, buffer, length, &nameLength);
    if (status != OS_EOK) {
        return status;
    }

    // Everything except the opt-out needs a device prepared by this driver.
    if (request->Operation != DeviceSupplyOperationManage) {
        status = PlatformRequirePreparedBy(entry, principal, "supply request");
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __SupplyEntryFind(entry, request->Name, nameLength, &index);
    if (status != OS_EOK) {
        WARNING("PlatformSupplyControl: node %u has no usable supply %s (%u)",
                entry->Firmware.FirmwareNode, request->Name, status);
        return status;
    }

    return __SupplyRunOperation(entry, principal, request, index);
}
