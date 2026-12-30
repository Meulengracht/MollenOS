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
 */

#define __TRACE

#include <os/barrier.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <os/handle.h>
#include <os/shm.h>
#include <stdlib.h>
#include <string.h>
#include "xhci.h"

#define XHCI_INPUT_CONTEXT_ENTRIES  33
#define XHCI_DEVICE_CONTEXT_ENTRIES 32

#define XHCI_CONTEXT_SLOT           1
#define XHCI_CONTEXT_EP0            2

#define XHCI_INPUT_ADD_SLOT         (1 << 0)
#define XHCI_INPUT_ADD_EP0          (1 << 1)
#define XHCI_INPUT_DROP_DCI(dci)     (1u << (dci))
#define XHCI_INPUT_ADD_DCI(dci)      (1u << (dci))
#define XHCI_SLOT_CONTEXT_ENTRIES(n) (((n) & 0x1FU) << 27)
#define XHCI_SLOT_CONTEXT_SPEED(n)   (((n) & 0xF) << 20)
#define XHCI_SLOT_CONTEXT_PORT(n)    (((n) & 0xFF) << 16)
#define XHCI_SLOT_CONTEXT_ENTRIES(n) (((n) & 0x1FU) << 27)
#define XHCI_SLOT_CONTEXT_SPEED(n)   (((n) & 0xF) << 20)
#define XHCI_EP_CONTEXT_CERR(n)      (((n) & 0x3) << 1)
#define XHCI_EP_CONTEXT_TYPE(n)      (((n) & 0x7) << 3)
#define XHCI_EP_CONTEXT_TYPE_CONTROL XHCI_EP_CONTEXT_TYPE(4)
#define XHCI_EP_CONTEXT_MPS(n)       (((n) & 0xFFFF) << 16)
#define XHCI_EP_CONTEXT_AVG_TRB(n)   ((n) & 0xFFFF)
#define XHCI_EP_CONTEXT_DCS          (1 << 0)
#define XHCI_EP_CONTEXT_INTERVAL(n)  (((n) & 0xFF) << 16)

// Max Burst Size (dword 1, bits 15:8): extra packets per service interval of
// a high-speed periodic endpoint, from bits 12:11 of wMaxPacketSize.
#define XHCI_EP_CONTEXT_MAX_BURST(n) (((n) & 0xFF) << 8)

// Max Endpoint Service Time Interval Payload: the bytes a periodic endpoint
// moves per service interval. The low 16 bits sit in dword 4 (bits 31:16),
// the high 8 bits in dword 0 (bits 31:24).
#define XHCI_EP_CONTEXT_ESIT_LO(n)   (((n) & 0xFFFF) << 16)
#define XHCI_EP_CONTEXT_ESIT_HI(n)   ((((n) >> 16) & 0xFF) << 24)

// Interval exponents (2^n microframes) for a full- or low-speed interrupt
// endpoint: 1 ms (3) to 128 ms (10), as Linux clamps them.
#define XHCI_INTERVAL_FRAME_MIN 3
#define XHCI_INTERVAL_FRAME_MAX 10

#define XHCI_EP_TYPE_ISOC_OUT 1
#define XHCI_EP_TYPE_BULK_OUT 2
#define XHCI_EP_TYPE_INT_OUT  3
#define XHCI_EP_TYPE_CONTROL  4
#define XHCI_EP_TYPE_ISOC_IN  5
#define XHCI_EP_TYPE_BULK_IN  6
#define XHCI_EP_TYPE_INT_IN   7

static oserr_t
__DestroyDevice(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device);

static void
__DetachMaybeDisable(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device);

static void
__CommandCheckTimeout(
    _In_ XhciController_t* controller);

// Whether a queued command names the device. Its completion uses the device.
static bool
__DeviceHasCommands(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device)
{
    for (unsigned int i = 0; i < XHCI_COMMAND_RING_ENTRIES; i++) {
        if (controller->Commands[i].Device == device) {
            return true;
        }
    }
    return false;
}

static void
__FinishEndpointRecovery(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    XhciDevice_t* device = endpoint->Device;

    UsbManagerWakeTransfers(&controller->Base);
    if (device != NULL && device->State == XHCI_DEVICE_DETACHING) {
        if (device->DetachPending != 0xFF && device->DetachPending > 0) {
            device->DetachPending--;
        }
        __DetachMaybeDisable(controller, device);
    }
}

static uint8_t
__SpeedId(
    _In_ enum USBSpeed speed)
{
    switch (speed) {
        case USBSPEED_LOW:        return 2;
        case USBSPEED_HIGH:       return 3;
        case USBSPEED_SUPER:      return 4;
        case USBSPEED_SUPER_PLUS: return 5;
        case USBSPEED_FULL:
        default:                   return 1;
    }
}

// The lookups skip a device whose slot is off and one whose detach was given
// up. The record of the first stays until its memory is freed, the record of
// the second until the controller is torn down. usbd may give the port and the
// USB address to a new device before that.
XhciDevice_t*
XhciDeviceGet(
    _In_ XhciController_t*   controller,
    _In_ const USBAddress_t* address)
{
    foreach(node, &controller->Devices) {
        XhciDevice_t* device = node->value;
        if (device->HubAddress == address->HubAddress &&
            device->PortAddress == address->PortAddress &&
            device->UsbAddress == address->DeviceAddress &&
            device->State != XHCI_DEVICE_RELEASE_PENDING &&
            device->State != XHCI_DEVICE_DETACH_FAILED) {
            return device;
        }
    }
    return NULL;
}

bool
XhciDeviceIsDetaching(
    _In_ const XhciDevice_t* device)
{
    return device->State == XHCI_DEVICE_DETACHING || device->State == XHCI_DEVICE_RELEASE_PENDING;
}

XhciDevice_t*
XhciDeviceGetOnPort(
    _In_ XhciController_t*   controller,
    _In_ const USBAddress_t* address)
{
    foreach(node, &controller->Devices) {
        XhciDevice_t* device = node->value;
        if (device->HubAddress == address->HubAddress &&
            device->PortAddress == address->PortAddress &&
            device->State != XHCI_DEVICE_DETACH_FAILED && !XhciDeviceIsDetaching(device)) {
            return device;
        }
    }
    return NULL;
}

// Reports the end of a detach to the request that waits for it, once.
static void
__EndDetach(
    _In_ XhciDevice_t* device,
    _In_ oserr_t       status)
{
    UsbManagerDetach_t* detach = device->Detach;

    device->Detach = NULL;
    UsbManagerDetachEnded(detach, status);
}

void
XhciDevicesFailDetaches(
    _In_ XhciController_t* controller)
{
    foreach(node, &controller->Devices) {
        __EndDetach(node->value, OS_EDEVFAULT);
    }
}

// Finds the device that has a USB address now. A device whose slot is off
// (XHCI_DEVICE_RELEASE_PENDING) is skipped as well. usbd frees the address when
// the detach has answered, and may give it to a new device while the memory of
// the old record still waits to be freed.
static XhciDevice_t*
__DeviceGetByUsbAddress(
    _In_ XhciController_t* controller,
    _In_ uint8_t           address)
{
    foreach(node, &controller->Devices) {
        XhciDevice_t* device = node->value;
        if (device->UsbAddress == address && device->State != XHCI_DEVICE_RELEASE_PENDING &&
            device->State != XHCI_DEVICE_DETACH_FAILED) {
            return device;
        }
    }
    return NULL;
}

oserr_t
XhciCommandSubmit(
    _In_ XhciController_t*    controller,
    _In_ XhciDevice_t*        device,
    _In_ XhciEndpoint_t*      endpoint,
    _In_ enum XhciCommandType type,
    _In_ XhciTrb_t*           trb)
{
    uint16_t commandIndex;
    oserr_t  oserr;

    // Only the Disable Slot of an abandoned slot has no device. A device
    // whose slot is disabled, or whose detach was given up, gets no command.
    if (controller->State != XHCI_CONTROLLER_RUNNING ||
        (device != NULL && (device->State == XHCI_DEVICE_RELEASE_PENDING ||
                            device->State == XHCI_DEVICE_DETACH_FAILED))) {
        return OS_EBUSY;
    }

    // A command queued on an empty ring becomes current now. The monitor
    // starts its count at the next tick (see CommandWatchIndex).
    if (controller->CommandRing.Used == 0) {
        controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;
    }

    oserr = XhciRingEnqueue(&controller->CommandRing, trb, &commandIndex);
    if (oserr != OS_EOK) {
        return oserr;
    }

    controller->Commands[commandIndex].Type = type;
    controller->Commands[commandIndex].Device = device;
    controller->Commands[commandIndex].Endpoint = endpoint;
    
    if (type == XHCI_COMMAND_RESET_ENDPOINT ||
        type == XHCI_COMMAND_SET_TR_DEQUEUE) {
        TRACE("XHCI command submit: type=%u index=%u control=0x%08x",
            type, (unsigned int)commandIndex, trb->Control);
    }
    
    dma_mb();
    WRITE_VOLATILE(controller->Doorbells[0], 0);

    return OS_EOK;
}

/* Endpoint reset/cancellation recovery sequence.
 *
 * Both "clear halt" (XhciEndpointReset) and "cancel a transfer"
 * (XhciEndpointCancelTransfer) converge on the same Set TR Dequeue Pointer
 * completion handler: once the endpoint is confirmed Halted/Stopped, we
 * reset our software ring bookkeeping and rebuild it from the endpoint's
 * pending transfer list, dropping cancelled transfers and requeuing the
 * rest. Splicing hardware-owned TRBs in place is avoided entirely.
 */

static void
__ResetRingOwnership(
    _In_ XhciEndpoint_t* endpoint)
{
    XhciRing_t* ring = &endpoint->TransferRing;
    uint16_t    i;
    uint32_t    invalidCycle;

    // The stopped ring may contain cancelled TRBs beyond the rebuilt tail.
    // Invalidate every old entry relative to the hardware's dequeue cycle,
    // including the portion it would reach after wrapping through the link.
    for (i = 0; i < ring->TrbCount; i++) {
        invalidCycle = i < ring->DequeueIndex ? ring->DequeueCycleState : !ring->DequeueCycleState;
        ring->Trbs[i].Parameter = 0;
        ring->Trbs[i].Status = 0;
        ring->Trbs[i].Control = invalidCycle ? XHCI_TRB_CONTROL_CYCLE : 0;
        if (i == ring->TrbCount - 1) {
            ring->Trbs[i].Parameter = ring->DeviceBase;
            ring->Trbs[i].Control |= XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_LINK) |
                XHCI_TRB_CONTROL_TOGGLE_CYCLE;
        }
    }
    memset(endpoint->TRBOwners, 0, sizeof(endpoint->TRBOwners));
    endpoint->TransferRing.EnqueueIndex = endpoint->TransferRing.DequeueIndex;
    endpoint->TransferRing.CycleState = endpoint->TransferRing.DequeueCycleState;
    endpoint->TransferRing.Used = 0;
    endpoint->CurrentTd = NULL;
}

