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
 */

//#define __TRACE

#include <bus/pci/device.h>
#include <bus/pci/host.h>
#include <bus/pci/registers.h>
#include <ddk/utils.h>
#include <string.h>

#include "runtime-private.h"
#include <bus/rp1/child.h>

oserr_t
Rp1SourceSetTableMask(
    _InOut_ struct Rp1Runtime* runtime,
    _In_    unsigned int       source,
    _In_    int                mask)
{
    size_t   offset = source * MSIX_ENTRY_SIZE + MSIX_ENTRY_VECTOR_CONTROL;
    uint32_t value;
    uint32_t actual;
    oserr_t  status;

    // Change only the mask bit. Keep the MSI-X address, data, and other
    // settings unchanged.
    value = (uint32_t)DeviceIoRead(&runtime->Pci.Table, offset, 4);
    value = mask ? value | MSIX_VECTOR_MASK : value & ~MSIX_VECTOR_MASK;
    status = DeviceIoWrite(&runtime->Pci.Table, offset, value, 4);
    if (status != OS_EOK) {
        ERROR("Rp1SourceSetTableMask: DeviceIoWrite source %u, offset 0x%zx, mask %d failed: %u",
              source, offset, mask, status);
        return status;
    }

    actual = (uint32_t)DeviceIoRead(&runtime->Pci.Table, offset, 4);
    if (actual != value) {
        ERROR("Rp1SourceSetTableMask: source %u, offset 0x%zx readback 0x%x, expected 0x%x",
              source, offset, actual, value);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
Rp1SourceMask(
    _In_ void*        context,
    _In_ unsigned int source)
{
    return Rp1SourceSetTableMask(context, source, 1);
}

oserr_t
Rp1SourceUnmask(
    _In_ void*        context,
    _In_ unsigned int source)
{
    return Rp1SourceSetTableMask(context, source, 0);
}

static struct Rp1Source*
__Rp1ChildSource(
    _In_ struct Rp1Child* child,
    _In_ unsigned int    index)
{
    // The index must identify an interrupt in the child's firmware description.
    // Its interrupt number selects the RP1 source table entry.
    return &child->Bus->Runtime->Sources[child->Firmware.Interrupts[index].Number];
}

static int
__Rp1PendingCloseFinished(
    _In_ oserr_t status)
{
    if (status == OS_EOK || status == OS_ENOENT) {
        return 1;
    }
    // These errors happen before attachment succeeds, so this caller has no
    // callbacks to release.
    return status == OS_EPERMISSIONS || status == OS_ENOTSUPPORTED;
}

static oserr_t
__Rp1ProgramSource(
    _InOut_ struct Rp1Child* child,
    _In_    uint32_t         index)
{
    struct Rp1Runtime* runtime = child->Bus->Runtime;
    struct Rp1Source*  source = __Rp1ChildSource(child, index);

    uint32_t number = child->Firmware.Interrupts[index].Number;
    uint32_t words[MSIX_ENTRY_MESSAGE_FIELDS];
    uint32_t actual;
    size_t   offset;
    oserr_t  status;

    if (source->State == Rp1SourceProgrammed) {
        // All users of this source share the table entry. Once programmed,
        // leave the message unchanged on repeated calls.
        return OS_EOK;
    }

    if (source->State == Rp1SourceUnattached || runtime->Controller.Enabled[number]) {
        WARNING("__Rp1ProgramSource: device %u source %u is not ready to program "
                "(state %u, enabled %u)",
                child->DeviceId, number, source->State,
                runtime->Controller.Enabled[number]);
        return OS_EBUSY;
    }

    // The caller must hold Bus->Lock. Keep the source masked while writing and
    // verifying the message address and data returned by the kernel.
    status = Rp1SourceSetTableMask(runtime, number, 1);
    if (status != OS_EOK) {
        return status;
    }

    words[0] = source->Message.AddressLow;
    words[1] = source->Message.AddressHigh;
    words[2] = source->Message.Data;

    // Check each address and data word by reading it back after writing.
    // If a write or readback fails, keep the source masked and its state unchanged.
    // A retry must write all three words again.
    for (uint32_t i = 0; i < MSIX_ENTRY_MESSAGE_FIELDS; i++) {
        offset = number * MSIX_ENTRY_SIZE + i * sizeof(uint32_t);

        status = DeviceIoWrite(&runtime->Pci.Table, offset, words[i], 4);
        if (status != OS_EOK) {
            ERROR("__Rp1ProgramSource: device %u source %u word %u write failed: %u",
                  child->DeviceId, number, i, status);
            return status;
        }

        actual = (uint32_t)DeviceIoRead(&runtime->Pci.Table, offset, 4);
        if (actual != words[i]) {
            ERROR("__Rp1ProgramSource: source %u word %u readback 0x%x, expected 0x%x",
                  number, i, actual, words[i]);
            return OS_EUNKNOWN;
        }
    }
    source->State = Rp1SourceProgrammed;
    return OS_EOK;
}

int
Rp1RuntimeChildHoldsSource(
    _In_ const struct Rp1Child* child)
{
    if (child->Bus->Runtime == NULL) {
        return 0;
    }

    for (unsigned int i = 0; i < FDT_RP1_INTERRUPT_COUNT; i++) {
        if (child->Bus->Runtime->Sources[i].Owner == child) {
            return 1;
        }
    }
    return 0;
}

// OS_EBUSY tells the caller that the reservation is unchanged and that it may
// simply retry. Once DeviceInterruptBusAttach has run, the reservation has
// changed and the caller must release it. So a busy answer from that point on
// is reported as OS_EUNKNOWN, which makes the caller clean up.
static oserr_t
__Rp1AttachedError(
    _In_ oserr_t status)
{
    if (status == OS_EBUSY) {
        return OS_EUNKNOWN;
    }
    return status;
}

// Checks that the source at request->Index is free or already reserved by
// the same child, allocation and principal, and that the allocation uses no
// other source of this child. Changes nothing.
static oserr_t
__Rp1CheckReservation(
    _In_ struct Rp1Child*                           child,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request,
    _In_ const struct Rp1Source*                    source)
{
    struct Rp1Source* other;

    if (source->Owner != NULL) {
        if (source->Owner != child || source->Allocation != request->Allocation ||
            source->Principal != principal) {
            WARNING("__Rp1CheckReservation: device %u source index %u is already reserved "
                    "(allocation %u, principal %u)",
                    child->DeviceId, request->Index, source->Allocation, source->Principal);
            return OS_EBUSY;
        }
    }

    // An allocation may attach to only one source. Check the child's other
    // sources before attaching so a retry cannot redirect an existing group.
    for (uint32_t i = 0; i < child->Firmware.InterruptCount; i++) {
        other = __Rp1ChildSource(child, i);
        if (i != request->Index && other->Owner == child &&
            other->Allocation == request->Allocation) {
            ERROR("__Rp1CheckReservation: device %u allocation %u already uses source index %u, "
                  "cannot reserve index %u",
                  child->DeviceId, request->Allocation, i, request->Index);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Handles a failed DeviceInterruptBusAttach. A source that was already
// attached is left as it is. Otherwise the kernel attachment is closed and
// the source cleared. When that close fails, the source stays recorded so a
// later release can retry the close. Returns the error for the caller.
static oserr_t
__Rp1AttachFailed(
    _In_ struct Rp1Child*                           child,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request,
    _In_ struct Rp1Source*                          source,
    _In_ oserr_t                                    status)
{
    oserr_t cleanup;

    WARNING("__Rp1AttachFailed: device %u source %u allocation %u attach failed: %u",
            child->DeviceId, request->Index, request->Allocation, status);

    // A repeated reservation of a source that is already attached keeps
    // the source as it is.
    if (source->Owner != NULL && source->State != Rp1SourceUnattached) {
        return __Rp1AttachedError(status);
    }

    // Attachment may have succeeded even if copying the result failed.
    // Close it before clearing the source.
    cleanup = DeviceInterruptBusClose(
        request->Allocation,
        principal,
        child->DeviceId
    );
    if (__Rp1PendingCloseFinished(cleanup)) {
        memset(source, 0, sizeof(*source));
        return status;
    }

    // If the close fails, keep the source recorded so
    // DeviceInterruptSourceRelease can retry it.
    ERROR("__Rp1AttachFailed: allocation %u close failed: %u; ownership kept",
          request->Allocation, cleanup);
    source->Owner = child;
    source->Allocation = request->Allocation;
    source->Principal = principal;
    return __Rp1AttachedError(status);
}

// Steps:
// 1. Check that the process prepared the device (Ethernet and UART only) and the index.
// 2. Check that the source can be reserved (__Rp1CheckReservation).
// 3. Attach the source in the kernel, cleaning up on failure (__Rp1AttachFailed).
// 4. Record the reservation and program the MSI-X table entry.
// The checks run before the attach so a refused request changes nothing.
static oserr_t
__Rp1ReserveSource(
    _InOut_ struct Rp1Child*                           child,
    _In_    uuid_t                                     principal,
    _In_    const struct DeviceInterruptSourceRequest* request)
{
    InterruptBusVector_t vector = { 0 };
    struct Rp1Source*    source;
    oserr_t              status;

    InterruptBusAttachRequest_t attachment = {
        .Allocation = request->Allocation,
        .Principal = principal,
        .Device = child->DeviceId,
        .ControllerID = PciHostGetInterruptControllerId(child->Bus->Parent->Host),
        .Count = 1,
        .Vectors = &vector
    };

    // For GEM and the UARTs, the requesting process must prepare the device
    // before reserving a source. Its clock setup stays in use until the
    // source is released.
    status = Rp1ChildRequirePrepared(child, principal);
    if (status != OS_EOK) {
        return status;
    }

    if (request->Index >= child->Firmware.InterruptCount) {
        ERROR("__Rp1ReserveSource: device %u source index %u exceeds interrupt count %u",
              child->DeviceId, request->Index, child->Firmware.InterruptCount);
        return OS_EINVALPARAMS;
    }

    source = __Rp1ChildSource(child, request->Index);
    status = __Rp1CheckReservation(child, principal, request, source);
    if (status != OS_EOK) {
        return status;
    }

    vector.Completion = child->Bus->Runtime->Completions[
        child->Firmware.Interrupts[request->Index].Number].Handle;

    status = DeviceInterruptBusAttach(&attachment);
    if (status != OS_EOK) {
        return __Rp1AttachFailed(child, principal, request, source, status);
    }

    source->Owner = child;
    source->Allocation = request->Allocation;
    source->Principal = principal;

    // A repeated reservation of a programmed source keeps its state, so the
    // table entry is not written again.
    source->Message = vector.Message;
    if (source->State == Rp1SourceUnattached) {
        source->State = Rp1SourceMessageReady;
    }
    // Once attached, the caller must clean up even if programming the source
    // failed. __Rp1ProgramSource logs its own failure.
    status = __Rp1ProgramSource(child, request->Index);
    if (status != OS_EOK) {
        return __Rp1AttachedError(status);
    }
    return OS_EOK;
}

// Checks the principal, allocation, operation and index of a source request,
// and that the RP1 runtime accepts requests. Changes nothing.
static oserr_t
__Rp1CheckSourceRequest(
    _In_ struct Rp1Child*                           child,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request)
{
    struct Rp1Runtime* runtime = child->Bus->Runtime;

    if (principal == UUID_INVALID || request->Allocation == UUID_INVALID) {
        WARNING("__Rp1CheckSourceRequest: device %u has invalid principal %u or allocation %u",
                child->DeviceId, principal, request->Allocation);
        return OS_EPERMISSIONS;
    }

    if (request->Operation > DeviceInterruptSourceRelease) {
        ERROR("__Rp1CheckSourceRequest: device %u allocation %u has invalid operation %u",
              child->DeviceId, request->Allocation, request->Operation);
        return OS_EINVALPARAMS;
    }

    if (request->Operation != DeviceInterruptSourceReserve && request->Index != 0) {
        ERROR("__Rp1CheckSourceRequest: device %u allocation %u operation %u requires index zero, got %u",
              child->DeviceId, request->Allocation, request->Operation, request->Index);
        return OS_EINVALPARAMS;
    }

    if (runtime == NULL || !Rp1BusAcceptsRequests(child->Bus)) {
        WARNING("__Rp1CheckSourceRequest: device %u allocation %u operation %u requires a ready runtime "
                "(missing %d, bus state %u)",
                child->DeviceId, request->Allocation, request->Operation,
                runtime == NULL, child->Bus->State);
        return OS_EBUSY;
    }
    return OS_EOK;
}

// Finds the child's source reserved under request->Allocation. Stores NULL
// in *source when there is none. Returns OS_EPERMISSIONS when another
// principal reserved it. Changes nothing.
static oserr_t
__Rp1FindAllocation(
    _In_  struct Rp1Child*                           child,
    _In_  uuid_t                                     principal,
    _In_  const struct DeviceInterruptSourceRequest* request,
    _Out_ struct Rp1Source**                         source,
    _Out_ uint32_t*                                  index)
{
    struct Rp1Source* candidate;

    *source = NULL;
    *index = 0;
    for (uint32_t i = 0; i < child->Firmware.InterruptCount; i++) {
        candidate = __Rp1ChildSource(child, i);
        if (candidate->Owner == child && candidate->Allocation == request->Allocation) {
            if (candidate->Principal != principal) {
                WARNING("__Rp1FindAllocation: principal %u does not own allocation %u",
                        principal, request->Allocation);
                return OS_EPERMISSIONS;
            }
            *source = candidate;
            *index = i;
            break;
        }
    }
    return OS_EOK;
}

// Handles a request whose allocation has no local source. Disable succeeds,
// release still closes a kernel attachment that may be left over, and enable
// fails with OS_ENOENT.
static oserr_t
__Rp1MissingSource(
    _In_ struct Rp1Child*                           child,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request)
{
    oserr_t status;

    // A kernel attachment may remain after the local source was cleared or
    // an attach reply was lost. Release must still close that attachment.
    if (request->Operation == DeviceInterruptSourceDisable) {
        return OS_EOK;
    }
    if (request->Operation == DeviceInterruptSourceRelease) {
        status = DeviceInterruptBusClose(
            request->Allocation,
            principal,
            child->DeviceId
        );
        if (status != OS_EOK) {
            if (status == OS_ENOENT) {
                return OS_EOK;
            }
            ERROR("__Rp1MissingSource: device %u allocation %u without a source could not close (%u)",
                  child->DeviceId, request->Allocation, status);
            return status;
        }
        return OS_EOK;
    }
    WARNING("__Rp1MissingSource: device %u allocation %u operation %u has no reserved source",
            child->DeviceId, request->Allocation, request->Operation);
    return OS_ENOENT;
}

// Enables delivery of a programmed source after the kernel confirms the
// attachment. An enabled source is left unchanged. When enabling fails, the
// source is disabled again.
static oserr_t
__Rp1EnableSource(
    _In_ struct Rp1Child*                           child,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request,
    _In_ struct Rp1Source*                          source,
    _In_ uint32_t                                   number)
{
    struct Rp1Runtime* runtime = child->Bus->Runtime;
    oserr_t            status;
    oserr_t            cleanup;

    if (source->State != Rp1SourceProgrammed) {
        WARNING("__Rp1EnableSource: device %u allocation %u source %u is not programmed",
                child->DeviceId, request->Allocation, number);
        return OS_EBUSY;
    }

    status = DeviceInterruptBusStatus(
        request->Allocation,
        principal,
        child->DeviceId
    );
    if (status != OS_EOK) {
        ERROR("__Rp1EnableSource: device %u allocation %u source %u enabled check failed (%u)",
              child->DeviceId, request->Allocation, number, status);
        return status;
    }

    // An enable retry must leave an enabled source unchanged.
    if (runtime->Controller.Enabled[number]) {
        return OS_EOK;
    }

    // Kernel handlers and bus callback resources must be ready before
    // enabling hardware delivery. If enabling fails, disable the source
    // to stop any interrupts it may already be sending.
    status = Rp1InterruptEnable(&runtime->Controller, number);
    if (status != OS_EOK) {
        cleanup = Rp1InterruptDisable(&runtime->Controller, number);
        ERROR("__Rp1EnableSource: source %u enable failed: %u; stop result %u",
              number, status, cleanup);
        return status;
    }
    return OS_EOK;
}

// Closes the kernel attachment of a disabled source and clears the source.
// When the close fails, the source stays recorded so the release can be
// retried.
static oserr_t
__Rp1ReleaseSource(
    _In_ struct Rp1Child*                           child,
    _In_ uuid_t                                     principal,
    _In_ const struct DeviceInterruptSourceRequest* request,
    _In_ struct Rp1Source*                          source)
{
    oserr_t status;

    // The child must disable and unbind its handlers before closing. Keep the
    // source recorded until close succeeds so another request cannot reuse it
    // while a handler is still running.
    status = DeviceInterruptBusClose(
        request->Allocation,
        principal,
        child->DeviceId
    );
    if (status != OS_EOK && status != OS_ENOENT) {
        if (source->State != Rp1SourceUnattached || !__Rp1PendingCloseFinished(status)) {
            WARNING("__Rp1ReleaseSource: allocation %u close failed: %u",
                    request->Allocation, status);
            return status;
        }
    }
    memset(source, 0, sizeof(struct Rp1Source));
    return OS_EOK;
}

// Steps:
// 1. Check the request (__Rp1CheckSourceRequest).
// 2. Reserve requests go to __Rp1ReserveSource, which selects by index.
// 3. Other requests find their source by allocation (__Rp1FindAllocation).
//    Without a source, __Rp1MissingSource answers the request.
// 4. Enable goes to __Rp1EnableSource. Disable and release stop delivery
//    first, and release then closes the attachment (__Rp1ReleaseSource).
// The principal is checked before any delivery change, and delivery stops
// before the attachment closes so no handler runs for a reused source.
oserr_t
Rp1RuntimeControl(
    _InOut_ struct Rp1Child*                      child,
    _In_    uuid_t                               principal,
    _In_    struct DeviceInterruptSourceRequest* request)
{
    struct Rp1Runtime* runtime = child->Bus->Runtime;
    struct Rp1Source*  source;
    uint32_t           index;
    uint32_t           number;
    oserr_t            status;

    TRACE("Rp1RuntimeControl(device=%u, allocation=%u, operation=%u, source=%u)",
          child->DeviceId, request->Allocation, request->Operation, request->Index);

    status = __Rp1CheckSourceRequest(child, principal, request);
    if (status != OS_EOK) {
        return status;
    }

    if (request->Operation == DeviceInterruptSourceReserve) {
        return __Rp1ReserveSource(child, principal, request);
    }

    // After reservation, use the allocation to find the source and check the
    // calling process before changing delivery. Only reserve requests select
    // a source by index.
    status = __Rp1FindAllocation(child, principal, request, &source, &index);
    if (status != OS_EOK) {
        return status;
    }

    if (source == NULL) {
        return __Rp1MissingSource(child, principal, request);
    }

    number = child->Firmware.Interrupts[index].Number;
    if (request->Operation == DeviceInterruptSourceEnable) {
        return __Rp1EnableSource(child, principal, request, source, number);
    }

    status = Rp1InterruptDisable(&runtime->Controller, number);
    if (status != OS_EOK) {
        ERROR("Rp1RuntimeControl: source %u stop failed: %u", number, status);
        return status;
    }

    if (request->Operation == DeviceInterruptSourceDisable) {
        return OS_EOK;
    }
    return __Rp1ReleaseSource(child, principal, request, source);
}

void
Rp1RuntimeReleaseChildSources(
    _InOut_ struct Rp1Child* child)
{
    struct DeviceInterruptSourceRequest request;
    struct Rp1Source*                   source;
    uuid_t                              principal;
    oserr_t                             status;

    if (child->Bus->Runtime == NULL) {
        return;
    }

    for (uint32_t i = 0; i < child->Firmware.InterruptCount; i++) {
        source = __Rp1ChildSource(child, i);
        if (source->Owner != child) {
            continue;
        }

        // A release names the allocation and always uses index 0. The
        // source is found by its allocation and checked against its process.
        principal = source->Principal;
        request.Operation = DeviceInterruptSourceRelease;
        request.Allocation = source->Allocation;
        request.Index = 0;
        status = Rp1RuntimeControl(child, principal, &request);
        if (status != OS_EOK) {
            ERROR("Rp1RuntimeReleaseChildSources: device %u source index %u allocation %u of process %u "
                  "stays reserved (%u)", child->DeviceId, i, request.Allocation, principal, status);
        }
    }
}
