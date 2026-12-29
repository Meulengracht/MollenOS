/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 *
 * Usb function library
 * - Contains helper functions for interacting with usb devices. 
 */

//#define __TRACE

#include <usb/usb.h>
#include <usb/convert.h>
#include <internal/_gracht.h>
#include <internal/_shm_transfer.h>
#include <ddk/convert.h>
#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include "os/services/process.h"
#include <os/shm.h>
#include <os/handle.h>
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>

#include <ctt_usbhost_service_client.h>
#include <ctt_usbhub_service_client.h>

// Time limits, in milliseconds, of the requests to hub and controller drivers.
// A port reset of a root hub port takes at most about 2.6 seconds in the xHCI
// driver. An external hub needs a few control requests for one reset.
// A detach is answered when the controller has let go of the device. The xHCI
// driver tries a failing command three times, with up to 6 seconds each.
#define USB_HUB_REQUEST_TIMEOUT_MS  10000
#define USB_DETACH_TIMEOUT_MS       20000

// After a control request runs out of time, the cancel request and the late
// answer of the cancelled transfer each get this long. The dequeue of a periodic
// transfer is the same request and gets the same time.
#define USB_CANCEL_TIMEOUT_MS       2000

/**
 * @brief Tells the caller of __QueueTransfer if the controller is done with
 * the transfer buffer. The buffer may be freed or reused only when it is
 * released.
 */
enum __TransferBufferState {
    TRANSFER_BUFFER_RELEASED,
    TRANSFER_BUFFER_IN_USE
};

static _Atomic(uuid_t) TransferIdGenerator      = 1;
static const size_t    LIBUSB_SHAREDBUFFER_SIZE = 0x2000;
static BufferPool_t*   g_dmaPool                = NULL;
static OSHandle_t      g_shmHandle;

/**
 * @brief Waits for the answer to a request sent to a hub or controller driver.
 * The program's event loop receives the answer on another job.
 *
 * @param context The sent request.
 * @param timeoutMs The longest time to wait, in milliseconds.
 * @return OS_EOK when the answer can be read, OS_ETIMEOUT when no answer came
 *         in time, or OS_EUNKNOWN when the wait failed. After OS_ETIMEOUT the
 *         request is still tracked, so the caller can wait again or abandon
 *         it. After OS_EUNKNOWN the request has been abandoned.
 */
static oserr_t
__AwaitAnswer(
    _In_ struct gracht_message_context* context,
    _In_ uint32_t                       timeoutMs)
{
    if (gracht_client_await_timeout(GetGrachtClient(), context, GRACHT_AWAIT_ASYNC, timeoutMs) == 0) {
        return OS_EOK;
    }

    if (errno == ETIMEDOUT) {
        return OS_ETIMEOUT;
    }

    // If waiter allocation failed, the client still tracks the request.
    // Remove it locally. A later remote completion does not make reuse safe.
    (void)gracht_client_abandon(GetGrachtClient(), context);
    return OS_EUNKNOWN;
}

/**
 * @brief Waits for the answer to a request to a hub or controller driver that
 * holds nothing of this program, so it can simply be forgotten on timeout.
 *
 * @param context The sent request.
 * @param timeoutMs The longest time to wait, in milliseconds.
 * @return OS_EOK when the answer can be read, otherwise OS_ETIMEOUT or
 *         OS_EUNKNOWN. On failure the request has been abandoned, so the IPC
 *         client drops a late answer.
 */
static oserr_t
__AwaitAnswerOrForget(
    _In_ struct gracht_message_context* context,
    _In_ uint32_t                       timeoutMs)
{
    oserr_t status;

    status = __AwaitAnswer(context, timeoutMs);
    if (status == OS_ETIMEOUT) {
        (void)gracht_client_abandon(GetGrachtClient(), context);
    }
    return status;
}

/**
 * @brief Cancels a transfer whose answer did not come in time, and waits for
 * the controller to answer the cancelled transfer.
 *
 * The cancel goes through the controller's dequeue call, the same path as any
 * other cancelled transfer. The controller answers the transfer itself once
 * it has stopped the endpoint and retired the transfer. Only then is the
 * transfer buffer free again.
 *
 * @param device The device the transfer was queued for.
 * @param context The queue request of the transfer. It is abandoned on return.
 * @param transferID The transfer identifier sent with the queue request.
 * @return TRANSFER_BUFFER_RELEASED when the controller answered the cancelled
 *         transfer, otherwise TRANSFER_BUFFER_IN_USE.
 */
static enum __TransferBufferState
__CancelTransfer(
    _In_ usb_device_context_t*          device,
    _In_ struct gracht_message_context* context,
    _In_ uuid_t                         transferID)
{
    struct vali_link_message cancel = VALI_MSG_INIT_HANDLE(device->controller_driver_id);
    oserr_t                  cancelStatus;
    oserr_t                  status;

    // Every path below abandons the queue request, so its late answer is
    // dropped by the IPC client.
    if (ctt_usbhost_dequeue(GetGrachtClient(), &cancel.base, OSProcessCurrentID(),
            device->controller_device_id, transferID) != 0) {
        TRACE("__CancelTransfer: transfer %u: the cancel request could not be sent", transferID);
        (void)gracht_client_abandon(GetGrachtClient(), context);
        return TRANSFER_BUFFER_IN_USE;
    }

    status = __AwaitAnswerOrForget(&cancel.base, USB_CANCEL_TIMEOUT_MS);
    if (status != OS_EOK) {
        TRACE("__CancelTransfer: transfer %u: no answer to the cancel request (%u)", transferID, status);
        (void)gracht_client_abandon(GetGrachtClient(), context);
        return TRANSFER_BUFFER_IN_USE;
    }

    if (ctt_usbhost_dequeue_result(GetGrachtClient(), &cancel.base, &cancelStatus) != 0) {
        TRACE("__CancelTransfer: transfer %u: the cancel answer could not be read", transferID);
        (void)gracht_client_abandon(GetGrachtClient(), context);
        return TRANSFER_BUFFER_IN_USE;
    }
    TRACE("__CancelTransfer: transfer %u: cancel answered with %u", transferID, cancelStatus);

    // The transfer may also have finished just before the cancel arrived. In
    // both cases the controller sends the answer of the queue request, which
    // shows that the controller no longer uses the buffer. The answer itself
    // is dropped: the caller reports a timeout either way.
    status = __AwaitAnswerOrForget(context, USB_CANCEL_TIMEOUT_MS);
    if (status != OS_EOK) {
        TRACE("__CancelTransfer: transfer %u: the cancelled transfer was not answered (%u)", transferID, status);
        return TRANSFER_BUFFER_IN_USE;
    }
    (void)gracht_client_abandon(GetGrachtClient(), context);
    return TRANSFER_BUFFER_RELEASED;
}