static oserr_t
__CompletePendingDma(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    XhciTransferDescriptor_t* descriptor;
    UsbManagerTransfer_t*     transfer;
    oserr_t                   status;

    // Call only after Stop/Reset Endpoint or Disable Slot has completed.
    // Recovery owns these transfers until every mapping is CPU-owned; neither
    // stale events nor the common completion queue may rearm a partial rebuild.
    __ResetRingOwnership(endpoint);
    
    foreach(node, &endpoint->Pending) {
        descriptor = node->value;
        transfer = descriptor->Transfer;
        transfer->Dma.HardwareActive = false;
        UsbManagerForgetTransferWork(transfer);
    }

    foreach(node, &endpoint->Pending) {
        descriptor = node->value;
        status = UsbTransferDmaComplete(descriptor->Transfer, 0);
        if (status != OS_EOK) {
            controller->RecoveryPending = true;
            return status;
        }
    }
    return OS_EOK;
}

static void
__RetireTransfer(
    _In_ XhciController_t*         controller,
    _In_ XhciTransferDescriptor_t* descriptor)
{
    UsbManagerTransfer_t* transfer = descriptor->Transfer;

    XhciEndpointDequeueTransfer(descriptor->Endpoint, descriptor);
    descriptor->Endpoint = NULL;
    transfer->ResultCode = (descriptor->Flags & XHCI_TD_FLAG_CANCELLED) ?
        USBTRANSFERCODE_CANCELLED : USBTRANSFERCODE_INVALID;
    transfer->State = USBTRANSFER_STATE_CLEANUP;
    UsbManagerQueueTransferWork(&controller->Base, transfer);
}

static oserr_t
__FailAllPending(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    oserr_t status;

    endpoint->State = XHCI_ENDPOINT_RETIRE_PENDING;
    
    status = __CompletePendingDma(controller, endpoint);
    if (status != OS_EOK) {
        return status;
    }

    while (endpoint->Pending.head != NULL) {
        __RetireTransfer(controller, endpoint->Pending.head->value);
    }

    endpoint->State = XHCI_ENDPOINT_FAILED;
    __FinishEndpointRecovery(controller, endpoint);
    return OS_EOK;
}

static oserr_t
__SubmitResetEndpoint(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    XhciTrb_t trb = { 0 };
    oserr_t   oserr;

    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_RESET_ENDPOINT) |
            XHCI_TRB_CONTROL_EP_ID(endpoint->DeviceContextIndex) |
            XHCI_TRB_CONTROL_SLOT_ID(endpoint->SlotId);
    
    oserr = XhciCommandSubmit(
        controller,
        endpoint->Device,
        endpoint,
        XHCI_COMMAND_RESET_ENDPOINT,
        &trb
    );
    if (oserr != OS_EOK) {
        endpoint->State = XHCI_ENDPOINT_FAILED;
        return oserr;
    }

    endpoint->State = XHCI_ENDPOINT_RESET_PENDING;
    return OS_EOK;
}

static oserr_t
__SubmitStopEndpoint(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    XhciTrb_t trb = { 0 };
    oserr_t   oserr;

    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_STOP_ENDPOINT) |
            XHCI_TRB_CONTROL_EP_ID(endpoint->DeviceContextIndex) |
            XHCI_TRB_CONTROL_SLOT_ID(endpoint->SlotId);
    
    oserr = XhciCommandSubmit(
        controller,
        endpoint->Device,
        endpoint,
        XHCI_COMMAND_STOP_ENDPOINT,
        &trb
    );
    if (oserr != OS_EOK) {
        endpoint->State = XHCI_ENDPOINT_FAILED;
        return oserr;
    }

    endpoint->State = XHCI_ENDPOINT_STOP_PENDING;
    return OS_EOK;
}

static oserr_t
__SubmitSetTRDequeuePointer(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    XhciTrb_t trb = { 0 };
    reg64_t   dequeuePointer;
    oserr_t   oserr;

    dequeuePointer = endpoint->TransferRing.DeviceBase +
            ((reg64_t)endpoint->TransferRing.DequeueIndex * sizeof(XhciTrb_t));
    if (endpoint->TransferRing.DequeueCycleState) {
        dequeuePointer |= XHCI_TRB_PARAMETER_DCS;
    }

    trb.Parameter = dequeuePointer;
    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_SET_TR_DEQUEUE) |
            XHCI_TRB_CONTROL_EP_ID(endpoint->DeviceContextIndex) |
            XHCI_TRB_CONTROL_SLOT_ID(endpoint->SlotId);
    
    oserr = XhciCommandSubmit(
        controller,
        endpoint->Device,
        endpoint,
        XHCI_COMMAND_SET_TR_DEQUEUE,
        &trb
    );
    if (oserr != OS_EOK) {
        endpoint->State = XHCI_ENDPOINT_FAILED;
        return oserr;
    }

    endpoint->State = XHCI_ENDPOINT_DEQUEUE_PENDING;
    return OS_EOK;
}

static oserr_t
__SubmitDisableSlot(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device)
{
    XhciTrb_t trb = { 0 };

    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_DISABLE_SLOT) |
            XHCI_TRB_CONTROL_SLOT_ID(device->SlotId);
    return XhciCommandSubmit(
        controller,
        device,
        NULL,
        XHCI_COMMAND_DISABLE_SLOT,
        &trb
    );
}

static void
__DetachComplete(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device)
{
    XhciEndpoint_t* endpoint;

    // Disable Slot has completed, or the device never got a slot. Return
    // queued payloads to CPU ownership before freeing endpoint rings.
    foreach(node, &controller->XhciEndpoints) {
        endpoint = node->value;
        if (endpoint->Device == device) {
            if (__FailAllPending(controller, endpoint) != OS_EOK) {
                return;
            }
        }
    }

    // The slot is off and no transfer is on the hardware any more. Freeing the
    // rings and contexts of the driver can take more tries, and the client's
    // memory does not depend on it.
    __EndDetach(device, OS_EOK);

    if (XhciEndpointDestroyDevice(controller, device) != OS_EOK) {
        controller->RecoveryPending = true;
        return;
    }

    if (__DestroyDevice(controller, device) != OS_EOK) {
        controller->RecoveryPending = true;
    }
}

// Goes on with the detach of a device once the commands it waits for have
// completed (DetachPending is 0): queues Disable Slot for the device's slot.
// A device without a slot has nothing to disable. While its Enable Slot is
// still queued, the detach waits, and the completion of the Enable Slot
// calls this again (__ApplyEnableSlot). Once no command names the device,
// its Enable Slot failed or timed out, and the device is released at once.
static void
__DetachMaybeDisable(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device)
{
    if (device->DetachPending != 0) {
        return;
    }

    if (device->SlotId == 0) {
        if (!__DeviceHasCommands(controller, device)) {
            device->State = XHCI_DEVICE_RELEASE_PENDING;
            __DetachComplete(controller, device);
        }
        return;
    }

    // A Disable Slot that cannot be queued (for example on a full command
    // ring) is tried again on every monitor tick without a limit or a line,
    // as no command reached the controller and so no attempt is counted.
    device->DetachPending = 0xFF;
    if (__SubmitDisableSlot(controller, device) != OS_EOK) {
        device->DetachPending = 0;
        controller->RecoveryPending = true;
    }
}

// Ends the detach of a device whose Disable Slot failed
// XHCI_DISABLE_SLOT_ATTEMPTS times. The controller may still use the slot,
// so the device keeps its entry in controller->Slots, and its contexts and
// endpoint rings stay allocated until XhciDeviceDestroyAll frees them at
// controller teardown. Lookups by address skip the device from now on.
// The pending transfers of an endpoint are answered with an error when none
// of them is on the hardware, as the controller then has no TRB of theirs to
// run. An endpoint with a transfer on the hardware keeps all of its
// transfers and their buffers, as the controller may still write to them.
// They are answered when the controller is given up (__ControllerFailed) or
// torn down.
static void
__DetachGiveUp(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device,
    _In_ uint32_t          code)
{
    XhciEndpoint_t* endpoint;
    bool            onHardware;
    oserr_t         status;

    ERROR("XHCI-Failure: Disable Slot of slot %u failed %u times, the last with completion code %u. "
          "The slot and its memory stay reserved until the controller stops",
          device->SlotId, (unsigned int)device->DisableSlotFailures, code);
    device->State = XHCI_DEVICE_DETACH_FAILED;
    __EndDetach(device, OS_EDEVFAULT);

    foreach(node, &controller->XhciEndpoints) {
        endpoint = node->value;
        if (endpoint->Device != device || endpoint->Pending.head == NULL) {
            continue;
        }

        onHardware = false;
        foreach(pendingNode, &endpoint->Pending) {
            XhciTransferDescriptor_t* descriptor = pendingNode->value;
            if (descriptor->Transfer->Dma.HardwareActive) {
                onHardware = true;
            }
        }
        if (onHardware) {
            continue;
        }

        // On failure the endpoint stays RETIRE_PENDING, and the monitor
        // tries again (__CompletePendingDma set RecoveryPending).
        status = __FailAllPending(controller, endpoint);
        if (status != OS_EOK) {
            TRACE("__DetachGiveUp: endpoint %u of slot %u keeps its transfers until DMA completes: %u",
                  endpoint->DeviceContextIndex, endpoint->SlotId, status);
        }
    }
}

