/**
 * Copyright, Philip Meulengracht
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
 * Fixed interrupt sources of a platform device, the interrupts that its
 * firmware node lists. The driver queries a source, then reserves, enables,
 * disables and releases it. A reserved source keeps the device's
 * dependencies acquired until the kernel attachment is closed. When the
 * driver's process ends, PlatformInterruptsRelease releases the sources it
 * left reserved.
 *
 * The leases themselves are kept by the code that the ACPI device bus shares
 * (core/interrupt-leases.c). This file finds the line of a source, makes the
 * prepare checks of the platform bus, and names the device in the log.
 */

#include <os/types/interrupt_controller.h>
#include <ddk/types/interrupt-source.h>
#include <ddk/interrupts/bus.h>
#include <ddk/utils.h>
#include <firmware/bindings/interrupt.h>
#include <string.h>

#include <bus/platform/records.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/prepare.h>
#include <core/interrupt-leases.h>

// Gives the line flags of a platform interrupt. Every such line is fixed and
// can be shared. A level-high line also gets the trigger mode flag, and a
// rising-edge line does not. Type is one of enum FdtGicTrigger, and the
// firmware decoder lets only these two through.
static unsigned int
__PlatformInterruptLineFlags(
    _In_ const struct PlatformInterrupt* source)
{
    unsigned int flags = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED |
        INTERRUPT_ACPICONFORM_SHAREABLE;

    if (source->Type == FdtGicTriggerLevelHigh) {
        flags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }
    return flags;
}

static oserr_t
__PlatformInterruptIdentity(
    _In_  const struct PlatformInterrupt* source,
    _Out_ uuid_t*                         controller)
{
    InterruptLineSourceIdentity_t identity = {
        .Version = 1,
        .FirmwareController = source->Controller,
        .Line = source->Number
    };
    unsigned int acpiConform;

    // The kernel must resolve the device-tree phandle to the active interrupt
    // controller and check that the line is within its registered range.
    // A Device Tree identity carries no flags, so the returned flags are not used.
    return DeviceInterruptLineSourceResolve(&identity, controller, &acpiConform);
}

oserr_t
PlatformInterruptQuery(
    _In_    struct PlatformEntry* entry,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceInterruptSourceQuery* query = buffer;
    struct DeviceInterruptSourceQuery  result = { 0 };
    const struct PlatformInterrupt*    source;
    oserr_t                            status;

    if (query == NULL || length != sizeof(*query)) {
        WARNING("PlatformInterruptQuery: device %u has invalid query buffer %p or length %zu",
                entry->DeviceId, buffer, length);
        return OS_EINVALPARAMS;
    }

    if (query->Kind || query->ControllerID) {
        WARNING("PlatformInterruptQuery: device %u source %u has kind %u or controller %u set",
                entry->DeviceId, query->Index, query->Kind, query->ControllerID);
        return OS_EINVALPARAMS;
    }

    if (query->Line.Line || query->Line.Pin || query->Line.AcpiConform) {
        WARNING("PlatformInterruptQuery: device %u source %u has line %d, pin %d or flags %u set",
                entry->DeviceId, query->Index, query->Line.Line,
                query->Line.Pin, query->Line.AcpiConform);
        return OS_EINVALPARAMS;
    }

    if (!DmConsumerIsPrepared(&entry->Consumer)) {
        WARNING("PlatformInterruptQuery: device %u is not ready for source %u",
                entry->DeviceId, query->Index);
        return OS_EBUSY;
    }

    if (query->Index >= entry->Firmware.InterruptCount) {
        WARNING("PlatformInterruptQuery: device %u source %u exceeds interrupt count %u",
                entry->DeviceId, query->Index, entry->Firmware.InterruptCount);
        return OS_ENOTSUPPORTED;
    }

    // Query the selected source without enabling or reserving it. Write the
    // result only after all checks succeed, so a failed query leaves the
    // request intact.
    result.Index = query->Index;
    result.Kind = InterruptSourceFixedLine;

    source = &entry->Firmware.Interrupts[query->Index];

    status = __PlatformInterruptIdentity(source, &result.ControllerID);
    if (status != OS_EOK) {
        ERROR("PlatformInterruptQuery: device %u source %u controller %u line %u identity failed (%u)",
              entry->DeviceId, query->Index, source->Controller, source->Number, status);
        return status;
    }

    result.Line.Line = (int)source->Number;
    result.Line.Pin = INTERRUPT_NONE;
    result.Line.AcpiConform = __PlatformInterruptLineFlags(source);

    *query = result;
    TRACE("PlatformInterruptQuery: device %u source %u controller %u line %d",
          entry->DeviceId, result.Index, result.ControllerID, result.Line.Line);
    return OS_EOK;
}

// Gives the leases of a device to the shared lease code
// (core/interrupt-leases.h).
static struct DmInterruptLines
__PlatformInterruptLines(
    _In_ struct PlatformEntry* entry)
{
    struct DmInterruptLines lines = {
        .Leases = entry->Interrupts,
        .Count = entry->Firmware.InterruptCount,
        .DeviceId = entry->DeviceId,
        .Bus = "platform",
        .Name = entry->Consumer.Name
    };
    return lines;
}