oserr_t
UsbInitialize(void)
{
    oserr_t oserr;

    // USB clients share ordinary CPU memory. Each host controller applies its
    // own address limits and cache policy when mapping a submitted transfer.
    oserr = SHMCreate(
            &(SHM_t) {
                .Key = NULL,
                .Flags = SHM_COMMIT,
                .Size = LIBUSB_SHAREDBUFFER_SIZE,
                .Access = SHM_ACCESS_WRITE | SHM_ACCESS_READ
            },
            &g_shmHandle
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = BufferPoolCreate(&g_shmHandle, &g_dmaPool);
    if (oserr != OS_EOK) {
        OSHandleDestroy(&g_shmHandle);
    }
    return oserr;
}

void
UsbCleanup(void)
{
    if (!g_dmaPool) {
        return;
    }

    BufferPoolDestroy(g_dmaPool);
    OSHandleDestroy(&g_shmHandle);
    g_dmaPool = NULL;
}

BufferPool_t*
UsbRetrievePool(void)
{
    return g_dmaPool;
}

void
UsbTransferInitialize(
    _In_ USBTransfer_t*             transfer,
    _In_ usb_device_context_t*      device,
    _In_ usb_endpoint_descriptor_t* endpoint,
    _In_ enum USBTransferType       type,
    _In_ enum USBTransferDirection  direction,
    _In_ unsigned int               flags,
    _In_ uuid_t                     dataBufferHandle,
    _In_ size_t                     dataBufferOffset,
    _In_ size_t                     dataLength)
{
    // A NULL endpoint selects the device's control endpoint.
    uint8_t  endpointAddress   = endpoint ? USB_ENDPOINT_ADDRESS(endpoint->Address) : 0;
    uint16_t endpointMps       = endpoint ? USB_ENDPOINT_MPS(endpoint) : device->device_mps;
    uint8_t  endpointBandwidth = endpoint ? USB_ENDPOINT_BANDWIDTH(endpoint) : 0;
    uint8_t  endpointInterval  = endpoint ? USB_ENDPOINT_INTERVAL(endpoint) : 0;
    
    TRACE("[usb] [transfer] initialize %u", endpointAddress);
    
    memset(transfer, 0, sizeof(USBTransfer_t));
    transfer->Type                    = type;
    transfer->Direction               = direction;
    transfer->Speed                   = device->speed;
    transfer->Address.HubAddress      = device->hub_address;
    transfer->Address.PortAddress     = device->port_address;
    transfer->Address.DeviceAddress   = device->device_address;
    transfer->Address.EndpointAddress = endpointAddress;
    transfer->MaxPacketSize           = endpointMps;
    transfer->Flags                   = flags;
    transfer->BufferHandle            = dataBufferHandle;
    transfer->BufferOffset            = dataBufferOffset;
    transfer->Length                  = dataLength;
    transfer->PeriodicBandwith        = endpointBandwidth;
    transfer->PeriodicInterval        = endpointInterval;
}

/**
 * @brief Queues a transfer with the controller driver and waits for its answer.
 *
 * @param device The device to queue the transfer for.
 * @param transfer The transfer description.
 * @param transferID The identifier of the transfer, used to cancel it.
 * @param periodic Queue a periodic transfer instead of a control or bulk one.
 * @param timeoutMs The longest wait for the answer in milliseconds, or 0 to
 *        wait without a limit. A transfer that runs out of time is cancelled.
 * @param resultOut Receives the transfer code. USBTRANSFERCODE_TIMEOUT when
 *        the answer did not come in time.
 * @param bytesOut Receives the number of bytes transferred.
 * @param bufferStateOut Receives TRANSFER_BUFFER_IN_USE when the controller may
 *        still access the transfer buffer, otherwise TRANSFER_BUFFER_RELEASED.
 * @return OS_EOK when the controller answered, OS_ETIMEOUT when it did not
 *         answer in time, or another error from the request.
 */
static oserr_t
__QueueTransfer(
    _In_  usb_device_context_t*       device,
    _In_  USBTransfer_t*              transfer,
    _In_  uuid_t                      transferID,
    _In_  bool                        periodic,
    _In_  uint32_t                    timeoutMs,
    _Out_ enum USBTransferCode*       resultOut,
    _Out_ size_t*                     bytesOut,
    _Out_ enum __TransferBufferState* bufferStateOut)
{
    struct vali_link_message     msg = VALI_MSG_INIT_HANDLE(device->controller_driver_id);
    struct ctt_usb_transfer      description;
    SHMTransfer_t                buffer;
    enum ctt_usb_transfer_status result = CTT_USB_TRANSFER_STATUS_NORESPONSE;
    size_t                       completed = 0;
    oserr_t                      status;
    int                          rpcStatus;

    // reset output values
    *resultOut = USBTRANSFERCODE_INVALID;
    *bytesOut = 0;
    *bufferStateOut = TRANSFER_BUFFER_RELEASED;

    if (!__USBTransferFieldsValid(transfer)) {
        return OS_EINVALPARAMS;
    }

    status = __SHMTransferCreate(
        transfer->BufferHandle,
        transfer->BufferOffset,
        transfer->Length,
        __USBTransferScope(transfer),
        &buffer
    );
    if (status != OS_EOK) {
        return status;
    }
    
    status = __ToUSBTransfer(transfer, &buffer, &description);
    if (status != OS_EOK) {
        goto cleanup;
    }

    if (periodic) {
        rpcStatus = ctt_usbhost_queue_periodic(
            GetGrachtClient(), &msg.base,
            OSProcessCurrentID(),
            device->controller_device_id,
            transferID,
            &description
        );
    } else {
        rpcStatus = ctt_usbhost_queue(
            GetGrachtClient(), &msg.base,
            OSProcessCurrentID(),
            device->controller_device_id,
            transferID,
            &description
        );
    }
    if (rpcStatus != 0) {
        status = OS_EUNKNOWN;
        goto cleanup;
    }

    if (timeoutMs == 0) {
        status = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    } else {
        status = __AwaitAnswer(&msg.base, timeoutMs);
        if (status == OS_ETIMEOUT) {
            // __CancelTransfer abandons the request, so no answer is read here.
            *resultOut = USBTRANSFERCODE_TIMEOUT;
            *bufferStateOut = __CancelTransfer(device, &msg.base, transferID);
            goto cleanup;
        }
    }
    if (status != OS_EOK) {
        goto cleanup;
    }

    if (periodic) {
        rpcStatus = ctt_usbhost_queue_periodic_result(
            GetGrachtClient(), &msg.base,
            &status
        );
    } else {
        rpcStatus = ctt_usbhost_queue_result(
            GetGrachtClient(), &msg.base,
            &status,
            &result,
            &completed
        );
    }
    
    if (rpcStatus != 0 || completed > transfer->Length ||
        (unsigned int)result > CTT_USB_TRANSFER_STATUS_BABBLE) {
        status = OS_EPROTOCOL;
        goto cleanup;
    }

    *bytesOut = completed;
    *resultOut = to_usbcode(result);

cleanup:
    // Successful periodic submission has already imported the buffer. Revoking
    // prevents later imports without disrupting its DMA mapping or reset path.
    OSGrantTokenRevoke(buffer.Token.ControlHandleID);
    return status;
}

oserr_t
UsbTransferQueue(
    _In_  usb_device_context_t* deviceContext,
    _In_  USBTransfer_t*        transfer,
    _In_  uint32_t              timeoutMs,
    _Out_ enum USBTransferCode* transferResultOut,
    _Out_ size_t*               bytesTransferredOut)
{
    uuid_t                     transferID = atomic_fetch_add(&TransferIdGenerator, 1);
    enum __TransferBufferState bufferState;
    oserr_t                    status;

    status = __QueueTransfer(
        deviceContext,
        transfer,
        transferID,
        false,
        timeoutMs,
        transferResultOut,
        bytesTransferredOut,
        &bufferState
    );
    if (status != OS_ETIMEOUT || timeoutMs == 0) {
        return status;
    }

    // The transfer ran out of time and was cancelled. Tell the caller whether
    // the controller confirmed the cancel, as only then is the buffer free.
    TRACE("UsbTransferQueue: transfer %u got no answer within %u ms, buffer state %u",
        transferID, timeoutMs, bufferState);
    return bufferState == TRANSFER_BUFFER_RELEASED ? OS_ETIMEOUT : OS_EINPROGRESS;
}

oserr_t
UsbTransferQueuePeriodic(
    _In_  usb_device_context_t* deviceContext,
    _In_  USBTransfer_t*        transfer,
    _Out_ uuid_t*               transferIdOut)
{
    uuid_t                     transferID = atomic_fetch_add(&TransferIdGenerator, 1);
    enum USBTransferCode       result;
    enum __TransferBufferState bufferState;
    size_t                     completed;
    oserr_t                    status;

    *transferIdOut = UUID_INVALID;

    status = __QueueTransfer(
        deviceContext,
        transfer,
        transferID,
        true,
        0,
        &result,
        &completed,
        &bufferState
    );
    if (status == OS_EOK) {
        *transferIdOut = transferID;
    }
    return status;
}

oserr_t
UsbTransferResetPeriodic(
    _In_ usb_device_context_t* deviceContext,
    _In_ uuid_t                transferId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(deviceContext->controller_driver_id);
    oserr_t                  status;
    int                      rpcStatus;

    rpcStatus = ctt_usbhost_reset_periodic(GetGrachtClient(), &msg.base, OSProcessCurrentID(),
        deviceContext->controller_device_id, transferId);
    if (rpcStatus != 0) {
        return OS_EUNKNOWN;
    }

    // The controller driver starts the transfer again and answers at once. A late answer
    // is dropped, as for the dequeue below.
    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }

    rpcStatus = ctt_usbhost_reset_periodic_result(GetGrachtClient(), &msg.base, &status);
    if (rpcStatus != 0) {
        return OS_EPROTOCOL;
    }
    return status;
}