// Applies a failed Disable Slot. Slot Not Enabled Error never gets here: it
// means the slot is off already, which counts as success. The monitor sends
// the command again on its next tick, until it has failed
// XHCI_DISABLE_SLOT_ATTEMPTS times. No line is printed for a single failure,
// and the generic failure line of XhciCommandHandleCompletion leaves Disable
// Slot out, so a device prints one line for its Disable Slot at most: the one
// of __DetachGiveUp.
static void
__DisableSlotFailed(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device,
    _In_ uint32_t          code)
{
    device->DetachPending = 0;
    device->DisableSlotFailures++;
    if (device->DisableSlotFailures < XHCI_DISABLE_SLOT_ATTEMPTS) {
        controller->RecoveryPending = true;
        return;
    }
    __DetachGiveUp(controller, device, code);
}

/* Rebuilds the ring's software ownership state and requeues every transfer
 * still pending on the endpoint, skipping (and finalizing) any that were
 * flagged cancelled. Called once Set TR Dequeue Pointer has completed. */
static void
__RebuildAndRequeuePending(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    element_t*                node = endpoint->Pending.head;
    element_t*                next;
    XhciTransferDescriptor_t* descriptor;
    UsbManagerTransfer_t*     transfer;
    oserr_t                   status;

    endpoint->State = XHCI_ENDPOINT_REBUILD_PENDING;
    if (__CompletePendingDma(controller, endpoint) != OS_EOK) {
        return;
    }

    while (node != NULL) {
        next = node->next;
        descriptor = node->value;
        transfer = descriptor->Transfer;

        if (descriptor->Flags & XHCI_TD_FLAG_CANCELLED) {
            __RetireTransfer(controller, descriptor);
        } else {
            if (transfer->State == USBTRANSFER_STATE_STALLED) {
                __Transfer_Reset(transfer);
            }
            
            status = XhciTransferSubmit(
                controller,
                endpoint,
                transfer
            );
            if (status == OS_EINCOMPLETE) {
                // DMA contention happened before any TRBs were published.
                XhciTransferCleanup(controller, transfer);
                UsbManagerWaitTransfer(&controller->Base, transfer);
            } else if (status != OS_EOK) {
                // Hardware is stopped and this TD was not published.
                __RetireTransfer(controller, descriptor);
            }
        }
        node = next;
    }

    endpoint->State = XHCI_ENDPOINT_RUNNING;
    __FinishEndpointRecovery(controller, endpoint);
}

void
HciTimerCallback(
    _In_ UsbManagerController_t* baseController)
{
    XhciController_t* controller = (XhciController_t*)baseController;
    XhciEndpoint_t*   endpoint;
    XhciDevice_t*     device;
    element_t*        node;
    element_t*        next;

    if (controller->State != XHCI_CONTROLLER_RUNNING) {
        return;
    }

    // A command without a completion stops every command behind it, so the
    // time limit of the current command is checked first.
    __CommandCheckTimeout(controller);
    if (controller->State != XHCI_CONTROLLER_RUNNING) {
        return;
    }

    // The shared monitor provides bounded retries even on a quiet controller.
    // Healthy controllers do no list scans, allocation or DMA work here.
    if (controller->RecoveryPending) {
        controller->RecoveryPending = false;
        
        foreach(item, &controller->XhciEndpoints) {
            endpoint = item->value;
            if (endpoint->Device != NULL && endpoint->Device->State == XHCI_DEVICE_RELEASE_PENDING) {
                continue;
            }
            if (endpoint->State == XHCI_ENDPOINT_REBUILD_PENDING) {
                __RebuildAndRequeuePending(controller, endpoint);
            } else if (endpoint->State == XHCI_ENDPOINT_RETIRE_PENDING) {
                __FailAllPending(controller, endpoint);
            }
        }
        
        node = controller->Devices.head;
        while (node != NULL) {
            next = node->next;
            device = node->value;
            if (device->State == XHCI_DEVICE_RELEASE_PENDING) {
                __DetachComplete(controller, device);
            } else if (device->State == XHCI_DEVICE_DETACHING) {
                __DetachMaybeDisable(controller, device);
            }
            node = next;
        }
    }

    // CPU access or another controller may release a conflicting DMA range
    // without producing an interrupt here. Try each waiter once per timer tick.
    UsbManagerWakeTransfers(baseController);
    if (baseController->ReadyTransfers.head != NULL) {
        UsbManagerProcessTransfers(baseController);
    }
}

// Whether a queued command of the device uses its input context (Address
// Device, Configure Endpoint, the hub's Configure Endpoint). The controller
// reads the input context only when it runs the command, so a new command
// must not change it before then.
static bool
__InputContextBusy(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device)
{
    for (unsigned int i = 0; i < XHCI_COMMAND_RING_ENTRIES; i++) {
        enum XhciCommandType type = controller->Commands[i].Type;

        if (controller->Commands[i].Device == device &&
            (type == XHCI_COMMAND_ADDRESS_DEVICE || type == XHCI_COMMAND_CONFIGURE_ENDPOINT ||
             type == XHCI_COMMAND_CONFIGURE_HUB)) {
            return true;
        }
    }
    return false;
}

static void
__BuildConfigureEndpointContext(
    _In_ XhciController_t*     controller,
    _In_ XhciDevice_t*         device,
    _In_ XhciEndpoint_t*       endpoint,
    _In_ UsbManagerTransfer_t* transfer,
    _In_ bool                  reconfigure);

// Resets the data toggle (USB 2) or sequence number (USB 3) of an endpoint
// that is not halted, as Linux does in xhci_endpoint_reset: a running
// endpoint gets Stop Endpoint, then Configure Endpoint drops and adds it
// again with the context it was configured with, and the controller starts
// it again with the toggle or sequence number at 0. Both commands are queued
// together. The controller runs commands in ring order, so the endpoint has
// stopped before the Configure Endpoint runs, and the input context is built
// now, before any later command of the device can change it.
// No transfer is pending (the caller checked), so the controller has done
// every TRB up to the driver's DequeueIndex: its dequeue pointer and cycle
// state equal DequeueIndex and DequeueCycleState, which the input context
// carries, and the ring needs no change.
static oserr_t
__SubmitToggleReset(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint,
    _In_ bool              running)
{
    XhciDevice_t*        device = endpoint->Device;
    UsbManagerTransfer_t metadata = { 0 };
    XhciTrb_t            trb = { 0 };
    oserr_t              oserr;

    if (running) {
        trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_STOP_ENDPOINT) |
                XHCI_TRB_CONTROL_EP_ID(endpoint->DeviceContextIndex) |
                XHCI_TRB_CONTROL_SLOT_ID(endpoint->SlotId);
        oserr = XhciCommandSubmit(controller, device, endpoint, XHCI_COMMAND_STOP_ENDPOINT, &trb);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // The same builder as the first configuration, from the metadata it
    // recorded then.
    metadata.Type = endpoint->ConfiguredType;
    metadata.Speed = endpoint->ConfiguredSpeed;
    metadata.Direction = (endpoint->DeviceContextIndex & 1) ? USBTRANSFER_DIRECTION_IN : USBTRANSFER_DIRECTION_OUT;
    metadata.MaxPacketSize = endpoint->ConfiguredMaxPacketSize;
    metadata.TData.Periodic.Interval = endpoint->ConfiguredInterval;
    metadata.TData.Periodic.Bandwith = endpoint->ConfiguredBandwith;
    __BuildConfigureEndpointContext(controller, device, endpoint, &metadata, true);

    memset(&trb, 0, sizeof(trb));
    trb.Parameter = device->InputContextDeviceAddress;
    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_CONFIGURE_ENDPOINT) |
            ((reg32_t)device->SlotId << 24);
    oserr = XhciCommandSubmit(controller, device, endpoint, XHCI_COMMAND_CONFIGURE_ENDPOINT, &trb);
    if (oserr != OS_EOK) {
        // A queued Stop Endpoint still completes. The endpoint cannot be
        // trusted without its configuration.
        endpoint->State = XHCI_ENDPOINT_FAILED;
        return oserr;
    }
    endpoint->State = XHCI_ENDPOINT_TOGGLE_RESET_PENDING;
    return OS_EOK;
}

// Prints why a reset of an endpoint was refused, once per endpoint
// (XHCI_ENDPOINT_REPORT_RESET_REFUSED). A client may ask again after each
// failed transfer, and the line must not repeat. contextState is printed
// after the reason when it is not 0.
static void
__ReportResetRefused(
    _In_ XhciEndpoint_t* endpoint,
    _In_ const char*     reason,
    _In_ reg32_t         contextState)
{
    if (endpoint->Reports & XHCI_ENDPOINT_REPORT_RESET_REFUSED) {
        return;
    }
    endpoint->Reports |= XHCI_ENDPOINT_REPORT_RESET_REFUSED;
    if (contextState != 0) {
        WARNING("XHCI: slot %u endpoint %u: reset refused, %s %u",
                endpoint->SlotId, endpoint->DeviceContextIndex, reason, contextState);
    } else {
        WARNING("XHCI: slot %u endpoint %u: reset refused, %s",
                endpoint->SlotId, endpoint->DeviceContextIndex, reason);
    }
}