// Checks the source index, that the device is prepared by principal, and
// then the leases (DmInterruptLeaseCheck): the lease is free or held by the
// same allocation, and the allocation uses no other source. The prepare
// checks come first, so a driver that has not prepared the device is refused
// whatever the leases hold. Changes nothing.
static oserr_t
__PlatformCheckReservation(
    _In_ struct PlatformEntry*                      entry,
    _In_ const struct DmInterruptLines*             lines,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request)
{
    oserr_t status;

    if (request->Index >= entry->Firmware.InterruptCount) {
        WARNING("__PlatformCheckReservation: device %u source %u exceeds interrupt count %u",
                entry->DeviceId, request->Index, entry->Firmware.InterruptCount);
        return OS_EINVALPARAMS;
    }

    if (!DmConsumerIsPrepared(&entry->Consumer)) {
        WARNING("__PlatformCheckReservation: device %u is not ready for source %u",
                entry->DeviceId, request->Index);
        return OS_EBUSY;
    }

    // The device is known to be prepared here, so the answer is OS_EOK or
    // OS_EPERMISSIONS.
    status = DmConsumerRequirePreparedBy(&entry->Consumer, principal, "interrupt reservation");
    if (status != OS_EOK) {
        ERROR("__PlatformCheckReservation: device %u source %u preparation for principal %u failed (%u)",
              entry->DeviceId, request->Index, principal, status);
        return status;
    }
    return DmInterruptLeaseCheck(lines, principal, request);
}

// Steps:
// 1. Check the request (__PlatformCheckReservation).
// 2. Find the interrupt controller, line and flags of the source.
// 3. Attach the line in the kernel and record the lease
//    (DmInterruptLeaseAttach, which cleans up when the attach fails).
// The checks run before the attach so a refused request changes nothing.
// Step 2 sits between the two shared calls because only this bus knows how
// to name its line, and the kernel is asked only for an allowed request.
static oserr_t
__PlatformInterruptReserve(
    _InOut_ struct PlatformEntry*                      entry,
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request)
{
    const struct PlatformInterrupt* source;
    struct DmInterruptLine          line = { 0 };
    oserr_t                         status;

    TRACE("__PlatformInterruptReserve(device=%u, allocation=%u, source=%u)",
          entry->DeviceId, request->Allocation, request->Index);
    status = __PlatformCheckReservation(entry, lines, principal, request);
    if (status != OS_EOK) {
        return status;
    }

    source = &entry->Firmware.Interrupts[request->Index];
    status = __PlatformInterruptIdentity(source, &line.ControllerId);
    if (status != OS_EOK) {
        ERROR("__PlatformInterruptReserve: device %u source %u controller %u line %u identity failed (%u)",
              entry->DeviceId, request->Index, source->Controller, source->Number, status);
        return status;
    }
    line.Line = source->Number;
    line.Flags = __PlatformInterruptLineFlags(source);
    return DmInterruptLeaseAttach(lines, principal, request, &line);
}

// Steps:
// 1. Check the request (DmInterruptRequestCheck).
// 2. Reserve requests go to __PlatformInterruptReserve.
// 3. Enable, disable and release go to DmInterruptLeaseControl, which finds
//    the lease by allocation and checks its principal before any change.
oserr_t
PlatformInterruptControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    void*                 buffer,
    _In_    size_t                length)
{
    const struct DeviceInterruptSourceRequest* request = buffer;
    struct DmInterruptLines                    lines = __PlatformInterruptLines(entry);
    oserr_t                                    status;

    status = DmInterruptRequestCheck(&lines, principal, buffer, length);
    if (status != OS_EOK) {
        return status;
    }

    if (request->Operation == DeviceInterruptSourceReserve) {
        return __PlatformInterruptReserve(entry, &lines, principal, request);
    }
    return DmInterruptLeaseControl(&lines, principal, request);
}

void
PlatformInterruptsRelease(
    _InOut_ struct PlatformEntry* entry)
{
    struct DmInterruptLines             lines = __PlatformInterruptLines(entry);
    struct DeviceInterruptSourceRequest request;
    oserr_t                             status;

    for (uint32_t i = 0; i < lines.Count; i++) {
        if (!DmInterruptLeaseInUse(&lines.Leases[i])) {
            continue;
        }

        // A release names the allocation and always uses index 0. The lease
        // is found by its allocation and checked against its own process.
        request.Operation = DeviceInterruptSourceRelease;
        request.Allocation = lines.Leases[i].Allocation;
        request.Index = 0;
        status = DmInterruptLeaseControl(&lines, lines.Leases[i].Principal, &request);
        if (status != OS_EOK) {
            ERROR("PlatformInterruptsRelease: node %u source %u allocation %u of process %u stays leased (%u)",
                  entry->Firmware.FirmwareNode, i, request.Allocation, lines.Leases[i].Principal, status);
        }
    }
}

int
PlatformInterruptsInUse(
    _In_      const struct PlatformEntry* entry,
    _Out_Opt_ uint32_t*                   index)
{
    return DmInterruptLeasesInUse(entry->Interrupts, entry->Firmware.InterruptCount, index);
}
