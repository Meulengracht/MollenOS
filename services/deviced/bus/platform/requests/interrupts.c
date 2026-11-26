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
 * dependencies acquired until the kernel attachment is closed.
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

    // The kernel must resolve the device-tree phandle to the active interrupt
    // controller and check that the line is within its registered range.
    return DeviceInterruptLineSourceResolve(&identity, controller);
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

    if (!PlatformIsPrepared(entry)) {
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

// OS_EBUSY tells the caller that the lease is unchanged and that it may simply
// retry. Once DeviceInterruptBusAttach has run with a lease in place, the lease
// may have changed and the caller must release it. So a busy answer from that
// point on is reported as OS_EUNKNOWN, which makes the caller clean up.
static oserr_t
__PlatformAttachedError(
    _In_ oserr_t status)
{
    if (status == OS_EBUSY) {
        return OS_EUNKNOWN;
    }
    return status;
}

// Returns a lease to PlatformInterruptLeaseFree.
static void
__PlatformLeaseClear(
    _Out_ struct PlatformInterruptLease* lease)
{
    lease->Principal = UUID_INVALID;
    lease->Allocation = UUID_INVALID;
    lease->State = PlatformInterruptLeaseFree;
}

static oserr_t
__PlatformInterruptReserve(
    _InOut_ struct PlatformEntry*                      entry,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request)
{
    InterruptBusVector_t           vector = { 0 };
    struct PlatformInterruptLease* lease;
    InterruptBusAttachRequest_t    attach = {
        .Allocation = request->Allocation,
        .Principal = principal,
        .Device = entry->DeviceId,
        .Count = 1,
        .Vectors = &vector
    };

    oserr_t  status;
    oserr_t  cleanup;

    TRACE("__PlatformInterruptReserve(device=%u, allocation=%u, source=%u)",
          entry->DeviceId, request->Allocation, request->Index);
    if (request->Index >= entry->Firmware.InterruptCount) {
        WARNING("__PlatformInterruptReserve: device %u source %u exceeds interrupt count %u",
                entry->DeviceId, request->Index, entry->Firmware.InterruptCount);
        return OS_EINVALPARAMS;
    }

    if (!PlatformIsPrepared(entry)) {
        WARNING("__PlatformInterruptReserve: device %u is not ready for source %u",
                entry->DeviceId, request->Index);
        return OS_EBUSY;
    }

    status = PlatformDeviceSetStage(entry, principal, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("__PlatformInterruptReserve: device %u source %u preparation for principal %u failed (%u)",
              entry->DeviceId, request->Index, principal, status);
        return status;
    }

    lease = &entry->Interrupts[request->Index];
    if (PlatformInterruptLeaseInUse(lease) &&
        (lease->Allocation != request->Allocation || lease->Principal != principal)) {
        WARNING("__PlatformInterruptReserve: device %u source %u allocation %u principal %u conflicts with allocation %u principal %u",
                entry->DeviceId, request->Index, request->Allocation, principal,
                lease->Allocation, lease->Principal);
        return OS_EBUSY;
    }

    for (uint32_t i = 0; i < entry->Firmware.InterruptCount; i++) {
        if (i != request->Index && entry->Interrupts[i].Allocation == request->Allocation) {
            WARNING("__PlatformInterruptReserve: device %u source %u allocation %u already uses source %u",
                    entry->DeviceId, request->Index, request->Allocation, i);
            return OS_EINVALPARAMS;
        }
    }

    status = __PlatformInterruptIdentity(
        &entry->Firmware.Interrupts[request->Index],
        &attach.ControllerID
    );
    if (status != OS_EOK) {
        ERROR("__PlatformInterruptReserve: device %u source %u controller %u line %u identity failed (%u)",
              entry->DeviceId, request->Index,
              entry->Firmware.Interrupts[request->Index].Controller,
              entry->Firmware.Interrupts[request->Index].Number, status);
        return status;
    }
    attach.Line = entry->Firmware.Interrupts[request->Index].Number;
    attach.LineFlags = __PlatformInterruptLineFlags(&entry->Firmware.Interrupts[request->Index]);

    status = DeviceInterruptBusAttach(&attach);
    if (status != OS_EOK) {
        ERROR("__PlatformInterruptReserve: device %u source %u allocation %u controller %u line %u attachment failed (%u)",
              entry->DeviceId, request->Index, request->Allocation,
              attach.ControllerID, attach.Line, status);
        // A repeated reservation keeps the existing lease as it is.
        if (PlatformInterruptLeaseInUse(lease)) {
            return __PlatformAttachedError(status);
        }

        // The line may already be attached if copying the reply failed. Close
        // the allocation before leaving the lease empty. OS_ENOENT,
        // OS_EPERMISSIONS and OS_ENOTSUPPORTED mean nothing was attached.
        cleanup = DeviceInterruptBusClose(request->Allocation, principal, entry->DeviceId);
        if (cleanup == OS_EOK || cleanup == OS_ENOENT || cleanup == OS_EPERMISSIONS ||
            cleanup == OS_ENOTSUPPORTED) {
            return status;
        }

        // If cleanup is still needed, keep the allocation ID to block device
        // stop and removal.
        ERROR("__PlatformInterruptReserve: device %u source %u allocation %u close failed; lease kept (%u)",
              entry->DeviceId, request->Index, request->Allocation, cleanup);
        lease->Principal = principal;
        lease->Allocation = request->Allocation;
        lease->State = PlatformInterruptLeasePending;
        return __PlatformAttachedError(status);
    }

    lease->Principal = principal;
    lease->Allocation = request->Allocation;
    lease->State = PlatformInterruptLeaseAttached;
    return OS_EOK;
}

oserr_t
PlatformInterruptControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    void*                 buffer,
    _In_    size_t                length)
{
    const struct DeviceInterruptSourceRequest* request = buffer;
    struct PlatformInterruptLease*             lease = NULL;
    oserr_t                                    status;
    uint32_t                                   i;

    if (buffer == NULL || length != sizeof(*request)) {
        WARNING("PlatformInterruptControl: device %u has invalid request buffer %p or length %zu",
                entry->DeviceId, buffer, length);
        return OS_EINVALPARAMS;
    }

    if (principal == UUID_INVALID || request->Allocation == UUID_INVALID) {
        WARNING("PlatformInterruptControl: device %u has invalid principal %u or allocation %u",
                entry->DeviceId, principal, request->Allocation);
        return OS_EPERMISSIONS;
    }

    TRACE("PlatformInterruptControl(device=%u, allocation=%u, operation=%u)",
          entry->DeviceId, request->Allocation, request->Operation);
    if (request->Operation > DeviceInterruptSourceRelease) {
        WARNING("PlatformInterruptControl: device %u allocation %u has invalid operation %u",
                entry->DeviceId, request->Allocation, request->Operation);
        return OS_EINVALPARAMS;
    }

    if (request->Operation == DeviceInterruptSourceReserve) {
        status = __PlatformInterruptReserve(entry, principal, request);
        if (status != OS_EOK) {
            return status;
        }
        return OS_EOK;
    }

    if (request->Index) {
        WARNING("PlatformInterruptControl: device %u allocation %u operation %u requires index 0, got %u",
                entry->DeviceId, request->Allocation, request->Operation, request->Index);
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < entry->Firmware.InterruptCount; i++) {
        if (entry->Interrupts[i].Allocation == request->Allocation) {
            lease = &entry->Interrupts[i];
            break;
        }
    }

    if (lease != NULL && lease->Principal != principal) {
        WARNING("PlatformInterruptControl: device %u source %u allocation %u belongs to principal %u, not %u",
                entry->DeviceId, i, request->Allocation, lease->Principal, principal);
        return OS_EPERMISSIONS;
    }

    if (request->Operation == DeviceInterruptSourceDisable) {
        // After this call, the DDK disables the line and waits for unbinding
        // to finish. Direct GIC shared interrupts need no extra masking here.
        return OS_EOK;
    }

    if (request->Operation == DeviceInterruptSourceEnable) {
        if (lease == NULL) {
            WARNING("PlatformInterruptControl: device %u allocation %u has no lease to enable",
                    entry->DeviceId, request->Allocation);
            return OS_ENOENT;
        }

        status = DeviceInterruptBusStatus(
            request->Allocation,
            principal,
            entry->DeviceId
        );
        if (status != OS_EOK) {
            ERROR("PlatformInterruptControl: device %u source %u allocation %u enabled check failed (%u)",
                  entry->DeviceId, i, request->Allocation, status);
            return status;
        }
        return OS_EOK;
    }

    // An allocation that is already closed is a normal answer for a release
    // that is retried.
    status = DeviceInterruptBusClose(request->Allocation, principal, entry->DeviceId);
    if (status == OS_EOK || status == OS_ENOENT) {
        if (status == OS_ENOENT) {
            TRACE("PlatformInterruptControl: device %u allocation %u is already closed",
                  entry->DeviceId, request->Allocation);
        }
        if (lease != NULL) {
            __PlatformLeaseClear(lease);
        }
        return OS_EOK;
    }

    // An attached lease must be closed successfully before clearing it.
    if (lease == NULL || lease->State == PlatformInterruptLeaseAttached) {
        ERROR("PlatformInterruptControl: device %u allocation %u close failed (%u)",
              entry->DeviceId, request->Allocation, status);
        return status;
    }

    // Attachment and cleanup may return OS_EBUSY before checking the process
    // and allocation kind. OS_EPERMISSIONS and OS_ENOTSUPPORTED confirm that
    // the pending lease never attached, so it can be released.
    if (status != OS_EPERMISSIONS && status != OS_ENOTSUPPORTED) {
        ERROR("PlatformInterruptControl: device %u source %u pending allocation %u close failed (%u)",
              entry->DeviceId, i, request->Allocation, status);
        return status;
    }

    TRACE("PlatformInterruptControl: allocation %u pending attachment rejected: %u; lease released",
          request->Allocation, status);
    __PlatformLeaseClear(lease);
    return OS_EOK;
}