oserr_t
XhciEndpointReset(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    const reg32_t* context;
    reg32_t        contextState;

    if (endpoint->Device == NULL) {
        return OS_EINVALPARAMS;
    }
    if (XhciDeviceIsDetaching(endpoint->Device)) {
        return OS_ENOENT;
    }
    if (endpoint->State == XHCI_ENDPOINT_RESET_PENDING ||
        endpoint->State == XHCI_ENDPOINT_STOP_PENDING ||
        endpoint->State == XHCI_ENDPOINT_DEQUEUE_PENDING ||
        endpoint->State == XHCI_ENDPOINT_REBUILD_PENDING ||
        endpoint->State == XHCI_ENDPOINT_RETIRE_PENDING ||
        endpoint->State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING) {
        /* A recovery sequence is already in-flight for this endpoint. */
        return OS_EOK;
    }

    if (endpoint->State == XHCI_ENDPOINT_HALTED) {
        return __SubmitResetEndpoint(controller, endpoint);
    }

    // The endpoint is not halted. Control endpoints have no toggle to reset
    // from here, and isochronous endpoints none at all, so Linux leaves both
    // alone. An endpoint the controller has not configured yet starts with
    // its toggle at 0 when it is configured.
    if (endpoint->DeviceContextIndex == 1 || endpoint->ConfiguredType == USBTRANSFER_TYPE_ISOC ||
        endpoint->State == XHCI_ENDPOINT_UNCONFIGURED || endpoint->State == XHCI_ENDPOINT_CONFIGURE_PENDING) {
        return OS_EOK;
    }
    if (endpoint->State == XHCI_ENDPOINT_FAILED) {
        return OS_EUNKNOWN;
    }

    // OS_EINPROGRESS tells the client that the endpoint runs and has transfers
    // queued, so there is nothing to recover. A reset now would lose their
    // place on the ring. Linux refuses it the same way.
    if (endpoint->Pending.head != NULL) {
        __ReportResetRefused(endpoint, "transfers are pending on it", 0);
        return OS_EINPROGRESS;
    }
    // OS_EBUSY tells the client to try again. The reset can be done once the
    // other command has completed.
    if (__InputContextBusy(controller, endpoint->Device)) {
        __ReportResetRefused(endpoint, "another command of the device uses its input context", 0);
        return OS_EBUSY;
    }

    // The output context tells whether the controller runs the endpoint.
    // After a cancel the driver marks it running again, but the controller
    // leaves it stopped until the next doorbell, and a Stop Endpoint on a
    // stopped endpoint is refused.
    context = (const reg32_t*)(endpoint->Device->DeviceContext +
        ((size_t)endpoint->DeviceContextIndex * controller->ContextSize));
    dma_rmb();
    contextState = XHCI_EP_CONTEXT_STATE(READ_VOLATILE(context[0]));
    if (contextState == XHCI_EP_CONTEXT_STATE_HALTED) {
        return __SubmitResetEndpoint(controller, endpoint);
    }
    if (contextState != XHCI_EP_CONTEXT_STATE_RUNNING && contextState != XHCI_EP_CONTEXT_STATE_STOPPED) {
        __ReportResetRefused(endpoint, "the endpoint context is in state", contextState);
        return OS_EUNKNOWN;
    }
    return __SubmitToggleReset(controller, endpoint, contextState == XHCI_EP_CONTEXT_STATE_RUNNING);
}

oserr_t
XhciEndpointCancelTransfer(
    _In_ XhciController_t*     controller,
    _In_ XhciEndpoint_t*       endpoint,
    _In_ UsbManagerTransfer_t* transfer)
{
    XhciTransferMarkCancelled(controller, transfer);

    if (endpoint->State == XHCI_ENDPOINT_RESET_PENDING ||
        endpoint->State == XHCI_ENDPOINT_STOP_PENDING ||
        endpoint->State == XHCI_ENDPOINT_DEQUEUE_PENDING ||
        endpoint->State == XHCI_ENDPOINT_REBUILD_PENDING ||
        endpoint->State == XHCI_ENDPOINT_RETIRE_PENDING ||
        endpoint->State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING) {
        /* Endpoint is already stopping/rebuilding for a previous
         * cancellation; the CANCELLED flag will be picked up once that
         * sequence finishes. */
        return OS_EOK;
    }

    // A halted endpoint refuses Stop Endpoint (Context State Error). Reset
    // Endpoint takes it to the stopped state as well, and the same Set TR
    // Dequeue Pointer and rebuild follow. A client cancels on a halted
    // endpoint when it takes back the transfers that waited behind a stall.
    if (endpoint->State == XHCI_ENDPOINT_HALTED) {
        return __SubmitResetEndpoint(controller, endpoint);
    }
    return __SubmitStopEndpoint(controller, endpoint);
}

oserr_t
HCIEndpointReset(
    _In_ UsbManagerController_t* controllerBase,
    _In_ USBAddress_t*           address)
{
    XhciController_t* controller = (XhciController_t*)controllerBase;
    XhciEndpoint_t*   endpoint = XhciEndpointGet(controller, address);

    if (endpoint == NULL) {
        // Without the device there is nothing the client could go on with. A
        // device whose endpoint was not used yet has nothing to reset.
        return XhciDeviceGet(controller, address) == NULL ? OS_ENOENT : OS_EOK;
    }
    return XhciEndpointReset(controller, endpoint);
}

static uint8_t
__EndpointTypeValue(
    _In_ enum USBTransferType      type,
    _In_ enum USBTransferDirection direction)
{
    bool in = direction == USBTRANSFER_DIRECTION_IN;
    switch (type) {
        case USBTRANSFER_TYPE_ISOC:      return in ? XHCI_EP_TYPE_ISOC_IN : XHCI_EP_TYPE_ISOC_OUT;
        case USBTRANSFER_TYPE_BULK:      return in ? XHCI_EP_TYPE_BULK_IN : XHCI_EP_TYPE_BULK_OUT;
        case USBTRANSFER_TYPE_INTERRUPT: return in ? XHCI_EP_TYPE_INT_IN  : XHCI_EP_TYPE_INT_OUT;
        case USBTRANSFER_TYPE_CONTROL:
        default:                         return XHCI_EP_TYPE_CONTROL;
    }
}

static uint8_t
__EndpointIntervalField(
    _In_ enum USBSpeed        speed,
    _In_ enum USBTransferType type,
    _In_ uint8_t              bInterval)
{
    uint32_t frames;
    uint8_t  exponent;

    if (type == USBTRANSFER_TYPE_CONTROL || type == USBTRANSFER_TYPE_BULK || bInterval == 0) {
        return 0;
    }
    if (speed == USBSPEED_HIGH || speed == USBSPEED_SUPER || speed == USBSPEED_SUPER_PLUS) {
        /* bInterval already encodes 2^(bInterval-1) * 125us units. */
        return (uint8_t)(bInterval - 1);
    }

    // A full-speed isochronous bInterval is an exponent of 1 ms frames
    // (2^(bInterval-1) frames). One frame is 2^3 microframes.
    if (type == USBTRANSFER_TYPE_ISOC) {
        if (bInterval > 16) {
            bInterval = 16;
        }
        return (uint8_t)(bInterval - 1 + 3);
    }

    // A low- or full-speed interrupt bInterval counts 1 ms frames. The
    // controller takes a power of two of 125 us. Round down, as Linux does
    // (xhci_parse_frame_interval), so the endpoint is never polled less often
    // than the device asks, and keep the result between 1 ms and 128 ms.
    frames = (uint32_t)bInterval * 8;
    exponent = 0;
    while (((uint32_t)2 << exponent) <= frames) {
        exponent++;
    }
    if (exponent < XHCI_INTERVAL_FRAME_MIN) {
        exponent = XHCI_INTERVAL_FRAME_MIN;
    }
    if (exponent > XHCI_INTERVAL_FRAME_MAX) {
        exponent = XHCI_INTERVAL_FRAME_MAX;
    }
    return exponent;
}

static void
__BuildEndpointContext(
    _In_  XhciEndpoint_t*       endpoint,
    _In_  UsbManagerTransfer_t* transfer,
    _Out_ reg32_t*              epContext)
{
    uint8_t  typeValue = __EndpointTypeValue(transfer->Type, transfer->Direction);
    bool     periodic = transfer->Type == USBTRANSFER_TYPE_INTERRUPT || transfer->Type == USBTRANSFER_TYPE_ISOC;
    uint32_t maxBurst = 0;
    uint32_t esitPayload = 0;
    uint32_t averageTrb;

    // A high-speed periodic endpoint may move up to three packets per
    // microframe (Bandwith holds the extra ones). The controller must know the
    // bytes per service interval of every periodic endpoint to reserve the bus
    // time (xHCI 6.2.3.8). Linux sets the same in xhci_endpoint_init.
    if (periodic) {
        if (transfer->Speed == USBSPEED_HIGH) {
            maxBurst = transfer->TData.Periodic.Bandwith;
        }
        esitPayload = (uint32_t)transfer->MaxPacketSize * (transfer->TData.Periodic.Bandwith + 1);
    } else if (transfer->Type == USBTRANSFER_TYPE_BULK && transfer->Speed >= USBSPEED_SUPER) {
        // A SuperSpeed bulk endpoint may move several packets in one burst.
        // The count comes from the endpoint companion descriptor, which only
        // the client of a pipe passes on. Linux sets the same field
        // (xhci_get_endpoint_max_burst).
        maxBurst = transfer->MaxBurst;
    }

    epContext[0] = XHCI_EP_CONTEXT_INTERVAL(
            __EndpointIntervalField(transfer->Speed, transfer->Type, transfer->TData.Periodic.Interval)) |
            XHCI_EP_CONTEXT_ESIT_HI(esitPayload);
    epContext[1] = XHCI_EP_CONTEXT_CERR(3) | XHCI_EP_CONTEXT_TYPE(typeValue) |
            XHCI_EP_CONTEXT_MAX_BURST(maxBurst) | XHCI_EP_CONTEXT_MPS(transfer->MaxPacketSize);
    *((reg64_t*)&epContext[2]) = endpoint->TransferRing.DeviceBase +
            (endpoint->TransferRing.DequeueIndex * sizeof(XhciTrb_t));
    if (endpoint->TransferRing.DequeueCycleState) {
        *((reg64_t*)&epContext[2]) |= XHCI_EP_CONTEXT_DCS;
    }

    // A periodic endpoint moves about one service interval per TRB. The
    // average TRB length field holds at most 65535.
    if (periodic && esitPayload != 0) {
        averageTrb = esitPayload > 0xFFFF ? 0xFFFF : esitPayload;
    } else {
        averageTrb = transfer->MaxPacketSize ? transfer->MaxPacketSize : 8;
    }
    epContext[4] = XHCI_EP_CONTEXT_ESIT_LO(esitPayload) | XHCI_EP_CONTEXT_AVG_TRB(averageTrb);
}

static void
__BuildConfigureEndpointContext(
    _In_ XhciController_t*     controller,
    _In_ XhciDevice_t*         device,
    _In_ XhciEndpoint_t*       endpoint,
    _In_ UsbManagerTransfer_t* transfer,
    _In_ bool                  reconfigure)
{
    reg32_t* inputControl;
    reg32_t* slotContext;
    reg32_t* endpointContext;
    uint8_t  dci = endpoint->DeviceContextIndex;

    memset(device->InputContext, 0, XHCI_INPUT_CONTEXT_ENTRIES * controller->ContextSize);
    inputControl = (reg32_t*)device->InputContext;
    slotContext = (reg32_t*)(device->InputContext + (XHCI_CONTEXT_SLOT * controller->ContextSize));
    endpointContext = (reg32_t*)(device->InputContext + ((dci + 1) * controller->ContextSize));

    if (dci > device->ContextEntries) {
        device->ContextEntries = dci;
    }

    inputControl[1] = XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_DCI(dci);
    if (reconfigure) {
        inputControl[0] = XHCI_INPUT_DROP_DCI(dci);
    }

    // Keep routing, speed, hub and translator fields from the controller context.
    dma_rmb();
    memcpy(slotContext, device->DeviceContext, controller->ContextSize);
    slotContext[0] &= ~XHCI_SLOT_CONTEXT_ENTRIES(0x1FU);
    slotContext[0] |= XHCI_SLOT_CONTEXT_ENTRIES(device->ContextEntries);
    slotContext[3] = 0;

    __BuildEndpointContext(endpoint, transfer, endpointContext);
    dma_mb();

    endpoint->ConfiguredMaxPacketSize = transfer->MaxPacketSize;
    endpoint->ConfiguredInterval = transfer->TData.Periodic.Interval;
    endpoint->ConfiguredType = transfer->Type;
    endpoint->ConfiguredSpeed = transfer->Speed;
    endpoint->ConfiguredBandwith = (uint8_t)transfer->TData.Periodic.Bandwith;
}

