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

// Gives the line flags of a routable platform interrupt. Every such line is
// fixed and can be shared. A level-high line also gets the trigger mode flag,
// and a rising-edge line does not. Unsupported sources are rejected before
// this helper is called, so Type is rising-edge or level-high here.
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

    source = &entry->Firmware.Interrupts[query->Index];
    if (source->Type == PLATFORM_INTERRUPT_TYPE_UNSUPPORTED) {
        WARNING("PlatformInterruptQuery: device %u source %u uses unsupported interrupt controller %u",
                entry->DeviceId, query->Index, source->Controller);
        return OS_ENOTSUPPORTED;
    }

    // Query the selected source without enabling or reserving it. Write the
    // result only after all checks succeed, so a failed query leaves the
    // request intact.
    result.Index = query->Index;
    result.Kind = InterruptSourceFixedLine;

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

// Checks the source index, that the device is prepared by principal, that
// the lease is free or held by the same allocation, and that the allocation
// uses no other source. Changes nothing.
static oserr_t
__PlatformCheckReservation(
    _In_ struct PlatformEntry*                      entry,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request)
{
    struct PlatformInterruptLease* lease;
    oserr_t                        status;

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

    if (entry->Firmware.Interrupts[request->Index].Type == PLATFORM_INTERRUPT_TYPE_UNSUPPORTED) {
        WARNING("__PlatformCheckReservation: device %u source %u uses unsupported interrupt controller %u",
                entry->DeviceId, request->Index,
                entry->Firmware.Interrupts[request->Index].Controller);
        return OS_ENOTSUPPORTED;
    }

    lease = &entry->Interrupts[request->Index];
    if (PlatformInterruptLeaseInUse(lease) &&
        (lease->Allocation != request->Allocation || lease->Principal != principal)) {
        WARNING("__PlatformCheckReservation: device %u source %u allocation %u principal %u conflicts with allocation %u principal %u",
                entry->DeviceId, request->Index, request->Allocation, principal,
                lease->Allocation, lease->Principal);
        return OS_EBUSY;
    }

    for (uint32_t i = 0; i < entry->Firmware.InterruptCount; i++) {
        if (i != request->Index && entry->Interrupts[i].Allocation == request->Allocation) {
            WARNING("__PlatformCheckReservation: device %u source %u allocation %u already uses source %u",
                    entry->DeviceId, request->Index, request->Allocation, i);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Handles a failed DeviceInterruptBusAttach. A lease in use is left as it
// is. Otherwise the allocation is closed and the lease stays empty. When the
// close fails, the lease is kept as pending to block device stop and
// removal. Returns the error for the caller.
static oserr_t
__PlatformAttachFailed(
    _In_    struct PlatformEntry*                      entry,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request,
    _InOut_ struct PlatformInterruptLease*             lease,
    _In_    const InterruptBusAttachRequest_t*         attach,
    _In_    oserr_t                                    status)
{
    oserr_t cleanup;

    ERROR("__PlatformAttachFailed: device %u source %u allocation %u controller %u line %u attachment failed (%u)",
          entry->DeviceId, request->Index, request->Allocation,
          attach->ControllerID, attach->Line, status);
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
    ERROR("__PlatformAttachFailed: device %u source %u allocation %u close failed; lease kept (%u)",
          entry->DeviceId, request->Index, request->Allocation, cleanup);
    lease->Principal = principal;
    lease->Allocation = request->Allocation;
    lease->State = PlatformInterruptLeasePending;
    return __PlatformAttachedError(status);
}

// Steps:
// 1. Check the request (__PlatformCheckReservation).
// 2. Find the interrupt controller and line of the source.
// 3. Attach the line in the kernel, cleaning up on failure (__PlatformAttachFailed).
// 4. Record the lease.
// The checks run before the attach so a refused request changes nothing.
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

    TRACE("__PlatformInterruptReserve(device=%u, allocation=%u, source=%u)",
          entry->DeviceId, request->Allocation, request->Index);
    status = __PlatformCheckReservation(entry, principal, request);
    if (status != OS_EOK) {
        return status;
    }

    lease = &entry->Interrupts[request->Index];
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
        return __PlatformAttachFailed(entry, principal, request, lease, &attach, status);
    }

    lease->Principal = principal;
    lease->Allocation = request->Allocation;
    lease->State = PlatformInterruptLeaseAttached;
    return OS_EOK;
}

// Checks the buffer, principal, allocation and operation of an interrupt
// source request. Changes nothing.
static oserr_t
__PlatformCheckInterruptRequest(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ const void*           buffer,
    _In_ size_t                length)
{
    const struct DeviceInterruptSourceRequest* request = buffer;

    if (buffer == NULL || length != sizeof(*request)) {
        WARNING("__PlatformCheckInterruptRequest: device %u has invalid request buffer %p or length %zu",
                entry->DeviceId, buffer, length);
        return OS_EINVALPARAMS;
    }

    if (principal == UUID_INVALID || request->Allocation == UUID_INVALID) {
        WARNING("__PlatformCheckInterruptRequest: device %u has invalid principal %u or allocation %u",
                entry->DeviceId, principal, request->Allocation);
        return OS_EPERMISSIONS;
    }

    TRACE("__PlatformCheckInterruptRequest(device=%u, allocation=%u, operation=%u)",
          entry->DeviceId, request->Allocation, request->Operation);
    if (request->Operation > DeviceInterruptSourceRelease) {
        WARNING("__PlatformCheckInterruptRequest: device %u allocation %u has invalid operation %u",
                entry->DeviceId, request->Allocation, request->Operation);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Confirms with the kernel that the lease's allocation is still attached.
// The DDK enables the line itself. index is the lease's source number, used
// in logs.
static oserr_t
__PlatformInterruptEnable(
    _In_ struct PlatformEntry*                      entry,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request,
    _In_ struct PlatformInterruptLease*             lease,
    _In_ uint32_t                                   index)
{
    oserr_t status;

    if (lease == NULL) {
        WARNING("__PlatformInterruptEnable: device %u allocation %u has no lease to enable",
                entry->DeviceId, request->Allocation);
        return OS_ENOENT;
    }

    status = DeviceInterruptBusStatus(
        request->Allocation,
        principal,
        entry->DeviceId
    );
    if (status != OS_EOK) {
        ERROR("__PlatformInterruptEnable: device %u source %u allocation %u enabled check failed (%u)",
              entry->DeviceId, index, request->Allocation, status);
        return status;
    }
    return OS_EOK;
}

// Closes the allocation and clears its lease. An allocation that is closed
// already is a normal answer for a retried release. An attached lease stays
// when the close fails. index is the lease's source number, used in logs.
static oserr_t
__PlatformInterruptRelease(
    _In_    struct PlatformEntry*                      entry,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request,
    _InOut_ struct PlatformInterruptLease*             lease,
    _In_    uint32_t                                   index)
{
    oserr_t status;

    // An allocation that is already closed is a normal answer for a release
    // that is retried.
    status = DeviceInterruptBusClose(request->Allocation, principal, entry->DeviceId);
    if (status == OS_EOK || status == OS_ENOENT) {
        if (status == OS_ENOENT) {
            TRACE("__PlatformInterruptRelease: device %u allocation %u is already closed",
                  entry->DeviceId, request->Allocation);
        }
        if (lease != NULL) {
            __PlatformLeaseClear(lease);
        }
        return OS_EOK;
    }

    // An attached lease must be closed successfully before clearing it.
    if (lease == NULL || lease->State == PlatformInterruptLeaseAttached) {
        ERROR("__PlatformInterruptRelease: device %u allocation %u close failed (%u)",
              entry->DeviceId, request->Allocation, status);
        return status;
    }

    // Attachment and cleanup may return OS_EBUSY before checking the process
    // and allocation kind. OS_EPERMISSIONS and OS_ENOTSUPPORTED confirm that
    // the pending lease never attached, so it can be released.
    if (status != OS_EPERMISSIONS && status != OS_ENOTSUPPORTED) {
        ERROR("__PlatformInterruptRelease: device %u source %u pending allocation %u close failed (%u)",
              entry->DeviceId, index, request->Allocation, status);
        return status;
    }

    TRACE("__PlatformInterruptRelease: allocation %u pending attachment rejected: %u; lease released",
          request->Allocation, status);
    __PlatformLeaseClear(lease);
    return OS_EOK;
}

// Steps:
// 1. Check the request (__PlatformCheckInterruptRequest).
// 2. Reserve requests go to __PlatformInterruptReserve.
// 3. Other requests find the lease by allocation and check its principal.
// 4. Disable needs nothing here. Enable goes to __PlatformInterruptEnable
//    and release to __PlatformInterruptRelease.
// The principal is checked before any change to a lease.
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

    status = __PlatformCheckInterruptRequest(entry, principal, buffer, length);
    if (status != OS_EOK) {
        return status;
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
        return __PlatformInterruptEnable(entry, principal, request, lease, i);
    }
    return __PlatformInterruptRelease(entry, principal, request, lease, i);
}

int
PlatformInterruptsInUse(
    _In_      const struct PlatformEntry* entry,
    _Out_Opt_ uint32_t*                   index)
{
    for (uint32_t i = 0; i < entry->Firmware.InterruptCount; i++) {
        if (PlatformInterruptLeaseInUse(&entry->Interrupts[i])) {
            if (index != NULL) {
                *index = i;
            }
            return 1;
        }
    }
    return 0;
}
