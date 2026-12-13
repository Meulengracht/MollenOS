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
 * The leases of fixed interrupt lines, shared by the platform bus and the
 * ACPI device bus. See interrupt-leases.h for the order of a reservation.
 * Every log line names the bus, the device ID and the name of the device.
 */

#include <core/interrupt-leases.h>
#include <ddk/interrupts/bus.h>
#include <ddk/utils.h>

// OS_EBUSY tells the caller that the lease is unchanged and that it may simply
// retry. Once DeviceInterruptBusAttach has run with a lease in place, the lease
// may have changed and the caller must release it. So a busy answer from that
// point on is reported as OS_EUNKNOWN, which makes the caller clean up.
static oserr_t
__AttachedError(
    _In_ oserr_t status)
{
    if (status == OS_EBUSY) {
        return OS_EUNKNOWN;
    }
    return status;
}

// Returns a lease to DmInterruptLeaseFree.
static void
__LeaseClear(
    _Out_ struct DmInterruptLease* lease)
{
    lease->Principal = UUID_INVALID;
    lease->Allocation = UUID_INVALID;
    lease->State = DmInterruptLeaseFree;
}

int
DmInterruptLeasesInUse(
    _In_      const struct DmInterruptLease* leases,
    _In_      uint32_t                       count,
    _Out_Opt_ uint32_t*                      index)
{
    for (uint32_t i = 0; i < count; i++) {
        if (DmInterruptLeaseInUse(&leases[i])) {
            if (index != NULL) {
                *index = i;
            }
            return 1;
        }
    }
    return 0;
}