static void
__BuildAddressContext(
    _In_ XhciController_t*     controller,
    _In_ XhciDevice_t*         device,
    _In_ UsbManagerTransfer_t* transfer)
{
    reg32_t* inputControl;
    reg32_t* slotContext;
    reg32_t* endpointContext;
    XhciDevice_t* ttHub;
    XhciDevice_t* ttChild;

    memset(device->InputContext, 0, XHCI_INPUT_CONTEXT_ENTRIES * controller->ContextSize);
    inputControl = (reg32_t*)device->InputContext;
    slotContext = (reg32_t*)(device->InputContext + (XHCI_CONTEXT_SLOT * controller->ContextSize));
    endpointContext = (reg32_t*)(device->InputContext + (XHCI_CONTEXT_EP0 * controller->ContextSize));

    device->ContextEntries = 1;
    inputControl[1] = XHCI_INPUT_ADD_SLOT | XHCI_INPUT_ADD_EP0;
    slotContext[0] = XHCI_SLOT_CONTEXT_ENTRIES(device->ContextEntries) |
            XHCI_SLOT_CONTEXT_SPEED(__SpeedId(transfer->Speed)) | device->RouteString;
    slotContext[1] = XHCI_SLOT_CONTEXT_PORT(device->RootPort);
    if (device->Parent != NULL &&
        (transfer->Speed == USBSPEED_LOW || transfer->Speed == USBSPEED_FULL)) {
        ttHub = device->Parent;
        ttChild = device;
        while (ttHub->Parent != NULL && ttHub->Speed != USBSPEED_HIGH) {
            ttChild = ttHub;
            ttHub = ttHub->Parent;
        }
        if (ttHub->Speed == USBSPEED_HIGH) {
            // The translator belongs to the upstream high-speed hub. Its port is
            // the next branch toward this device, not necessarily the leaf port.
            slotContext[2] = XHCI_SLOT_CONTEXT_TT_HUB(ttHub->SlotId) |
                    XHCI_SLOT_CONTEXT_TT_PORT(ttChild->PortAddress);
        }
    }

    endpointContext[1] = XHCI_EP_CONTEXT_CERR(3) | XHCI_EP_CONTEXT_TYPE_CONTROL |
            XHCI_EP_CONTEXT_MPS(transfer->MaxPacketSize);
    *((reg64_t*)&endpointContext[2]) = device->DefaultEndpoint->TransferRing.DeviceBase +
            (device->DefaultEndpoint->TransferRing.DequeueIndex * sizeof(XhciTrb_t));
    if (device->DefaultEndpoint->TransferRing.DequeueCycleState) {
        *((reg64_t*)&endpointContext[2]) |= XHCI_EP_CONTEXT_DCS;
    }
    endpointContext[4] = XHCI_EP_CONTEXT_AVG_TRB(8);
    dma_mb();
}

static oserr_t
__SubmitAddressDevice(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device,
    _In_ bool              blockSetAddress)
{
    XhciTrb_t trb = { 0 };

    trb.Parameter = device->InputContextDeviceAddress;
    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_ADDRESS_DEVICE) |
            ((reg32_t)device->SlotId << 24);
    if (blockSetAddress) {
        trb.Control |= XHCI_TRB_ADDRESS_BSR;
    }

    return XhciCommandSubmit(
        controller,
        device,
        NULL,
        XHCI_COMMAND_ADDRESS_DEVICE,
        &trb
    );
}

oserr_t
XhciDeviceConfigureEndpoint(
    _In_ XhciController_t*     controller,
    _In_ XhciDevice_t*         device,
    _In_ XhciEndpoint_t*       endpoint,
    _In_ UsbManagerTransfer_t* transfer)
{
    XhciTrb_t trb = { 0 };
    bool      reconfigure = endpoint->State != XHCI_ENDPOINT_UNCONFIGURED;
    oserr_t   oserr;

    if (device->HubConfiguration.Pending) {
        return OS_EINCOMPLETE;
    }

    if (device->State != XHCI_DEVICE_ADDRESSED) {
        return OS_EBUSY;
    }

    // The controller has not read the input context of a queued command of
    // this device yet. The transfer waits, and command completions wake it.
    if (__InputContextBusy(controller, device)) {
        return OS_EINCOMPLETE;
    }

    __BuildConfigureEndpointContext(controller, device, endpoint, transfer, reconfigure);

    trb.Parameter = device->InputContextDeviceAddress;
    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_CONFIGURE_ENDPOINT) |
            ((reg32_t)device->SlotId << 24);

    oserr = XhciCommandSubmit(
        controller,
        device,
        endpoint,
        XHCI_COMMAND_CONFIGURE_ENDPOINT,
        &trb
    );
    if (oserr != OS_EOK) {
        endpoint->State = XHCI_ENDPOINT_FAILED;
        return oserr;
    }

    endpoint->State = XHCI_ENDPOINT_CONFIGURE_PENDING;
    return OS_EINCOMPLETE;
}

oserr_t
XhciDeviceEnsure(
    _In_  XhciController_t*     controller,
    _In_  UsbManagerTransfer_t* transfer,
    _In_  XhciEndpoint_t*       endpoint,
    _Out_ XhciDevice_t**        deviceOut)
{
    XhciDevice_t* device = XhciDeviceGet(controller, &transfer->Address);
    XhciTrb_t     trb = { 0 };
    oserr_t       oserr;
    unsigned int  routePort;

    if (device != NULL) {
        endpoint->Device = device;
        endpoint->SlotId = device->SlotId;
        device->Endpoints[endpoint->DeviceContextIndex] = endpoint;
        
        *deviceOut = device;
        
        if (XhciDeviceIsDetaching(device)) {
            return OS_ENOENT;
        }
        
        if (device->State == XHCI_DEVICE_FAILED) {
            return OS_EUNKNOWN;
        }
        
        if (device->HubConfiguration.Pending) {
            return OS_EINCOMPLETE;
        }
        return (device->State == XHCI_DEVICE_DEFAULT || device->State == XHCI_DEVICE_ADDRESSED) ?
                OS_EOK : OS_EINCOMPLETE;
    }

    device = calloc(1, sizeof(XhciDevice_t));
    if (device == NULL) {
        return OS_EOOM;
    }

    device->HubAddress = transfer->Address.HubAddress;
    device->PortAddress = transfer->Address.PortAddress;
    device->Speed = transfer->Speed;
    
    // Address zero identifies the root hub, even while another root device
    // has not yet received its USB address.
    if (device->HubAddress != 0) {
        device->Parent = __DeviceGetByUsbAddress(controller, device->HubAddress);
    }

    if (device->Parent != NULL) {
        if (device->PortAddress == 0) {
            free(device);
            return OS_EINVALPARAMS;
        }

        device->RootPort = device->Parent->RootPort;
        device->Depth = device->Parent->Depth + 1;
        if (device->Depth > 5) {
            free(device);
            return OS_EINVALPARAMS;
        }

        // Each tier consumes one nibble, starting with the least significant.
        // External hubs already report one-based ports; xHCI saturates above 15.
        routePort = device->PortAddress;
        if (routePort > 15) {
            routePort = 15;
        }

        device->RouteString = device->Parent->RouteString |
                ((uint32_t)routePort << ((device->Depth - 1) * 4));
    } else {
        if (device->HubAddress != 0 || device->PortAddress >= controller->Base.PortCount) {
            free(device);
            return OS_EINVALPARAMS;
        }

        device->RootPort = device->PortAddress + 1;
        // The root port has its own slot-context field. Route nibbles only
        // describe downstream hub ports; a directly attached device has none.
        device->RouteString = 0;
    }

    device->DefaultEndpoint = endpoint;
    device->InitTransfer = transfer;
    device->State = XHCI_DEVICE_ENABLE_PENDING;
    endpoint->Device = device;
    device->Endpoints[endpoint->DeviceContextIndex] = endpoint;
    
    ELEMENT_INIT(&device->Header, (uintptr_t)transfer->Address.PortAddress, device);

    list_append(&controller->Devices, &device->Header);
    oserr = XhciDmaAllocate(
        controller->Base.DmaContext,
        XHCI_INPUT_CONTEXT_ENTRIES * controller->ContextSize,
        &device->InputContextDMA,
        &device->InputContextDeviceAddress,
        (void**)&device->InputContext
    );
    if (oserr != OS_EOK) {
        device->State = XHCI_DEVICE_FAILED;
        device->InitTransfer = NULL;
        return oserr;
    }

    oserr = XhciDmaAllocate(
        controller->Base.DmaContext,
        XHCI_DEVICE_CONTEXT_ENTRIES * controller->ContextSize,
        &device->DeviceContextDMA,
        &device->DeviceContextDeviceAddress,
        (void**)&device->DeviceContext
    );
    if (oserr != OS_EOK) {
        device->State = XHCI_DEVICE_FAILED;
        device->InitTransfer = NULL;
        return oserr;
    }

    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_ENABLE_SLOT);
    oserr = XhciCommandSubmit(
        controller,
        device,
        NULL,
        XHCI_COMMAND_ENABLE_SLOT,
        &trb
    );
    if (oserr != OS_EOK) {
        device->State = XHCI_DEVICE_FAILED;
        device->InitTransfer = NULL;
        return oserr;
    }

    *deviceOut = device;
    return OS_EINCOMPLETE;
}

