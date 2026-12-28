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
 * Bus attachment, status query, and close operations for interrupt groups.
 */

#include "internal.h"

static oserr_t
__BusGroupIdle(
    _In_ struct __InterruptGroup* group)
{
    uint32_t i;

    if (atomic_load(&group->Enabled) || group->State != __InterruptGroupReady) {
        return OS_EBUSY;
    }

    // Each handler must be unbound before detaching the bus. InterruptUnbind
    // waits for running handlers and clears the bus handler pointer before
    // setting BindingState to Unbound. If cleanup fails, cleanup stays pending
    // and we return busy.
    for (i = 0; i < group->Count; i++) {
        if (InterruptCheckUnbound(group->Vectors[i].Id) != OS_EOK) {
            return OS_EBUSY;
        }
    }
    return OS_EOK;
}

static oserr_t
__BusAttachGroup(
    _InOut_ struct __InterruptGroup*           group,
    _In_    const InterruptBusAttachRequest_t* request)
{
    struct __InterruptGroupVector* vector;
    oserr_t                        status;
    uint32_t                       i;

    if (group->Bus.State == __InterruptBusAttachmentClosed) {
        WARNING("InterruptGroupBusAttach: the bus attachment of group %u is closed", group->Handle);
        return OS_ENOENT;
    }

    if (group->Count != request->Count) {
        WARNING("InterruptGroupBusAttach: group %u has %u vectors, the request has %u",
                group->Handle, group->Count, request->Count);
        return OS_EINVALPARAMS;
    }
    if (group->Kind == InterruptSourceFixedLine) {
        if (group->ControllerID != request->ControllerID ||
            group->FixedLine.Line != (int)request->Line || request->Vectors[0].Completion != UUID_INVALID) {
            WARNING("InterruptGroupBusAttach: group %u is line %d of controller %u, the request has line %u of "
                    "controller %u with callback %u",
                    group->Handle, group->FixedLine.Line, group->ControllerID,
                    request->Line, request->ControllerID, request->Vectors[0].Completion);
            return OS_EINVALPARAMS;
        }

        if (group->FixedLine.AcpiConform != request->LineFlags) {
            WARNING("InterruptGroupBusAttach: line %d of group %u has flags 0x%x, the request has 0x%x",
                    group->FixedLine.Line, group->Handle, group->FixedLine.AcpiConform, request->LineFlags);
            return OS_EINVALPARAMS;
        }
    } else if (group->ControllerID != request->ControllerID || request->Line != 0 || request->LineFlags != 0) {
        WARNING("InterruptGroupBusAttach: group %u has messages of controller %u, the request has controller %u, "
                "line %u, flags 0x%x",
                group->Handle, group->ControllerID, request->ControllerID, request->Line, request->LineFlags);
        return OS_EINVALPARAMS;
    }

    if (group->Bus.State == __InterruptBusAttachmentOpen) {
        // Returning messages to the bus may have failed after attachment
        // succeeded. Accept the same request even if the driver has since bound
        // or enabled its handlers. Compare input handles only. Message is output.
        // Do not add references again or change bus handlers that could be running.
        for (i = 0; i < group->Count; i++) {
            if (group->Vectors[i].BusHandlerHandle != request->Vectors[i].Completion) {
                WARNING("InterruptGroupBusAttach: vector %u of group %u is attached with callback %u, not %u",
                        i, group->Handle, group->Vectors[i].BusHandlerHandle, request->Vectors[i].Completion);
                return OS_EBUSY;
            }
        }
        goto messages;
    }

    status = __BusGroupIdle(group);
    if (status != OS_EOK) {
        WARNING("InterruptGroupBusAttach: group %u is enabled, bound or has an unfinished cleanup: %u",
                group->Handle, status);
        return status;
    }
    
    // No handlers are bound and this thread has locked the group. Take
    // one reference per bus handler before recording the bus's attachment.
    // If any bus handler is unavailable, undo all earlier references below.
    for (i = 0; i < group->Count; i++) {
        vector = &group->Vectors[i];
        if (request->Vectors[i].Completion != UUID_INVALID) {
            status = InterruptBusHandlerAcquire(
                request->Vectors[i].Completion,
                &vector->BusHandler
            );
            if (status != OS_EOK) {
                WARNING("InterruptGroupBusAttach: vector %u of group %u can't use callback %u: %u",
                        i, group->Handle, request->Vectors[i].Completion, status);
                goto rollback;
            }
        }
    }

    // Record the attachment before returning messages for the bus to program.
    // InterruptGroupBind takes its bus handler from this group each time,
    // including when the driver binds again after an unbind.
    for (i = 0; i < group->Count; i++) {
        group->Vectors[i].BusHandlerHandle = request->Vectors[i].Completion;
    }

    group->Bus.State = __InterruptBusAttachmentOpen;
    group->Bus.BusID = InterruptCurrentOwner();
    group->Bus.DeviceID = request->Device;

messages:
    // Return the kernel's reserved message for each vector. Never accept an
    // address or data value from the bus as the identity of a reservation.
    for (i = 0; i < group->Count; i++) {
        vector = &group->Vectors[i];
        request->Vectors[i].Message.AddressLow = (uint32_t)vector->Message.Address;
        request->Vectors[i].Message.AddressHigh = (uint32_t)(vector->Message.Address >> 32U);
        request->Vectors[i].Message.Data = vector->Message.Data;
    }
    return OS_EOK;

rollback:
    // The failed call added no reference. Release the references from earlier
    // vectors. No bus has been recorded yet, so attachment can be retried.
    while (i != 0) {
        i--;
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
        group->Vectors[i].BusHandler = NULL;
    }
    return status;
}