oserr_t
UsbTransferDequeuePeriodic(
    _In_ usb_device_context_t* deviceContext,
    _In_ uuid_t                transferId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(deviceContext->controller_driver_id);
    oserr_t                  status;
    int                      rpcStatus;

    rpcStatus = ctt_usbhost_dequeue(GetGrachtClient(), &msg.base, OSProcessCurrentID(),
        deviceContext->controller_device_id, transferId);
    if (rpcStatus != 0) {
        return OS_EUNKNOWN;
    }

    // The controller driver only starts the cancel and answers at once. The dequeue
    // request holds nothing of this program, so it is forgotten when the answer does
    // not come in time.
    status = __AwaitAnswerOrForget(&msg.base, USB_CANCEL_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }

    rpcStatus = ctt_usbhost_dequeue_result(GetGrachtClient(), &msg.base, &status);
    if (rpcStatus != 0) {
        return OS_EPROTOCOL;
    }
    return status;
}

oserr_t
UsbPipeOpen(
    _In_  usb_device_context_t*       deviceContext,
    _In_  const UsbPipeDescription_t* description,
    _Out_ UsbPipe_t*                  pipeOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(deviceContext->controller_driver_id);
    struct ctt_usb_pipe      pipe = { 0 };
    SHMTransfer_t            pool;
    bool                     isIn = (description->EndpointAddress & USB_ENDPOINT_ADDRESS_IN) != 0;
    uint32_t                 pipeId = 0;
    uint32_t                 slotLimit = 0;
    oserr_t                  status;

    *pipeOut = (UsbPipe_t) { 0 };
    if (description->SlotSize == 0 || description->SlotCount == 0 ||
        description->SlotCount > UINT32_MAX / description->SlotSize) {
        return OS_EINVALPARAMS;
    }

    // The controller writes into the slots of an IN endpoint and reads the
    // slots of an OUT endpoint. The token gives it no more than that.
    status = __SHMTransferCreate(
        description->PoolHandle,
        description->PoolOffset,
        (size_t)description->SlotSize * description->SlotCount,
        isIn ? GrantTokenScopeWrite : GrantTokenScopeRead,
        &pool
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __ToSysSHMTransfer(&pool, &pipe.pool);
    if (status != OS_EOK) {
        goto cleanup;
    }

    pipe.hub_address      = deviceContext->hub_address;
    pipe.port_address     = deviceContext->port_address;
    pipe.device_address   = deviceContext->device_address;
    pipe.endpoint_address = USB_ENDPOINT_ADDRESS(description->EndpointAddress);
    pipe.direction        = isIn ? CTT_USB_TRANSFER_DIRECTION_IN : CTT_USB_TRANSFER_DIRECTION_OUT;
    pipe.speed            = (enum ctt_usb_speed)deviceContext->speed;
    pipe.max_packet_size  = description->MaxPacketSize;
    pipe.max_burst        = description->MaxBurst;
    pipe.slot_size        = description->SlotSize;
    pipe.slot_count       = description->SlotCount;

    if (ctt_usbhost_open_pipe(GetGrachtClient(), &msg.base,
            deviceContext->controller_device_id, &pipe) != 0) {
        status = OS_EUNKNOWN;
        goto cleanup;
    }

    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);
    if (status != OS_EOK) {
        goto cleanup;
    }

    if (ctt_usbhost_open_pipe_result(GetGrachtClient(), &msg.base, &status, &pipeId, &slotLimit) != 0) {
        status = OS_EPROTOCOL;
        goto cleanup;
    }

    if (status == OS_EOK) {
        *pipeOut = (UsbPipe_t) {
            .ControllerDriverId = deviceContext->controller_driver_id,
            .ControllerDeviceId = deviceContext->controller_device_id,
            .ID                 = pipeId,
            .SlotLimit          = slotLimit
        };
    }

cleanup:
    // The controller driver has its own view of the pool once it answered.
    // Revoking the token keeps anyone else from using it and leaves that
    // view and its mappings alone.
    OSGrantTokenRevoke(pool.Token.ControlHandleID);
    return status;
}