oserr_t
XhciDeviceSetAddress(
    _In_ XhciController_t*     controller,
    _In_ XhciDevice_t*         device,
    _In_ UsbManagerTransfer_t* transfer)
{
    oserr_t oserr;

    if (device->State == XHCI_DEVICE_ADDRESS_PENDING) {
        return OS_EINCOMPLETE;
    }
    if (device->State != XHCI_DEVICE_DEFAULT) {
        return OS_EINVALPARAMS;
    }

    // The device is known by its new address when the command has completed.
    // Until then usbd still names it with address 0, also when it repeats the
    // request.
    device->AddressTransfer = transfer;
    device->State = XHCI_DEVICE_ADDRESS_PENDING;
    __BuildAddressContext(controller, device, transfer);
    oserr = __SubmitAddressDevice(controller, device, false);
    if (oserr != OS_EOK) {
        device->State = XHCI_DEVICE_FAILED;
        device->AddressTransfer = NULL;
    }
    return oserr == OS_EOK ? OS_EINCOMPLETE : oserr;
}

// Answers a setup transfer of a device with an error and clears the
// device's pointer to it. setupTransfer is &device->InitTransfer (the first
// transfer, which waits for Enable Slot and Address Device) or
// &device->AddressTransfer (the SET_ADDRESS request, which waits for Address
// Device). Neither is on a transfer ring, so the controller does not use its
// buffer. Nothing is done when the pointer is NULL.
static void
__AnswerSetupTransfer(
    _In_    XhciController_t*      controller,
    _InOut_ UsbManagerTransfer_t** setupTransfer)
{
    UsbManagerTransfer_t* transfer = *setupTransfer;

    if (transfer == NULL) {
        return;
    }
    transfer->ResultCode = USBTRANSFERCODE_INVALID;
    transfer->State = USBTRANSFER_STATE_CLEANUP;
    UsbManagerQueueTransferWork(&controller->Base, transfer);
    *setupTransfer = NULL;
}

oserr_t
HCIDeviceDetach(
    _In_ UsbManagerController_t* controllerBase,
    _In_ USBAddress_t*           address,
    _In_ UsbManagerDetach_t*     detach)
{
    XhciController_t* controller = (XhciController_t*)controllerBase;
    XhciDevice_t* device = XhciDeviceGet(controller, address);
    USBPortDescriptor_t port = { 0 };
    bool portUsable;

    // usbd detaches with address 0 when the enumeration failed before it had
    // an answer to SET_ADDRESS. The controller may have addressed the device
    // all the same, and then the device on the port is meant.
    if (device == NULL && address->DeviceAddress == 0) {
        device = XhciDeviceGetOnPort(controller, address);
    }
    if (device == NULL) {
        return OS_ENOENT;
    }
    if (XhciDeviceIsDetaching(device)) {
        controller->RecoveryPending = true;
        return OS_EBUSY;
    }

    // A controller that has failed or is being stopped runs no command, so
    // the slot cannot be disabled and nothing would end the detach. The
    // device stays until the controller is torn down.
    if (controller->State != XHCI_CONTROLLER_RUNNING) {
        return OS_EDEVFAULT;
    }

    // The setup transfers are answered now. The completion of their command
    // no longer looks at them, as the device stays DETACHING. A first
    // transfer left waiting would also be woken, refused for the detaching
    // device and freed by the manager while the device still pointed at it.
    device->State = XHCI_DEVICE_DETACHING;
    device->Detach = detach;
    __AnswerSetupTransfer(controller, &device->InitTransfer);
    __AnswerSetupTransfer(controller, &device->AddressTransfer);

    // A device without a slot has no endpoint the controller knows, so no
    // endpoint is stopped. Its Enable Slot may still be queued.
    // HCIPortStatus leaves port untouched for a port the controller does not
    // have, so such a port reads as not connected.
    portUsable = false;
    if (device->RootPort != 0 && device->SlotId != 0) {
        HCIPortStatus(&controller->Base, device->RootPort - 1, &port);
        portUsable = port.Connected && port.Enabled;
    }

    foreach(node, &controller->XhciEndpoints) {
        XhciEndpoint_t* endpoint = node->value;
        if (endpoint->Device != device) {
            continue;
        }
        foreach(transferNode, &endpoint->Pending) {
            XhciTransferDescriptor_t* descriptor = transferNode->value;
            descriptor->Flags |= XHCI_TD_FLAG_CANCELLED;
        }
        switch (endpoint->State) {
            case XHCI_ENDPOINT_RESET_PENDING:
            case XHCI_ENDPOINT_STOP_PENDING:
            case XHCI_ENDPOINT_DEQUEUE_PENDING:
            case XHCI_ENDPOINT_REBUILD_PENDING:
            case XHCI_ENDPOINT_RETIRE_PENDING:
            case XHCI_ENDPOINT_TOGGLE_RESET_PENDING:
                // The existing recovery command still uses this device without owning it.
                device->DetachPending++;
                continue;
            default:
                break;
        }
        if (portUsable && (endpoint->State == XHCI_ENDPOINT_RUNNING ||
            endpoint->State == XHCI_ENDPOINT_HALTED)) {
            if (__SubmitStopEndpoint(controller, endpoint) == OS_EOK) {
                device->DetachPending++;
            }
        }
    }

    __DetachMaybeDisable(controller, device);
    return OS_EOK;
}

// Applies the result of Enable Slot. A slot ID of 0, one above the
// controller's slot count or one that another device holds is no usable
// slot, and is treated as a failure. The device then keeps SlotId 0, so a
// later detach never disables a slot that is not its own.
// A detach that came while the command was queued is held until now
// (__DetachMaybeDisable). Without a slot the device is released at once.
// With a slot, the slot is recorded so it can be disabled, no Address Device
// is sent, and Disable Slot is queued. Linux does the same in xhci_alloc_dev:
// it waits for Enable Slot, and when the setup after a successful Enable
// Slot fails, it disables the slot and frees it.
static void
__ApplyEnableSlot(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device,
    _In_ uint32_t          code,
    _In_ uint8_t           slotId)
{
    if (code != XHCI_TRB_COMPLETION_SUCCESS || slotId == 0 || slotId > controller->SlotCount ||
        controller->Slots[slotId] != NULL) {
        if (device->State == XHCI_DEVICE_DETACHING) {
            __DetachMaybeDisable(controller, device);
            return;
        }
        device->State = XHCI_DEVICE_FAILED;
        __AnswerSetupTransfer(controller, &device->InitTransfer);
        return;
    }

    controller->Slots[slotId] = device;
    device->SlotId = slotId;
    device->DefaultEndpoint->SlotId = slotId;
    if (device->State == XHCI_DEVICE_DETACHING) {
        __DetachMaybeDisable(controller, device);
        return;
    }

    controller->DCBaa[slotId] = device->DeviceContextDeviceAddress;
    __BuildAddressContext(controller, device, device->InitTransfer);
    device->State = XHCI_DEVICE_DEFAULT_PENDING;
    if (__SubmitAddressDevice(controller, device, true) != OS_EOK) {
        device->State = XHCI_DEVICE_FAILED;
        __AnswerSetupTransfer(controller, &device->InitTransfer);
    }
}

// Applies the result of a command: code is its completion code, and slotId
// the slot an Enable Slot command was given. A failure is applied the same
// way whether the controller reported it or the command timed out (code
// Command Aborted). The caller has taken the command out of the command
// table first, so __DeviceHasCommands and __InputContextBusy only count the
// device's other commands. The caller logs the failure.
// A device that is detaching, or whose slot was disabled, keeps its state:
// only the detach moves it on.
static void
__CommandApply(
    _In_ XhciController_t* controller,
    _In_ XhciCommand_t*    command,
    _In_ uint32_t          code,
    _In_ uint8_t           slotId)
{
    XhciDevice_t* device = command->Device;
    uint8_t       address;

    if (command->Type == XHCI_COMMAND_CONFIGURE_HUB) {
        XhciHubConfigurationComplete(controller, device, code);
        return;
    }
    if (command->Type == XHCI_COMMAND_ENABLE_SLOT) {
        __ApplyEnableSlot(controller, device, code, slotId);
        return;
    }

    // Slot Not Enabled Error on Disable Slot means the slot is off already,
    // which is what the detach wants.
    if (command->Type == XHCI_COMMAND_DISABLE_SLOT && code == XHCI_TRB_COMPLETION_SLOT_NOT_ENABLED) {
        code = XHCI_TRB_COMPLETION_SUCCESS;
    }

    // The reset of an endpoint that is not halted submits its Stop Endpoint
    // and its Configure Endpoint together. The Stop only has to have run:
    // Context State Error means the endpoint had stopped already. The result
    // of the reset is the result of the Configure Endpoint.
    if (command->Type == XHCI_COMMAND_STOP_ENDPOINT && command->Endpoint != NULL &&
        command->Endpoint->State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING &&
        (code == XHCI_TRB_COMPLETION_SUCCESS || code == XHCI_TRB_COMPLETION_CONTEXT_STATE_ERROR)) {
        return;
    }

    if (code != XHCI_TRB_COMPLETION_SUCCESS) {
        if (command->Type == XHCI_COMMAND_DISABLE_SLOT) {
            __DisableSlotFailed(controller, device, code);
            return;
        } else if (command->Type == XHCI_COMMAND_CONFIGURE_ENDPOINT) {
            /* Endpoint-scoped failure; other endpoints/EP0 on the device are unaffected. */
            if (command->Endpoint != NULL) {
                enum XhciEndpointState previous = command->Endpoint->State;

                command->Endpoint->State = XHCI_ENDPOINT_FAILED;
                // A reset ends here too, so its waiters and a detach go on.
                if (previous == XHCI_ENDPOINT_TOGGLE_RESET_PENDING) {
                    __FinishEndpointRecovery(controller, command->Endpoint);
                }
            }
        } else if (command->Type == XHCI_COMMAND_RESET_ENDPOINT ||
                   command->Type == XHCI_COMMAND_STOP_ENDPOINT ||
                   command->Type == XHCI_COMMAND_SET_TR_DEQUEUE) {
            // The endpoint is marked FAILED and gets no new transfers. Its
            // pending transfers stay on it with their DMA mappings, as the
            // controller may still own their TRBs. They are answered when
            // the slot is disabled (__DetachComplete), when a detach that
            // gave up finds none of them on the hardware (__DetachGiveUp),
            // or when the controller is given up (__ControllerFailed) or
            // torn down.
            if (command->Endpoint != NULL) {
                command->Endpoint->State = XHCI_ENDPOINT_FAILED;
                if (device->State == XHCI_DEVICE_DETACHING) {
                    if (device->DetachPending != 0xFF && device->DetachPending > 0) {
                        device->DetachPending--;
                    }
                    __DetachMaybeDisable(controller, device);
                }
            }
        } else if (device->State == XHCI_DEVICE_DEFAULT_PENDING || device->State == XHCI_DEVICE_ADDRESS_PENDING) {
            // Address Device. A device that is detaching is left alone: it
            // answered its setup transfers at the detach, and the detach
            // queues its Disable Slot.
            device->State = XHCI_DEVICE_FAILED;
            __AnswerSetupTransfer(controller, &device->AddressTransfer);
            __AnswerSetupTransfer(controller, &device->InitTransfer);
        }
    } else if (command->Type == XHCI_COMMAND_CONFIGURE_ENDPOINT) {
        // After a drop and add the controller runs the endpoint from the TR
        // dequeue pointer of the input context, with its data toggle or
        // sequence number at 0. That pointer is the driver's own dequeue
        // position, so the ring needs no change (see __SubmitToggleReset).
        if (command->Endpoint != NULL && command->Endpoint->State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING) {
            command->Endpoint->State = XHCI_ENDPOINT_RUNNING;
            __FinishEndpointRecovery(controller, command->Endpoint);
        } else if (command->Endpoint != NULL) {
            command->Endpoint->State = XHCI_ENDPOINT_RUNNING;
        }
    } else if (command->Type == XHCI_COMMAND_RESET_ENDPOINT || command->Type == XHCI_COMMAND_STOP_ENDPOINT) {
        /* Endpoint is now Stopped; realign the ring dequeue pointer before
         * rebuilding software state and requeuing pending transfers. */
        if (command->Endpoint != NULL && __SubmitSetTRDequeuePointer(controller, command->Endpoint) != OS_EOK) {
            __FailAllPending(controller, command->Endpoint);
        }
    } else if (command->Type == XHCI_COMMAND_SET_TR_DEQUEUE) {
        if (command->Endpoint != NULL) {
            __RebuildAndRequeuePending(controller, command->Endpoint);
        }
    } else if (command->Type == XHCI_COMMAND_DISABLE_SLOT) {
        device->State = XHCI_DEVICE_RELEASE_PENDING;
        // Clear hardware identity once, before any retry can overlap slot reuse.
        if (controller->Slots[device->SlotId] == device) {
            controller->DCBaa[device->SlotId] = 0;
            controller->Slots[device->SlotId] = NULL;
        }
        __DetachComplete(controller, device);
    } else if (command->Type == XHCI_COMMAND_ADDRESS_DEVICE) {
        if (device->State == XHCI_DEVICE_DEFAULT_PENDING) {
            device->State = XHCI_DEVICE_DEFAULT;
            device->InitTransfer = NULL;
        } else if (device->State == XHCI_DEVICE_ADDRESS_PENDING) {
            device->State = XHCI_DEVICE_ADDRESSED;
            if (XhciTransferIsSetAddress(device->AddressTransfer, &address)) {
                device->UsbAddress = address;
            }
            XhciTransferCompleteSoftware(controller, device->AddressTransfer);
            device->AddressTransfer = NULL;
        }
    }

}