static oserr_t
__BusCloseGroup(
    _InOut_ struct __InterruptGroup* group,
    _In_    uuid_t                   device)
{
    uint32_t i;
    oserr_t  status;

    if (group->Bus.State == __InterruptBusAttachmentClosed) {
        return OS_EOK;
    }

    status = __BusGroupIdle(group);
    if (status != OS_EOK) {
        return status;
    }
    
    // Close can arrive before an earlier attachment request has been processed.
    // Remember closure in the group even if nothing was attached, so that delayed
    // request cannot restart a device whose shutdown has already been requested.
    group->Bus.State = __InterruptBusAttachmentClosed;
    group->Bus.BusID = InterruptCurrentOwner();
    group->Bus.DeviceID = device;
    
    for (i = 0; i < group->Count; i++) {
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
        group->Vectors[i].BusHandler = NULL;
    }
    return OS_EOK;
}

static oserr_t
__BeginBusGroup(
    _In_  uuid_t                    handle,
    _In_  uuid_t                    principal,
    _In_  uuid_t                    device,
    _Out_ struct __InterruptGroup** groupOut)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    if (principal == UUID_INVALID || device == UUID_INVALID) {
        WARNING("__BeginBusGroup: group %u is named with invalid process %u or device %u",
                handle, principal, device);
        return OS_EPERMISSIONS;
    }

    if (handle == UUID_INVALID) {
        WARNING("__BeginBusGroup: device %u of process %u names no group", device, principal);
        return OS_EINVALPARAMS;
    }

    // Begin as the kernel. The bus works on the groups of other processes, and
    // the checks below compare the group with the driver that the bus names.
    status = __BeginGroup(InterruptGroupCallerKernel, handle, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    // The bus must get Principal from the message transport's verified sender.
    // It must match the process that created the group. Attachment supports
    // message interrupts and validated native fixed lines. After attachment,
    // the calling bus and device must also match the recorded IDs.
    if (group->KernelHandlers || group->Owner != principal) {
        WARNING("__BeginBusGroup: group %u was not created by process %u", handle, principal);
        status = OS_EPERMISSIONS;
    } else if (group->Kind == InterruptSourceLine) {
        WARNING("__BeginBusGroup: group %u is a legacy line, which has no bus", handle);
        status = OS_ENOTSUPPORTED;
    } else if (group->Bus.State != __InterruptBusAttachmentNone &&
               (group->Bus.BusID != InterruptCurrentOwner() ||
                group->Bus.DeviceID != device)) {
        WARNING("__BeginBusGroup: group %u is attached to device %u of bus %u, not to device %u of bus %u",
                handle, group->Bus.DeviceID, group->Bus.BusID, device, InterruptCurrentOwner());
        status = OS_EPERMISSIONS;
    } else {
        *groupOut = group;
        return OS_EOK;
    }
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupBusAttach(
    _In_ const InterruptBusAttachRequest_t* request)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    if (request->Count == 0 || request->Count > INTERRUPT_BUS_MAX_VECTORS) {
        WARNING("InterruptGroupBusAttach: invalid count %u for group %u", request->Count, request->Allocation);
        return OS_EINVALPARAMS;
    }

    if (request->Vectors == NULL) {
        WARNING("InterruptGroupBusAttach: missing vectors for group %u", request->Allocation);
        return OS_EINVALPARAMS;
    }
    
    status = __BeginBusGroup(
        request->Allocation,
        request->Principal,
        request->Device,
        &group
    );
    if (status != OS_EOK) {
        return status;
    }
    
    status = __BusAttachGroup(group, request);
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupBusStatus(
    _In_ uuid_t handle,
    _In_ uuid_t principal,
    _In_ uuid_t device)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginBusGroup(handle, principal, device, &group);
    if (status != OS_EOK) {
        return status;
    }

    // This checks the current state. The driver can disable the group again
    // after __EndGroup allows other operations to proceed.
    status = group->Bus.State == __InterruptBusAttachmentOpen &&
        atomic_load(&group->Enabled) ? OS_EOK : OS_EBUSY;
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupBusClose(
    _In_ uuid_t handle,
    _In_ uuid_t principal,
    _In_ uuid_t device)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginBusGroup(handle, principal, device, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    status = __BusCloseGroup(group, device);
    __EndGroup(group);
    return status;
}
