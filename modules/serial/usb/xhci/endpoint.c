/**
 * Copyright 2026, Philip Meulengracht
 */

#include <stdlib.h>
#include <string.h>
#include "xhci.h"

// Whether the endpoint belongs to the device. Without a device it only
// matches an endpoint that was created for a new device on that port, when
// the device record could not be created afterwards.
static bool
__IsEndpointOf(
    _In_ const XhciEndpoint_t* endpoint,
    _In_ const XhciDevice_t*   device,
    _In_ const USBAddress_t*   address)
{
    if (device != NULL || endpoint->Device != NULL) {
        return endpoint->Device == device;
    }
    return endpoint->Address.HubAddress == address->HubAddress &&
           endpoint->Address.PortAddress == address->PortAddress;
}

static uint8_t
__EndpointToDeviceContextIndex(
    _In_ UsbManagerTransfer_t* transfer)
{
    uint8_t endpointAddress = transfer->Address.EndpointAddress & 0xF;

    if (transfer->Type == USBTRANSFER_TYPE_CONTROL && endpointAddress == 0) {
        return 1;
    }
    return (uint8_t)(endpointAddress * 2 + (transfer->Direction == USBTRANSFER_DIRECTION_IN ? 1 : 0));
}

XhciEndpoint_t*
XhciEndpointGet(
    _In_ XhciController_t* controller,
    _In_ USBAddress_t*     address)
{
    XhciDevice_t*   device = XhciDeviceGet(controller, address);
    XhciEndpoint_t* first = NULL;
    uint8_t         number = address->EndpointAddress & 0x0F;
    uint8_t         inIndex;

    if (device == NULL) {
        return NULL;
    }

    // A reset request may carry the direction bit (0x80, USB_ENDPOINT_ADDRESS_IN)
    // of the endpoint address. Then only the endpoint of that direction
    // matches: IN n has Device Context Index 2n + 1, OUT n has 2n.
    if (address->EndpointAddress & 0x80) {
        inIndex = (uint8_t)(number * 2 + 1);
        foreach(node, &controller->XhciEndpoints) {
            XhciEndpoint_t* endpoint = node->value;
            if (endpoint->Device == device && endpoint->DeviceContextIndex == inIndex) {
                return endpoint;
            }
        }
        return NULL;
    }

    // Without the direction bit a bulk OUT 0x01 and a bulk IN 0x81 both
    // match. A reset after a STALL is meant for the halted one, so a halted
    // match is taken first.
    foreach(node, &controller->XhciEndpoints) {
        XhciEndpoint_t* endpoint = node->value;
        if (endpoint->Device != device || endpoint->Address.EndpointAddress != number) {
            continue;
        }

        if (endpoint->State == XHCI_ENDPOINT_HALTED) {
            return endpoint;
        }
        
        if (first == NULL) {
            first = endpoint;
        }
    }
    return first;
}

XhciEndpoint_t*
XhciEndpointGetForTransfer(
    _In_ XhciController_t*     controller,
    _In_ UsbManagerTransfer_t* transfer)
{
    XhciDevice_t* device = XhciDeviceGet(controller, &transfer->Address);
    uint8_t       dci = __EndpointToDeviceContextIndex(transfer);

    // The Device Context Index carries the direction, so OUT 0x01 and IN 0x81
    // of one device get endpoints of their own (DCI 2 and 3). The address
    // stored in an endpoint is no key for its device: endpoint 0 is used at
    // address 0 first and at the device's own address later.
    foreach(node, &controller->XhciEndpoints) {
        XhciEndpoint_t* endpoint = node->value;
        if (endpoint->DeviceContextIndex == dci && __IsEndpointOf(endpoint, device, &transfer->Address)) {
            return endpoint;
        }
    }
    return NULL;
}