// Names of the command types, in the order of enum XhciCommandType.
static const char* g_commandNames[] = {
    "none", "Enable Slot", "Address Device", "Configure Endpoint", "Configure Endpoint (hub)",
    "Reset Endpoint", "Stop Endpoint", "Set TR Dequeue Pointer", "Disable Slot", "aborted command",
    "Disable Slot (abandoned slot)"
};

// Frees the ring entry of the command at the ring's DequeueIndex. The
// controller completes commands in ring order, so a completion always frees
// the oldest entry.
static void
__CommandRelease(
    _In_ XhciController_t* controller,
    _In_ XhciCommand_t*    command)
{
    memset(command, 0, sizeof(XhciCommand_t));
    XhciRingRelease(&controller->CommandRing, 1);
    UsbManagerWakeTransfers(&controller->Base);
}

// The ring index of the TRB an event points at, or XHCI_COMMAND_INDEX_NONE
// when the pointer is not a TRB of the command ring. The Link TRB, the last
// TRB of the ring, gives its own index (TrbCount - 1).
static uint16_t
__CommandIndex(
    _In_ XhciController_t* controller,
    _In_ uint64_t          address)
{
    uint64_t offset;
    uint64_t index;

    if (address < controller->CommandRing.DeviceBase) {
        return XHCI_COMMAND_INDEX_NONE;
    }
    offset = address - controller->CommandRing.DeviceBase;
    if ((offset % sizeof(XhciTrb_t)) != 0) {
        return XHCI_COMMAND_INDEX_NONE;
    }

    // Past the Link TRB the pointer is outside the ring.
    index = offset / sizeof(XhciTrb_t);
    if (index >= controller->CommandRing.TrbCount) {
        return XHCI_COMMAND_INDEX_NONE;
    }
    return (uint16_t)index;
}

// Frees the entries of aborted commands that come before index. The
// controller passed them without a completion of their own: it stopped past
// them, or the ring started again past them. With XHCI_COMMAND_INDEX_NONE
// nothing is freed.
static void
__CommandReleaseSkipped(
    _In_ XhciController_t* controller,
    _In_ uint16_t          index)
{
    XhciCommand_t* command;

    if (index == XHCI_COMMAND_INDEX_NONE) {
        return;
    }
    while (controller->CommandRing.Used != 0 && controller->CommandRing.DequeueIndex != index) {
        command = &controller->Commands[controller->CommandRing.DequeueIndex];
        if (command->Type != XHCI_COMMAND_TIMED_OUT) {
            break;
        }
        __CommandRelease(controller, command);
    }
}

// Handles the Command Ring Stopped event after an abort. Its pointer is the
// controller's dequeue pointer (xHCI 4.6.1.2): the command it would run next,
// which can be the Link TRB, and some controllers (QEMU's among them) send 0.
// An aborted command before that index was passed without its own completion,
// so its entry is freed here. The doorbell then starts the ring again for the
// commands behind it: the controller resumes at its dequeue pointer, where an
// aborted command that did not run is now a No Op, which completes at once.
static void
__CommandRingStopped(
    _In_ XhciController_t* controller,
    _In_ uint64_t          address)
{
    uint16_t stoppedIndex = __CommandIndex(controller, address);

    // Past the Link TRB the controller goes on at the ring's first entry.
    if (stoppedIndex == controller->CommandRing.TrbCount - 1) {
        stoppedIndex = 0;
    }
    __CommandReleaseSkipped(controller, stoppedIndex);
    if (controller->CommandRing.Used != 0) {
        dma_mb();
        WRITE_VOLATILE(controller->Doorbells[0], 0);
    }
}

// Queues Disable Slot for a slot that a timed-out Enable Slot enabled after
// all. The driver told the waiter of the Enable Slot that it failed, so
// nothing uses the slot, and it is given back to the controller.
static void
__DisableAbandonedSlot(
    _In_ XhciController_t* controller,
    _In_ uint8_t           slotId)
{
    XhciTrb_t trb = { 0 };
    oserr_t   oserr;

    trb.Control = XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_DISABLE_SLOT) | XHCI_TRB_CONTROL_SLOT_ID(slotId);
    oserr = XhciCommandSubmit(controller, NULL, NULL, XHCI_COMMAND_DISABLE_ABANDONED_SLOT, &trb);
    if (oserr != OS_EOK) {
        TRACE("__DisableAbandonedSlot: slot %u stays enabled, the command was not queued: %u", slotId, oserr);
    }
}

void
XhciCommandHandleCompletion(
    _In_ XhciController_t* controller,
    _In_ XhciTrb_t*        eventTrb)
{
    uint16_t       commandIndex;
    XhciCommand_t* command;
    XhciCommand_t  completed;
    uint32_t       code = XHCI_TRB_COMPLETION_CODE(eventTrb->Status);
    uint8_t        slotId = (uint8_t)XHCI_TRB_SLOT_ID(eventTrb->Control);

    // Command Ring Stopped names where the ring stopped, which need not be a
    // command, and completes no command of its own. It is handled before the
    // pointer is checked as a command.
    if (code == XHCI_TRB_COMPLETION_COMMAND_RING_STOPPED) {
        __CommandRingStopped(controller, eventTrb->Parameter);
        return;
    }

    // A completion names a command TRB. The Link TRB is none.
    commandIndex = __CommandIndex(controller, eventTrb->Parameter);
    if (commandIndex == XHCI_COMMAND_INDEX_NONE || commandIndex == controller->CommandRing.TrbCount - 1) {
        return;
    }

    // Aborted commands that the controller passed without a completion come
    // before this one in the ring.
    __CommandReleaseSkipped(controller, commandIndex);
    command = &controller->Commands[commandIndex];

    // The controller has finished the TRB of a command that timed out. Its
    // waiter was told when the command timed out, so only the entry is freed.
    // An Enable Slot can still have run just before the abort: its Success
    // carries a slot ID, while a No Op's Success carries 0. That slot is given
    // back, as Linux would apply the late completion (handle_cmd_completion).
    if (command->Type == XHCI_COMMAND_TIMED_OUT) {
        bool lostSlot = command->AbortedType == XHCI_COMMAND_ENABLE_SLOT &&
            code == XHCI_TRB_COMPLETION_SUCCESS && slotId != 0;

        __CommandRelease(controller, command);
        if (lostSlot) {
            __DisableAbandonedSlot(controller, slotId);
        }
        return;
    }

    // Nothing waits for the Disable Slot of an abandoned slot.
    if (command->Type == XHCI_COMMAND_DISABLE_ABANDONED_SLOT) {
        __CommandRelease(controller, command);
        return;
    }

    if (command->Type == XHCI_COMMAND_NONE || command->Device == NULL) {
        return;
    }

    if (command->Type == XHCI_COMMAND_RESET_ENDPOINT ||
        command->Type == XHCI_COMMAND_SET_TR_DEQUEUE) {
        TRACE("XHCI command complete: type=%u index=%u code=%u control=0x%08x",
            command->Type, (unsigned int)commandIndex, code, eventTrb->Control);
    }

    // The hub configuration hands its result to its waiter, and a Disable
    // Slot is reported once, when its detach gives up (__DisableSlotFailed).
    // The Stop Endpoint of a toggle reset may find the endpoint stopped.
    if (code != XHCI_TRB_COMPLETION_SUCCESS && command->Type != XHCI_COMMAND_CONFIGURE_HUB &&
        command->Type != XHCI_COMMAND_DISABLE_SLOT &&
        !(command->Type == XHCI_COMMAND_STOP_ENDPOINT && command->Endpoint != NULL &&
          command->Endpoint->State == XHCI_ENDPOINT_TOGGLE_RESET_PENDING &&
          code == XHCI_TRB_COMPLETION_CONTEXT_STATE_ERROR)) {
        ERROR("XHCI-Failure: command %u failed with completion code %u", command->Type, code);
    }

    // The entry is freed before the result is applied, so the command no
    // longer counts as queued for its device while the result is applied.
    completed = *command;
    __CommandRelease(controller, command);
    __CommandApply(controller, &completed, code, slotId);
}