oserr_t
UsbPipeSubmit(
    _In_ const UsbPipe_t*                   pipe,
    _In_ const struct ctt_usb_pipe_request* requests,
    _In_ uint32_t                           count)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(pipe->ControllerDriverId);

    if (count == 0 || count > USB_PIPE_REQUESTS_MAX) {
        return OS_EINVALPARAMS;
    }

    // The message has no answer. Every request ends in a pipe_results event.
    if (ctt_usbhost_submit_pipe(GetGrachtClient(), &msg.base, pipe->ControllerDeviceId,
            pipe->ID, requests, count) != 0) {
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
UsbPipeFlush(
    _In_  const UsbPipe_t* pipe,
    _Out_ uint32_t*        roundOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(pipe->ControllerDriverId);
    uint32_t                 round = 0;
    oserr_t                  status;

    *roundOut = 0;
    if (ctt_usbhost_flush_pipe(GetGrachtClient(), &msg.base, pipe->ControllerDeviceId, pipe->ID) != 0) {
        return OS_EUNKNOWN;
    }

    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_usbhost_flush_pipe_result(GetGrachtClient(), &msg.base, &status, &round) != 0) {
        return OS_EPROTOCOL;
    }
    *roundOut = round;
    return status;
}

oserr_t
UsbPipeClose(
    _In_ const UsbPipe_t* pipe)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(pipe->ControllerDriverId);
    oserr_t                  status;

    if (ctt_usbhost_close_pipe(GetGrachtClient(), &msg.base, pipe->ControllerDeviceId, pipe->ID) != 0) {
        return OS_EUNKNOWN;
    }

    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_usbhost_close_pipe_result(GetGrachtClient(), &msg.base, &status) != 0) {
        return OS_EPROTOCOL;
    }
    return status;
}

oserr_t
UsbHubResetPort(
    _In_ uuid_t               hubDriverId,
    _In_ uuid_t               deviceId,
    _In_ uint8_t              portAddress,
    _In_ USBPortDescriptor_t* portDescriptor)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(hubDriverId);
    oserr_t                  status;
    uint32_t                 descriptorLength = sizeof(USBPortDescriptor_t);
    
    // If the request fails, we cannot tell if the port was disabled or reset.
    if (ctt_usbhub_reset_port(GetGrachtClient(), &msg.base, deviceId, portAddress) != 0) {
        return OS_EUNKNOWN;
    }
    
    status = __AwaitAnswerOrForget(&msg.base, USB_HUB_REQUEST_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }
    
    if (ctt_usbhub_reset_port_result(GetGrachtClient(), &msg.base, &status,
        (uint8_t*)portDescriptor, &descriptorLength) != 0) {
        return OS_EUNKNOWN;
    }

    // A successful reply must contain the full port descriptor.
    if (status == OS_EOK && descriptorLength != sizeof(USBPortDescriptor_t)) {
        return OS_EPROTOCOL;
    }
    return status;
}

oserr_t
UsbHubQueryPort(
    _In_ uuid_t               hubDriverId,
    _In_ uuid_t               deviceId,
    _In_ uint8_t              portAddress,
    _In_ USBPortDescriptor_t* portDescriptor)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(hubDriverId);
    oserr_t                  status;
    uint32_t                 descriptorLength = sizeof(USBPortDescriptor_t);
    
    // If the request fails, we cannot tell if the port was disabled or reset.
    if (ctt_usbhub_query_port(GetGrachtClient(), &msg.base, deviceId, portAddress) != 0) {
        return OS_EUNKNOWN;
    }

    status = __AwaitAnswerOrForget(&msg.base, USB_HUB_REQUEST_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }
    
    if (ctt_usbhub_query_port_result(GetGrachtClient(), &msg.base, &status,
        (uint8_t*)portDescriptor, &descriptorLength) != 0) {
        return OS_EUNKNOWN;
    }

    // A successful reply must contain the full port descriptor.
    if (status == OS_EOK && descriptorLength != sizeof(USBPortDescriptor_t)) {
        return OS_EPROTOCOL;
    }
    return status;
}