oserr_t
DmInterruptRequestCheck(
    _In_ const struct DmInterruptLines* lines,
    _In_ uuid_t                         principal,
    _In_ const void*                    buffer,
    _In_ size_t                         length)
{
    const struct DeviceInterruptSourceRequest* request = buffer;

    if (buffer == NULL || length != sizeof(*request)) {
        WARNING("DmInterruptRequestCheck: %s device %u (%s) has invalid request buffer %p or length %zu",
                lines->Bus, lines->DeviceId, lines->Name, buffer, length);
        return OS_EINVALPARAMS;
    }

    if (principal == UUID_INVALID || request->Allocation == UUID_INVALID) {
        WARNING("DmInterruptRequestCheck: %s device %u (%s) has invalid principal %u or allocation %u",
                lines->Bus, lines->DeviceId, lines->Name, principal, request->Allocation);
        return OS_EPERMISSIONS;
    }

    TRACE("DmInterruptRequestCheck(%s device=%u, allocation=%u, operation=%u)",
          lines->Bus, lines->DeviceId, request->Allocation, request->Operation);
    if (request->Operation > DeviceInterruptSourceRelease) {
        WARNING("DmInterruptRequestCheck: %s device %u (%s) allocation %u has invalid operation %u",
                lines->Bus, lines->DeviceId, lines->Name, request->Allocation, request->Operation);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
DmInterruptLeaseCheck(
    _In_ const struct DmInterruptLines*             lines,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request)
{
    const struct DmInterruptLease* lease = &lines->Leases[request->Index];

    if (DmInterruptLeaseInUse(lease) &&
        (lease->Allocation != request->Allocation || lease->Principal != principal)) {
        WARNING("DmInterruptLeaseCheck: %s device %u (%s) source %u allocation %u principal %u conflicts with allocation %u principal %u",
                lines->Bus, lines->DeviceId, lines->Name, request->Index, request->Allocation, principal,
                lease->Allocation, lease->Principal);
        return OS_EBUSY;
    }

    for (uint32_t i = 0; i < lines->Count; i++) {
        if (i != request->Index && lines->Leases[i].Allocation == request->Allocation) {
            WARNING("DmInterruptLeaseCheck: %s device %u (%s) source %u allocation %u already uses source %u",
                    lines->Bus, lines->DeviceId, lines->Name, request->Index, request->Allocation, i);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Handles a failed DeviceInterruptBusAttach. A lease in use is left as it
// is. Otherwise the allocation is closed and the lease stays empty. When the
// close fails, the lease is kept as pending, which blocks device stop and
// removal on the platform bus and keeps the line from other allocations.
// Returns the error for the caller.
static oserr_t
__AttachFailed(
    _In_    const struct DmInterruptLines*             lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request,
    _InOut_ struct DmInterruptLease*                   lease,
    _In_    const struct DmInterruptLine*              line,
    _In_    oserr_t                                    status)
{
    oserr_t cleanup;

    ERROR("DmInterruptLeaseAttach: %s device %u (%s) source %u allocation %u controller %u line %u attachment failed (%u)",
          lines->Bus, lines->DeviceId, lines->Name, request->Index, request->Allocation,
          line->ControllerId, line->Line, status);
    // A repeated reservation keeps the existing lease as it is.
    if (DmInterruptLeaseInUse(lease)) {
        return __AttachedError(status);
    }

    // The line may already be attached if copying the reply failed. Close
    // the allocation before leaving the lease empty. OS_ENOENT,
    // OS_EPERMISSIONS and OS_ENOTSUPPORTED mean nothing was attached.
    cleanup = DeviceInterruptBusClose(request->Allocation, principal, lines->DeviceId);
    if (cleanup == OS_EOK || cleanup == OS_ENOENT || cleanup == OS_EPERMISSIONS ||
        cleanup == OS_ENOTSUPPORTED) {
        return status;
    }

    // If cleanup is still needed, keep the allocation ID so the line is not
    // given away and, on the platform bus, the device is not stopped.
    ERROR("DmInterruptLeaseAttach: %s device %u (%s) source %u allocation %u close failed; lease kept (%u)",
          lines->Bus, lines->DeviceId, lines->Name, request->Index, request->Allocation, cleanup);
    lease->Principal = principal;
    lease->Allocation = request->Allocation;
    lease->State = DmInterruptLeasePending;
    return __AttachedError(status);
}

oserr_t
DmInterruptLeaseAttach(
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request,
    _In_    const struct DmInterruptLine*              line)
{
    struct DmInterruptLease*    lease = &lines->Leases[request->Index];
    InterruptBusVector_t        vector = { 0 };
    InterruptBusAttachRequest_t attach = {
        .Allocation = request->Allocation,
        .Principal = principal,
        .Device = lines->DeviceId,
        .ControllerID = line->ControllerId,
        .Line = line->Line,
        .LineFlags = line->Flags,
        .Count = 1,
        .Vectors = &vector
    };
    oserr_t                     status;

    status = DeviceInterruptBusAttach(&attach);
    if (status != OS_EOK) {
        return __AttachFailed(lines, principal, request, lease, line, status);
    }

    lease->Principal = principal;
    lease->Allocation = request->Allocation;
    lease->State = DmInterruptLeaseAttached;
    return OS_EOK;
}

// Confirms with the kernel that the lease's allocation is still attached.
// The DDK enables the line itself. index is the lease's line number, used
// in logs.
static oserr_t
__Enable(
    _In_ const struct DmInterruptLines*             lines,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request,
    _In_ const struct DmInterruptLease*             lease,
    _In_ uint32_t                                   index)
{
    oserr_t status;

    if (lease == NULL) {
        WARNING("DmInterruptLeaseControl: %s device %u (%s) allocation %u has no lease to enable",
                lines->Bus, lines->DeviceId, lines->Name, request->Allocation);
        return OS_ENOENT;
    }

    status = DeviceInterruptBusStatus(
        request->Allocation,
        principal,
        lines->DeviceId
    );
    if (status != OS_EOK) {
        ERROR("DmInterruptLeaseControl: %s device %u (%s) source %u allocation %u enabled check failed (%u)",
              lines->Bus, lines->DeviceId, lines->Name, index, request->Allocation, status);
        return status;
    }
    return OS_EOK;
}

// Closes the allocation and clears its lease. An allocation that is closed
// already is a normal answer for a retried release. An attached lease stays
// when the close fails. index is the lease's line number, used in logs.
static oserr_t
__Release(
    _In_    const struct DmInterruptLines*             lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request,
    _InOut_ struct DmInterruptLease*                   lease,
    _In_    uint32_t                                   index)
{
    oserr_t status;

    // An allocation that is already closed is a normal answer for a release
    // that is retried.
    status = DeviceInterruptBusClose(request->Allocation, principal, lines->DeviceId);
    if (status == OS_EOK || status == OS_ENOENT) {
        if (status == OS_ENOENT) {
            TRACE("DmInterruptLeaseControl: %s device %u allocation %u is already closed",
                  lines->Bus, lines->DeviceId, request->Allocation);
        }
        if (lease != NULL) {
            __LeaseClear(lease);
        }
        return OS_EOK;
    }

    // An attached lease must be closed successfully before clearing it.
    if (lease == NULL || lease->State == DmInterruptLeaseAttached) {
        ERROR("DmInterruptLeaseControl: %s device %u (%s) allocation %u close failed (%u)",
              lines->Bus, lines->DeviceId, lines->Name, request->Allocation, status);
        return status;
    }

    // Attachment and cleanup may return OS_EBUSY before checking the process
    // and allocation kind. OS_EPERMISSIONS and OS_ENOTSUPPORTED confirm that
    // the pending lease never attached, so it can be released.
    if (status != OS_EPERMISSIONS && status != OS_ENOTSUPPORTED) {
        ERROR("DmInterruptLeaseControl: %s device %u (%s) source %u pending allocation %u close failed (%u)",
              lines->Bus, lines->DeviceId, lines->Name, index, request->Allocation, status);
        return status;
    }

    TRACE("DmInterruptLeaseControl: %s device %u allocation %u pending attachment rejected: %u; lease released",
          lines->Bus, lines->DeviceId, request->Allocation, status);
    __LeaseClear(lease);
    return OS_EOK;
}

// Steps:
// 1. Only a reservation selects a line by index, so others must use index 0.
// 2. Find the lease by allocation and check its principal.
// 3. Disable needs nothing here. Enable goes to __Enable and release to
//    __Release.
// The principal is checked before any change to a lease.
oserr_t
DmInterruptLeaseControl(
    _InOut_ struct DmInterruptLines*                   lines,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request)
{
    struct DmInterruptLease* lease = NULL;
    uint32_t                 i;

    if (request->Index) {
        WARNING("DmInterruptLeaseControl: %s device %u (%s) allocation %u operation %u requires index 0, got %u",
                lines->Bus, lines->DeviceId, lines->Name, request->Allocation, request->Operation,
                request->Index);
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < lines->Count; i++) {
        if (lines->Leases[i].Allocation == request->Allocation) {
            lease = &lines->Leases[i];
            break;
        }
    }

    if (lease != NULL && lease->Principal != principal) {
        WARNING("DmInterruptLeaseControl: %s device %u (%s) source %u allocation %u belongs to principal %u, not %u",
                lines->Bus, lines->DeviceId, lines->Name, i, request->Allocation, lease->Principal, principal);
        return OS_EPERMISSIONS;
    }

    if (request->Operation == DeviceInterruptSourceDisable) {
        // After this call, the DDK disables the line and waits for unbinding
        // to finish. Direct GIC shared interrupts need no extra masking here.
        return OS_EOK;
    }

    if (request->Operation == DeviceInterruptSourceEnable) {
        return __Enable(lines, principal, request, lease, i);
    }
    return __Release(lines, principal, request, lease, i);
}