XhciEndpoint_t*
XhciEndpointGetOrCreate(
    _In_ XhciController_t*     controller,
    _In_ UsbManagerTransfer_t* transfer)
{
    XhciEndpoint_t* endpoint = XhciEndpointGetForTransfer(controller, transfer);
    oserr_t         oserr;

    if (endpoint != NULL) {
        if (endpoint->State == XHCI_ENDPOINT_FAILED) {
            return NULL;
        }

        endpoint->Address = transfer->Address;
        return endpoint;
    }

    endpoint = malloc(sizeof(XhciEndpoint_t));
    if (endpoint == NULL) {
        return NULL;
    }

    memset(endpoint, 0, sizeof(XhciEndpoint_t));
    endpoint->Address            = transfer->Address;
    endpoint->SlotId             = transfer->Address.DeviceAddress;
    endpoint->DeviceContextIndex = __EndpointToDeviceContextIndex(transfer);
    endpoint->MaxPacketSize      = transfer->MaxPacketSize;
    /* The default control endpoint (DCI 1) is configured implicitly as part
     * of the Address Device command, everything else needs an explicit
     * Configure Endpoint command before it can be used. */
    endpoint->State = (endpoint->DeviceContextIndex == 1) ?
            XHCI_ENDPOINT_RUNNING : XHCI_ENDPOINT_UNCONFIGURED;
    list_construct(&endpoint->Pending);
    ELEMENT_INIT(&endpoint->Header, (uintptr_t)transfer->Address.EndpointAddress, endpoint);

    // Keep partial allocations attached for controller teardown if release fails.
    list_append(&controller->XhciEndpoints, &endpoint->Header);
    
    oserr = XhciRingInitialize(controller->Base.DmaContext, &endpoint->TransferRing, XHCI_RING_TRB_COUNT);
    if (oserr != OS_EOK) {
        endpoint->State = XHCI_ENDPOINT_FAILED;
        return NULL;
    }
    return endpoint;
}

static oserr_t
__DestroyEndpoint(
    _In_ XhciController_t* controller,
    _In_ XhciEndpoint_t*   endpoint)
{
    oserr_t status;

    if (endpoint->Pending.head != NULL) {
        return OS_EBUSY;
    }

    status = XhciRingDestroy(&endpoint->TransferRing);
    if (status != OS_EOK) {
        return status;
    }

    if (endpoint->Device != NULL &&
        endpoint->Device->Endpoints[endpoint->DeviceContextIndex] == endpoint) {
        endpoint->Device->Endpoints[endpoint->DeviceContextIndex] = NULL;
    }

    list_remove(&controller->XhciEndpoints, &endpoint->Header);
    free(endpoint);
    return OS_EOK;
}

oserr_t
XhciEndpointDestroyAll(
    _In_ XhciController_t* controller)
{
    oserr_t status;

    while (controller->XhciEndpoints.head != NULL) {
        status = __DestroyEndpoint(controller, controller->XhciEndpoints.head->value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
XhciEndpointDestroyDevice(
    _In_ XhciController_t* controller,
    _In_ XhciDevice_t*     device)
{
    element_t* node = controller->XhciEndpoints.head;
    oserr_t    status;

    while (node != NULL) {
        element_t*      next = node->next;
        XhciEndpoint_t* endpoint = node->value;
        
        if (endpoint->Device == device) {
            status = __DestroyEndpoint(controller, endpoint);
            if (status != OS_EOK) {
                return status;
            }
        }
        node = next;
    }
    return OS_EOK;
}

bool
XhciEndpointMetadataMatches(
    _In_ XhciEndpoint_t*       endpoint,
    _In_ UsbManagerTransfer_t* transfer)
{
    if (endpoint->State == XHCI_ENDPOINT_UNCONFIGURED) {
        return false;
    }
    return endpoint->ConfiguredMaxPacketSize == transfer->MaxPacketSize &&
            endpoint->ConfiguredInterval == transfer->TData.Periodic.Interval;
}

oserr_t
XhciEndpointEnqueueTransfer(
    _In_ XhciEndpoint_t*           endpoint,
    _In_ XhciTransferDescriptor_t* descriptor)
{
    if (endpoint == NULL || descriptor == NULL) {
        return OS_EINVALPARAMS;
    }

    ELEMENT_INIT(&descriptor->QueueHeader, descriptor->Transfer, descriptor);
    if (list_append(&endpoint->Pending, &descriptor->QueueHeader) != 0) {
        return OS_EUNKNOWN;
    }
    descriptor->Endpoint = endpoint;
    descriptor->Flags   |= XHCI_TD_FLAG_QUEUED;
    return OS_EOK;
}

void
XhciEndpointDequeueTransfer(
    _In_ XhciEndpoint_t*           endpoint,
    _In_ XhciTransferDescriptor_t* descriptor)
{
    if (endpoint == NULL || descriptor == NULL) {
        return;
    }

    if (descriptor->QueueHeader.next != NULL ||
        descriptor->QueueHeader.previous != NULL ||
        endpoint->Pending.head == &descriptor->QueueHeader)
    {
        list_remove(&endpoint->Pending, &descriptor->QueueHeader);
    }
    if (endpoint->CurrentTd == descriptor) {
        endpoint->CurrentTd = NULL;
    }
}