oserr_t
UsbEndpointReset(
	_In_ usb_device_context_t* deviceContext, 
    _In_ uint8_t               endpointAddress)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(deviceContext->controller_driver_id);
    oserr_t                  status;

    if (ctt_usbhost_reset_endpoint(GetGrachtClient(), &msg.base, deviceContext->controller_device_id,
            deviceContext->hub_address, deviceContext->port_address,
            deviceContext->device_address, endpointAddress) != 0) {
        return OS_EUNKNOWN;
    }

    // The controller driver only starts the reset and answers at once. The
    // reset request holds nothing of this program, so it is forgotten when
    // the answer does not come in time.
    status = __AwaitAnswerOrForget(&msg.base, USB_CONTROL_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_usbhost_reset_endpoint_result(GetGrachtClient(), &msg.base, &status) != 0) {
        return OS_EUNKNOWN;
    }
    return status;
}

enum USBTransferCode
UsbExecutePacket(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    enum USBTransferCode       transferStatus = USBTRANSFERCODE_INVALID;
    enum __TransferBufferState bufferState;
    size_t                     bytesTransferred = 0;
    size_t                     bytesReceived = 0;
    uint8_t                    dataDirection;
    void*                      dmaStorage;
    usb_packet_t*              packet;
    USBTransfer_t              transfer;
    uuid_t                     transferID;
    oserr_t                    oserr;

    oserr = BufferPoolAllocate(g_dmaPool, sizeof(usb_packet_t) + length, &dmaStorage);
    if (oserr != OS_EOK) {
        TRACE("UsbExecutePacket: failed to allocate a transfer buffer");
        return USBTRANSFERCODE_INVALID;
    }

    packet              = (usb_packet_t*)dmaStorage;
    packet->Direction   = direction;
    packet->Type        = type;
    packet->ValueHi     = valueHigh;
    packet->ValueLo     = valueLow;
    packet->Index       = index;
    packet->Length      = length;

    if (direction & USBPACKET_DIRECTION_IN) {
        dataDirection = USBTRANSFER_DIRECTION_IN;
    } else {
        dataDirection = USBTRANSFER_DIRECTION_OUT;
        if (length != 0 && buffer != NULL) {
            memcpy(
                    ((char*)dmaStorage + sizeof(usb_packet_t)),
                    buffer,
                    length
            );
        }
    }

    // Control transfers must start with the setup packet, followed by the
    // data to send or read.
    UsbTransferInitialize(
            &transfer,
            deviceContext,
            USB_TRANSFER_ENDPOINT_CONTROL,
            USBTRANSFER_TYPE_CONTROL,
            dataDirection,
            0,
            BufferPoolHandle(g_dmaPool),
            BufferPoolOffset(g_dmaPool, dmaStorage),
            sizeof(usb_packet_t) + length
    );

    // Submit the transfer before copying received data and freeing the buffer.
    // The caller logs a failure together with the request it was making.
    transferID = atomic_fetch_add(&TransferIdGenerator, 1);
    oserr = __QueueTransfer(
            deviceContext,
            &transfer,
            transferID,
            false,
            USB_CONTROL_TIMEOUT_MS,
            &transferStatus,
            &bytesTransferred,
            &bufferState
    );
    if (oserr != OS_EOK || transferStatus != USBTRANSFERCODE_SUCCESS) {
        TRACE("UsbExecutePacket: transfer %u failed, os error %u, transfer code %u",
            transferID, oserr, transferStatus);
    }

    // When the controller did not confirm the cancel of a transfer that ran
    // out of time, it may still write into the buffer. Leave the buffer out
    // of the pool for good rather than hand it to the next request.
    if (bufferState == TRANSFER_BUFFER_IN_USE) {
        TRACE("UsbExecutePacket: transfer %u: buffer of %u bytes kept out of the pool",
            transferID, (unsigned int)(sizeof(usb_packet_t) + length));
        return USBTRANSFERCODE_TIMEOUT;
    }

    // An OS error means the reply cannot be trusted, even when its transfer
    // code says SUCCESS. Report the transfer as failed and copy nothing.
    if (oserr != OS_EOK && transferStatus == USBTRANSFERCODE_SUCCESS) {
        transferStatus = USBTRANSFERCODE_INVALID;
    }

    if (transferStatus == USBTRANSFERCODE_SUCCESS && length != 0 &&
        buffer != NULL && dataDirection == USBTRANSFER_DIRECTION_IN) {
        // The byte count includes the 8 setup bytes. A device may send less
        // data than requested (a short packet). Copy only the received bytes
        // and zero the rest of the buffer, so the caller never sees old pool
        // contents.
        if (bytesTransferred > sizeof(usb_packet_t)) {
            bytesReceived = bytesTransferred - sizeof(usb_packet_t);
        }
        if (bytesReceived > length) {
            bytesReceived = length;
        }
        memcpy(buffer, ((char*)dmaStorage + sizeof(usb_packet_t)), bytesReceived);
        memset((char*)buffer + bytesReceived, 0, length - bytesReceived);
    }

    BufferPoolFree(g_dmaPool, dmaStorage);
    return transferStatus;
}

enum USBTransferCode
UsbSetAddress(
	_In_ usb_device_context_t* deviceContext,
    _In_ int                   address)
{
    enum USBTransferCode status;

    TRACE("UsbSetAddress()");

    if (deviceContext->device_address != 0) {
        return USBTRANSFERCODE_INVALID;
    }

    status = UsbExecutePacket(deviceContext, USBPACKET_DIRECTION_OUT,
        USBPACKET_TYPE_SET_ADDRESS, (uint8_t)(address & 0xFF), 0, 0, 0, NULL);
    return status;
}