// Gives up on a controller that no longer runs its command ring: the abort
// of a command did not stop the ring, or the aborted command never finished.
// Linux treats the controller as dead then (xhci_hc_died). The controller is
// halted and marked HALTED, the state the teardown path (HCIControllerDestroy)
// also leaves it in, so XhciCommandSubmit, HCITransferQueue and the monitor
// refuse new work. Every queued command is completed with Command Aborted
// through __CommandApply, and every endpoint's pending transfers are
// retired with an error by __FailAllPending. The halted controller does no
// more DMA, so their buffers can be given back. Transfers that wait in the
// manager are woken, find the controller halted and are answered with an
// error.
static void
__ControllerFailed(
    _In_ XhciController_t* controller,
    _In_ const char*       reason)
{
    XhciCommand_t* command;
    XhciCommand_t  aborted;

    ERROR("XHCI-Failure: %s, the controller is stopped and its devices are given up", reason);
    controller->State = XHCI_CONTROLLER_STOPPING;
    if (XhciHalt(controller) != OS_EOK) {
        TRACE("__ControllerFailed: the controller did not halt within the time limit");
    }
    controller->State = XHCI_CONTROLLER_HALTED;

    // As for a completion, each entry is freed before its result is applied.
    while (controller->CommandRing.Used != 0) {
        command = &controller->Commands[controller->CommandRing.DequeueIndex];
        aborted = *command;
        __CommandRelease(controller, command);
        if (aborted.Type != XHCI_COMMAND_NONE && aborted.Type != XHCI_COMMAND_TIMED_OUT &&
            aborted.Device != NULL) {
            __CommandApply(controller, &aborted, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);
        }
    }
    controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;
    XhciDevicesFailDetaches(controller);

    foreach(node, &controller->XhciEndpoints) {
        XhciEndpoint_t* endpoint = node->value;
        if (endpoint->Pending.head != NULL && __FailAllPending(controller, endpoint) != OS_EOK) {
            TRACE("__ControllerFailed: endpoint %u of slot %u keeps its transfers until DMA completes",
                  endpoint->DeviceContextIndex, endpoint->SlotId);
        }
    }
    UsbManagerWakeTransfers(&controller->Base);
    UsbManagerProcessTransfers(&controller->Base);
}

// Aborts the command at the ring's DequeueIndex, which got no completion in
// time (xHCI 4.6.1.2, Linux xhci_abort_cmd_ring). Command Abort is written to
// CRCR with all 64 bits, as some controllers need. While the ring runs the
// controller ignores the pointer and cycle bits, and they name the stuck
// command itself, so the write is harmless if the ring has stopped already.
// Then the wait for Command Ring Running to clear is bounded. When it
// clears, the TRB of the stuck command becomes a No Op with its cycle bit
// kept: if the controller had not started it, it runs the No Op when the
// ring starts again and completes it at once. The waiter of the command is
// told now, with the result Command Aborted. The ring entry stays in use
// (XHCI_COMMAND_TIMED_OUT) until the controller completes the TRB or stops
// past it, so the ring positions stay in step with the controller.
static void
__CommandAbort(
    _In_ XhciController_t* controller)
{
    uint16_t       index = controller->CommandRing.DequeueIndex;
    XhciCommand_t* command = &controller->Commands[index];
    XhciCommand_t  aborted;
    XhciTrb_t*     trb = &controller->CommandRing.Trbs[index];
    reg64_t        crcr;
    reg32_t        control;
    int            fault;

    crcr = controller->CommandRing.DeviceBase + ((reg64_t)index * sizeof(XhciTrb_t));
    if (controller->CommandRing.DequeueCycleState) {
        crcr |= XHCI_OP_CRCR_RING_CYCLE;
    }
    WRITE_VOLATILE_LOW_HIGH(controller->OpRegisters->CommandRingControl, crcr | XHCI_OP_CRCR_COMMAND_ABORT);
    fault = 1;
    for (unsigned int attempt = 0; attempt < XHCI_COMMAND_ABORT_CHECKS; attempt++) {
        if ((READ_VOLATILE(*(volatile reg32_t*)&controller->OpRegisters->CommandRingControl) &
             XHCI_OP_CRCR_RING_RUNNING) == 0) {
            fault = 0;
            break;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = XHCI_COMMAND_ABORT_CHECK_MS * NSEC_PER_MSEC }, NULL);
    }
    if (fault) {
        ERROR("XHCI-Failure: command %s (slot %u, endpoint %u) got no answer within %u seconds, "
              "and the command ring did not stop for the abort",
              g_commandNames[command->Type], command->Device != NULL ? command->Device->SlotId : 0,
              command->Endpoint != NULL ? command->Endpoint->DeviceContextIndex : 0,
              (unsigned int)XHCI_COMMAND_TIMEOUT_TICKS);
        __ControllerFailed(controller, "the command ring could not be aborted");
        return;
    }

    control = READ_VOLATILE(trb->Control);
    trb->Parameter = 0;
    trb->Status = 0;
    dma_wmb();
    WRITE_VOLATILE(trb->Control, XHCI_TRB_CONTROL_TYPE(XHCI_TRB_TYPE_NOOP_COMMAND) |
        (control & XHCI_TRB_CONTROL_CYCLE));

    // Once per device, so a device whose commands keep timing out prints one
    // line. A Disable Slot prints nothing here: its detach reports it once,
    // when it gives up (__DisableSlotFailed).
    if (command->Type != XHCI_COMMAND_DISABLE_SLOT &&
        (command->Device == NULL || !(command->Device->Reports & XHCI_DEVICE_REPORT_COMMAND_TIMEOUT))) {
        if (command->Device != NULL) {
            command->Device->Reports |= XHCI_DEVICE_REPORT_COMMAND_TIMEOUT;
        }
        ERROR("XHCI-Failure: command %s (slot %u, endpoint %u) got no answer within %u seconds, it was aborted",
              g_commandNames[command->Type], command->Device != NULL ? command->Device->SlotId : 0,
              command->Endpoint != NULL ? command->Endpoint->DeviceContextIndex : 0,
              (unsigned int)XHCI_COMMAND_TIMEOUT_TICKS);
    }

    // The entry no longer names its device before the result is applied, so
    // the command does not count as queued for the device (as in
    // XhciCommandHandleCompletion).
    aborted = *command;
    command->AbortedType = command->Type;
    command->Type = XHCI_COMMAND_TIMED_OUT;
    command->Device = NULL;
    command->Endpoint = NULL;
    if (aborted.Device != NULL) {
        __CommandApply(controller, &aborted, XHCI_TRB_COMPLETION_COMMAND_ABORTED, 0);
    }
    UsbManagerWakeTransfers(&controller->Base);
}

// Runs once per monitor tick. Counts the ticks the current command (the one
// at DequeueIndex) has been current, and aborts it when it reaches
// XHCI_COMMAND_TIMEOUT_TICKS. An aborted command that the controller has not
// finished gets the doorbell again after XHCI_COMMAND_RESTART_TICKS, in case
// the Command Ring Stopped event did not come. If it still does not finish
// within XHCI_COMMAND_TIMEOUT_TICKS, the controller is given up.
static void
__CommandCheckTimeout(
    _In_ XhciController_t* controller)
{
    uint16_t       head = controller->CommandRing.DequeueIndex;
    XhciCommand_t* command;

    if (controller->CommandRing.Used == 0) {
        controller->CommandWatchIndex = XHCI_COMMAND_WATCH_NONE;
        return;
    }

    if (controller->CommandWatchIndex != head) {
        controller->CommandWatchIndex = head;
        controller->CommandWatchTicks = 0;
        return;
    }

    controller->CommandWatchTicks++;
    command = &controller->Commands[head];
    if (command->Type == XHCI_COMMAND_TIMED_OUT) {
        if (controller->CommandWatchTicks == XHCI_COMMAND_RESTART_TICKS) {
            dma_mb();
            WRITE_VOLATILE(controller->Doorbells[0], 0);
        } else if (controller->CommandWatchTicks >= XHCI_COMMAND_TIMEOUT_TICKS) {
            __ControllerFailed(controller, "an aborted command was never finished");
        }
        return;
    }

    if (controller->CommandWatchTicks >= XHCI_COMMAND_TIMEOUT_TICKS) {
        controller->CommandWatchTicks = 0;
        __CommandAbort(controller);
    }
}

static oserr_t
__DestroyDevice(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t* device)
{
    oserr_t status;

    if (device->HubConfiguration.Waiting) {
        return OS_EBUSY;
    }

    status = DMAFree(&device->DeviceContextDMA);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAFree(&device->InputContextDMA);
    if (status != OS_EOK) {
        return status;
    }

    if (controller->Slots[device->SlotId] == device) {
        controller->Slots[device->SlotId] = NULL;
    }

    list_remove(&controller->Devices, &device->Header);

    // usbd detaches the devices behind a hub before the hub. One whose detach was
    // given up keeps its record, and must not point at the freed one.
    foreach(node, &controller->Devices) {
        XhciDevice_t* child = node->value;
        if (child->Parent == device) {
            child->Parent = NULL;
        }
    }
    free(device);
    return OS_EOK;
}

oserr_t
XhciDeviceDestroyAll(
    _In_ XhciController_t* controller)
{
    oserr_t status;

    while (controller->Devices.head != NULL) {
        status = __DestroyDevice(
            controller,
            controller->Devices.head->value
        );
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}