enum USBTransferCode
UsbGetDeviceDescriptor(
	_In_ usb_device_context_t*    deviceContext,
    _In_ usb_device_descriptor_t* deviceDescriptor)
{
    const size_t DESCRIPTOR_SIZE = 0x12; // Device descriptors are 18 bytes.
    
    enum USBTransferCode status;
    
    status = UsbExecutePacket(
            deviceContext,
            USBPACKET_DIRECTION_IN,
            USBPACKET_TYPE_GET_DESC,
            0,
            USB_DESCRIPTOR_DEVICE,
            0,
            DESCRIPTOR_SIZE,
            deviceDescriptor
    );
    return status;
}

void
UsbDescriptorWalkStart(
    _In_ usb_descriptor_walk_t* walk,
    _In_ const uint8_t*         bytes,
    _In_ size_t                 length)
{
    walk->bytes  = bytes;
    walk->length = length;
    walk->offset = 0;
}

const uint8_t*
UsbDescriptorWalkNext(
    _In_ usb_descriptor_walk_t* walk)
{
    const uint8_t* descriptor;
    size_t         bytesLeft = walk->length - walk->offset;
    uint8_t        length;

    // Every descriptor starts with its length and its type. Stop at a length
    // that cannot hold those two bytes or that runs past the end. A device
    // may send fewer bytes than wTotalLength says, and UsbExecutePacket zeroes
    // the rest, so a zero length must end the walk.
    if (bytesLeft < 2) {
        return NULL;
    }

    descriptor = walk->bytes + walk->offset;
    length     = descriptor[0];
    if (length < 2 || length > bytesLeft) {
        TRACE("UsbDescriptorWalkNext: descriptor of length %u with %u bytes left, walk stopped",
            length, (unsigned int)bytesLeft);
        walk->offset = walk->length;
        return NULL;
    }

    walk->offset += length;
    return descriptor;
}

// Makes the given interface descriptor the current setting and returns it.
// Returns NULL when the descriptor must be skipped with its endpoints: its
// interface number is not below bNumInterfaces, the same setting was seen
// before, or memory ran out (*statusOut is OS_EOOM then).
static usb_device_interface_setting_t*
__AddInterfaceSetting(
    _In_  usb_device_configuration_t*       configuration,
    _In_  const usb_interface_descriptor_t* descriptor,
    _Out_ oserr_t*                          statusOut)
{
    usb_device_interface_setting_t* setting;
    usb_device_interface_t*         interface;

    *statusOut = OS_EOK;
    if (descriptor->NumInterface >= configuration->base.NumInterfaces) {
        TRACE("ParseConfigurationDescriptor: interface %u of %u skipped",
            descriptor->NumInterface, configuration->base.NumInterfaces);
        return NULL;
    }
    interface = &configuration->interfaces[descriptor->NumInterface];

    // Grow the settings array of this interface if the alternate setting
    // does not fit. Many SuperSpeed storage devices have a second setting
    // for UAS. The new settings start empty, so freeing them is safe.
    if ((descriptor->AlternativeSetting + 1) > interface->settings_count) {
        usb_device_interface_setting_t* settings;
        int                             newCount = descriptor->AlternativeSetting + 1;

        settings = realloc(interface->settings,
            newCount * sizeof(usb_device_interface_setting_t));
        if (!settings) {
            *statusOut = OS_EOOM;
            return NULL;
        }
        memset(&settings[interface->settings_count], 0,
            (newCount - interface->settings_count) * sizeof(usb_device_interface_setting_t));
        interface->settings       = settings;
        interface->settings_count = newCount;
    }

    // An empty setting has length 0. A second descriptor for a setting that
    // was filled already is skipped, so its endpoints are not lost.
    setting = &interface->settings[descriptor->AlternativeSetting];
    if (setting->base.Length != 0) {
        TRACE("ParseConfigurationDescriptor: interface %u setting %u seen twice, second one skipped",
            descriptor->NumInterface, descriptor->AlternativeSetting);
        return NULL;
    }

    memcpy(&setting->base, descriptor, sizeof(usb_interface_descriptor_t));
    if (descriptor->NumEndpoints != 0) {
        setting->endpoints = calloc(descriptor->NumEndpoints, sizeof(usb_endpoint_descriptor_t));
        if (!setting->endpoints) {
            *statusOut = OS_EOOM;
            return NULL;
        }
    }
    return setting;
}

// Fills the configuration from the bytes of a configuration descriptor. The
// bytes come from a device and are not trusted: every index and length is
// checked against what was read. On failure the caller frees the
// configuration with UsbFreeConfigDescriptor.
static oserr_t
ParseConfigurationDescriptor(
    _In_ const uint8_t*              bytes,
    _In_ size_t                      length,
    _In_ usb_device_configuration_t* configuration)
{
    usb_device_interface_setting_t* currentSetting = NULL;
    usb_descriptor_walk_t           walk;
    const uint8_t*                  descriptor;
    oserr_t                         oserr;
    int                             endpointIndex = 0;
    int                             i;

    configuration->interfaces = NULL;
    if (length < sizeof(usb_config_descriptor_t)) {
        memset(&configuration->base, 0, sizeof(usb_config_descriptor_t));
        return OS_EINVALPARAMS;
    }
    memcpy(&configuration->base, bytes, sizeof(usb_config_descriptor_t));

    // wTotalLength tells how many of the bytes belong to the configuration.
    // It never extends the walk past the bytes that were read.
    if (configuration->base.TotalLength < length) {
        length = configuration->base.TotalLength;
    }

    if (configuration->base.NumInterfaces == 0) {
        return OS_EOK;
    }

    // Every interface starts with one empty setting, so a caller can read
    // settings[0] of an interface that the device did not describe.
    configuration->interfaces = calloc(configuration->base.NumInterfaces,
        sizeof(usb_device_interface_t));
    if (!configuration->interfaces) {
        return OS_EOOM;
    }

    for (i = 0; i < (int)configuration->base.NumInterfaces; i++) {
        configuration->interfaces[i].settings = calloc(1, sizeof(usb_device_interface_setting_t));
        if (!configuration->interfaces[i].settings) {
            return OS_EOOM;
        }
        configuration->interfaces[i].settings_count = 1;
    }

    UsbDescriptorWalkStart(&walk, bytes, length);
    while ((descriptor = UsbDescriptorWalkNext(&walk)) != NULL) {
        uint8_t descriptorLength = descriptor[0];
        uint8_t descriptorType   = descriptor[1];

        if (descriptorLength == sizeof(usb_interface_descriptor_t) &&
            descriptorType == USB_DESCRIPTOR_INTERFACE) {
            currentSetting = __AddInterfaceSetting(configuration,
                (const usb_interface_descriptor_t*)descriptor, &oserr);
            if (oserr != OS_EOK) {
                return oserr;
            }
            endpointIndex = 0;
        }
        else if ((descriptorLength == 7 || descriptorLength == 9) &&
                 descriptorType == USB_DESCRIPTOR_ENDPOINT) {
            // An endpoint belongs to the interface setting before it. Endpoints
            // of a skipped setting, and more endpoints than bNumEndpoints
            // announced, are left out.
            if (currentSetting == NULL || endpointIndex >= (int)currentSetting->base.NumEndpoints) {
                continue;
            }
            memcpy(&currentSetting->endpoints[endpointIndex++], descriptor, descriptorLength);
        }
    }
    return OS_EOK;
}

enum USBTransferCode
UsbGetConfigDescriptorBytes(
    _In_  usb_device_context_t* deviceContext,
    _In_  uint8_t               configurationIndex,
    _Out_ uint8_t**             bytesOut,
    _Out_ uint16_t*             lengthOut)
{
    usb_config_descriptor_t header;
    enum USBTransferCode    status;
    uint16_t                length = 0;
    uint8_t*                bytes;
    bool                    isSelected = configurationIndex == deviceContext->configuration_index;

    *bytesOut  = NULL;
    *lengthOut = 0;

    // The length of the selected configuration is kept in the device context,
    // so only the first read of it needs the header on its own.
    if (isSelected && deviceContext->configuration_length > sizeof(usb_config_descriptor_t)) {
        length = deviceContext->configuration_length;
    }

    if (length == 0) {
        // GET_DESCRIPTOR takes the descriptor type in the high byte of wValue
        // and the index of the configuration in the low byte.
        status = UsbExecutePacket(deviceContext, USBPACKET_DIRECTION_IN,
            USBPACKET_TYPE_GET_DESC, configurationIndex, USB_DESCRIPTOR_CONFIG, 0,
            sizeof(usb_config_descriptor_t), &header);
        if (status != USBTRANSFERCODE_SUCCESS) {
            return status;
        }

        if (header.Type != USB_DESCRIPTOR_CONFIG ||
            header.TotalLength < sizeof(usb_config_descriptor_t)) {
            TRACE("UsbGetConfigDescriptorBytes: configuration %u has type %u and total length %u",
                configurationIndex, header.Type, header.TotalLength);
            return USBTRANSFERCODE_INVALID;
        }
        length = header.TotalLength;
    }

    bytes = malloc(length);
    if (!bytes) {
        return USBTRANSFERCODE_BUFFERERROR;
    }

    status = UsbExecutePacket(deviceContext, USBPACKET_DIRECTION_IN,
        USBPACKET_TYPE_GET_DESC, configurationIndex, USB_DESCRIPTOR_CONFIG, 0,
        length, bytes);
    if (status != USBTRANSFERCODE_SUCCESS) {
        free(bytes);
        return status;
    }

    if (isSelected) {
        deviceContext->configuration_length = length;
    }
    *bytesOut  = bytes;
    *lengthOut = length;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetConfigDescriptor(
	_In_ usb_device_context_t*       deviceContext,
	_In_ int                         configurationIndex,
    _In_ usb_device_configuration_t* configuration)
{
    enum USBTransferCode status;
    uint8_t*             bytes;
    uint16_t             length;
    oserr_t              oserr;

    configuration->interfaces = NULL;
    if (configurationIndex < 0 || configurationIndex > UINT8_MAX) {
        return USBTRANSFERCODE_INVALID;
    }

    status = UsbGetConfigDescriptorBytes(deviceContext, (uint8_t)configurationIndex,
        &bytes, &length);
    if (status != USBTRANSFERCODE_SUCCESS) {
        return status;
    }

    oserr = ParseConfigurationDescriptor(bytes, length, configuration);
    free(bytes);
    if (oserr != OS_EOK) {
        TRACE("UsbGetConfigDescriptor: configuration %i could not be parsed: %u",
            configurationIndex, oserr);
        UsbFreeConfigDescriptor(configuration);
        return oserr == OS_EOOM ? USBTRANSFERCODE_BUFFERERROR : USBTRANSFERCODE_INVALID;
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbGetActiveConfigDescriptor(
	_In_ usb_device_context_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration)
{
    return UsbGetConfigDescriptor(deviceContext, deviceContext->configuration_index, configuration);
}

void
UsbFreeConfigDescriptor(
    _In_ usb_device_configuration_t* configuration)
{
    int i, j;

    // A configuration without interfaces, or one whose parsing stopped
    // before the interface array was allocated, holds nothing to free.
    if (!configuration || !configuration->interfaces) {
        return;
    }

    for (i = 0; i < configuration->base.NumInterfaces; i++) {
        usb_device_interface_t* interface = &configuration->interfaces[i];
        for (j = 0; j < interface->settings_count; j++) {
            free(interface->settings[j].endpoints);
        }
        free(interface->settings);
    }

    free(configuration->interfaces);
    configuration->interfaces = NULL;
}

enum USBTransferCode
UsbSetConfiguration(
	_In_ usb_device_context_t* deviceContext,
    _In_ int                   configurationValue)
{
    enum USBTransferCode status;
    
    status = UsbExecutePacket(deviceContext, USBPACKET_DIRECTION_OUT,
        USBPACKET_TYPE_SET_CONFIG, (uint8_t)(configurationValue & 0xFF),
        0, 0, 0, NULL);
    return status;
}

enum USBTransferCode
UsbSetInterface(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               interfaceNumber,
    _In_ uint8_t               alternateSetting)
{
    // SET_INTERFACE goes to the interface: the setting in wValue, the
    // interface number in wIndex.
    return UsbExecutePacket(deviceContext, USBPACKET_DIRECTION_INTERFACE,
        USBPACKET_TYPE_SET_INTERFACE, alternateSetting, 0, interfaceNumber, 0, NULL);
}

enum USBTransferCode
UsbGetStringLanguages(
	_In_ usb_device_context_t*    deviceContext,
    _In_ usb_string_descriptor_t* descriptor)
{
    enum USBTransferCode status;
    
    status = UsbExecutePacket(deviceContext, USBPACKET_DIRECTION_IN,
        USBPACKET_TYPE_GET_DESC, 0, USB_DESCRIPTOR_STRING, 0,
        sizeof(usb_string_descriptor_t), descriptor);
    return status;
}

enum USBTransferCode
UsbGetStringDescriptor(
	_In_  usb_device_context_t* deviceContext,
    _In_  size_t                languageId,
    _In_  size_t                stringIndex,
    _Out_ mstring_t**           stringOut)
{
    usb_unicode_string_descriptor_t* desc;
    enum USBTransferCode             status;
    uint8_t*                         descBytes;
    size_t                           stringBytes = 0;
    
    // The two bytes after the descriptor make room for the terminator when
    // the string fills all of desc->string.
    desc = malloc(sizeof(usb_unicode_string_descriptor_t) + 2);
    if (desc == NULL) {
        return USBTRANSFERCODE_INVALID;
    }

    status = UsbExecutePacket(
            deviceContext,
            USBPACKET_DIRECTION_IN,
            USBPACKET_TYPE_GET_DESC, (uint8_t)
            stringIndex, USB_DESCRIPTOR_STRING,
            (uint16_t)languageId,
            sizeof(usb_unicode_string_descriptor_t) + 2, desc);

    if (status != USBTRANSFERCODE_SUCCESS) {
        free(desc);
        return status;
    }

    // desc->length (bLength) counts the 2 header bytes and the UTF-16 data.
    // The device sets it, so it can be anything from 0 to 255. Limit it to
    // the data that fits in desc->string, and round it down to whole UTF-16
    // characters, so the terminator lands on a character boundary.
    if (desc->length < 2) {
        WARNING("UsbGetStringDescriptor: string %u has a length of %u bytes, using an empty string",
            (unsigned int)stringIndex, desc->length);
    } else {
        stringBytes = desc->length - 2;
    }
    if (stringBytes > sizeof(desc->string)) {
        stringBytes = sizeof(desc->string);
    }
    stringBytes &= ~(size_t)1;

    // Write the terminator through a byte pointer to the whole allocation,
    // since it can land in the two bytes after desc->string.
    descBytes = (uint8_t*)desc;
    descBytes[offsetof(usb_unicode_string_descriptor_t, string) + stringBytes] = 0;
    descBytes[offsetof(usb_unicode_string_descriptor_t, string) + stringBytes + 1] = 0;
    *stringOut = mstr_new_u16((const short*)&desc->string[0]);
    free(desc);
    if (*stringOut == NULL) {
        ERROR("UsbGetStringDescriptor: failed to allocate string %u", (unsigned int)stringIndex);
        return USBTRANSFERCODE_BUFFERERROR;
    }
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbClearFeature(
	_In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               Target, 
    _In_ uint16_t              Index, 
    _In_ uint16_t              Feature)
{
    enum USBTransferCode status;
    
    status = UsbExecutePacket(deviceContext, Target,
        USBPACKET_TYPE_CLR_FEATURE, (uint8_t)Feature & 0xFF,
        (Feature >> 8) & 0xFF, Index, 0, NULL);
    return status;
}

enum USBTransferCode
UsbSetFeature(
	_In_ usb_device_context_t* deviceContext,
	_In_ uint8_t               Target, 
	_In_ uint16_t              Index, 
    _In_ uint16_t              Feature)
{
    enum USBTransferCode status;

    status = UsbExecutePacket(deviceContext, Target,
        USBPACKET_TYPE_SET_FEATURE, (uint8_t)Feature & 0xFF,
        (Feature >> 8) & 0xFF, Index, 0, NULL);
    return status;
}

oserr_t
UsbDetachDevice(
    _In_ uuid_t                controllerId,
    _In_ usb_device_context_t* device)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(device->controller_driver_id);
    oserr_t                  status;
    oserr_t                  detachStatus;

    // Remove the device from the controller before releasing its USB address
    // or destroying the device object in the service. This is also done for a
    // device that never got an address: an xHCI controller already holds a
    // slot for it after the first request, and the slot must be freed so the
    // port can be enumerated again.
    if (ctt_usbhost_device_detach(GetGrachtClient(), &msg.base,
            controllerId,
            device->hub_address,
            device->port_address,
            device->device_address) != 0) {
        TRACE("UsbDetachDevice: the detach request could not be sent");
        return OS_EUNKNOWN;
    }

    // An answer that comes after the limit is dropped by the IPC client.
    status = __AwaitAnswerOrForget(&msg.base, USB_DETACH_TIMEOUT_MS);
    if (status != OS_EOK) {
        TRACE("UsbDetachDevice: no answer to the detach request: %u", status);
        return status;
    }

    if (ctt_usbhost_device_detach_result(GetGrachtClient(), &msg.base, &detachStatus) != 0) {
        TRACE("UsbDetachDevice: the detach answer could not be read");
        return OS_EUNKNOWN;
    }
    TRACE("UsbDetachDevice: detach answered with %u", detachStatus);
    return detachStatus;
}

oserr_t
UsbHubDisablePort(
    _In_ uuid_t  hubDriverId,
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(hubDriverId);
    oserr_t                  status;

    // Disable the port during failure recovery, outside the transfer path.
    if (ctt_usbhub_disable_port(GetGrachtClient(), &msg.base, deviceId, portAddress) != 0) {
        return OS_EUNKNOWN;
    }
    
    status = __AwaitAnswerOrForget(&msg.base, USB_HUB_REQUEST_TIMEOUT_MS);
    if (status != OS_EOK) {
        return status;
    }

    if (ctt_usbhub_disable_port_result(GetGrachtClient(), &msg.base, &status) != 0) {
        return OS_EUNKNOWN;
    }
    return status;
}
