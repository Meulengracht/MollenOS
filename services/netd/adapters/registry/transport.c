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
 *
 * Gracht IPC transport of one adapter port.
 *
 * Reads one Gracht message of the driver at a time, decodes replies for pending
 * control requests, and sends the next requests returned by
 * NetAdapterNextRequest (request-scheduler.c). The worker reads the messages
 * during a pass of the stack and sends the requests after it.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <ioctl.h>

#include "registry-private.h"

// Generated Gracht client stubs.
#include <ctt_netadapter_service_client.h>

// Look for a reply to the currently pending control request, decode it, and
// forward it to NetAdapterHandleRequest.
static void
__GetMessageResult(
    _In_ struct AdapterEntry* entry)
{
    NetAdapterReply_t reply = { 0 };
    int               result = -1;
    int               ready;
    oserr_t           oserr;

    if (!entry->AwaitReply) {
        return;
    }
    
    ready = gracht_client_get_status(entry->Client, &entry->Context.base);
    if (ready == GRACHT_MESSAGE_INPROGRESS) {
        return;
    }

    if (ready == GRACHT_MESSAGE_COMPLETED) {
        switch (entry->Operation) {
            case SERVICE_CTT_NETADAPTER_GET_INFO_ID:
                result = ctt_netadapter_get_info_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status,
                    &reply.Info
                );
                break;
            case SERVICE_CTT_NETADAPTER_OPEN_ID:
                result = ctt_netadapter_open_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status,
                    &reply.Session,
                    &reply.Value,
                    &reply.Link
                );
                break;
            case SERVICE_CTT_NETADAPTER_REGISTER_POOL_ID:
                result = ctt_netadapter_register_pool_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status,
                    &reply.PoolId
                );
                break;
            case SERVICE_CTT_NETADAPTER_CONFIGURE_ID:
                result = ctt_netadapter_configure_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status
                );
                break;
            case SERVICE_CTT_NETADAPTER_PREPARE_RUN_ID:
                result = ctt_netadapter_prepare_run_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status
                );
                break;
            case SERVICE_CTT_NETADAPTER_START_RUN_ID:
                result = ctt_netadapter_start_run_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status
                );
                break;
            case SERVICE_CTT_NETADAPTER_STOP_RUN_ID:
                result = ctt_netadapter_stop_run_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status,
                    &reply.Value
                );
                break;
            case SERVICE_CTT_NETADAPTER_CLOSE_ID:
                result = ctt_netadapter_close_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status
                );
                break;
            case SERVICE_CTT_NETADAPTER_GET_LINK_ID:
                result = ctt_netadapter_get_link_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status,
                    &reply.Link
                );
                break;
            case SERVICE_CTT_NETADAPTER_GET_COUNTERS_ID:
                result = ctt_netadapter_get_counters_result(
                    entry->Client,
                    &entry->Context.base,
                    &reply.Status,
                    &reply.Counters
                );
                break;
            default:
                break;
        }
    }
    
    // Free Gracht's tracking state for this message before handing the reply
    // to the adapter core.
    (void)gracht_client_abandon(entry->Client, &entry->Context.base);
    entry->AwaitReply = false;
    if (result) {
        ERROR("NET-ADAPTER: device %u port %u: the reply to request %u could not be read (message state %i): %i",
              entry->Device, entry->Port, (uint32_t)entry->Operation, ready, result);
        NetAdapterSetProtocolError(entry->Adapter);
        return;
    }

    // A reply that the session no longer waits for is answered with OS_ENOENT
    // and changes nothing. A reply that breaks a rule fails the session, and
    // the session core logs the rule. Only a call that the session core could
    // not take at all is left to report here.
    oserr = NetAdapterHandleRequest(
        entry->Adapter,
        entry->Driver,
        entry->Serial,
        &reply,
        entry->Now
    );
    if (oserr == OS_EINVALPARAMS) {
        ERROR("NET-ADAPTER: device %u port %u: the session core did not take the reply to request %u",
              entry->Device, entry->Port, (uint32_t)entry->Operation);
    }

    // Cache the opened session ID + generation so client.c can validate
    // incoming unsolicited events before calling into the adapter core.
    if (entry->Operation == SERVICE_CTT_NETADAPTER_OPEN_ID && reply.Status == OS_EOK) {
        entry->Session = reply.Session;
    }
}

// Log when the sends of a port start to fail and when they work again. A driver that
// reads nothing for a while makes every send fail, so a line for each would fill the
// log. A session that ends while its sends fail gets no second line. The entry is
// written anew then, and the next session starts with sends that work.
static void
__UpdateSendState(
    _In_ struct AdapterEntry*       entry,
    _In_ const NetAdapterRequest_t* request,
    _In_ int                        status)
{
    if (status != 0) {
        entry->FailedSends++;
        if (entry->SendState == ADAPTER_SEND_WORKING) {
            WARNING("NET-ADAPTER: device %u port %u: sending request %u failed: %i, failed requests are sent again",
                    entry->Device, entry->Port, (uint32_t)request->Operation, status);
            entry->SendState = ADAPTER_SEND_FAILING;
        }
        return;
    }

    if (entry->SendState == ADAPTER_SEND_FAILING) {
        DEBUG("NET-ADAPTER: device %u port %u: sending works again after %u failed sends",
              entry->Device, entry->Port, entry->FailedSends);
        entry->SendState = ADAPTER_SEND_WORKING;
        entry->FailedSends = 0;
    }
}

// Send one scheduled request over Gracht. Control requests save entry->Context
// so __GetMessageResult can later read the reply.
static void
__HandleMessageRequest(
        struct AdapterEntry*       entry,
        const NetAdapterRequest_t* request)
{
    // Gracht message IDs are 32-bit and must not wrap while older replies might
    // still arrive. Reserve the last 64 IDs for CLOSE and retry traffic.
    if (entry->SentFrames >= UINT32_MAX - 64 &&
        request->Operation != SERVICE_CTT_NETADAPTER_CLOSE_ID) {
        WARNING("NET-ADAPTER: device %u port %u has nearly used up its message ids, closing the session",
                entry->Device, entry->Port);
        NetAdapterClose(entry->Adapter);
        return;
    }
    if (entry->SentFrames == UINT32_MAX - 1) {
        ERROR("NET-ADAPTER: device %u port %u has used up its message ids before CLOSE was sent",
              entry->Device, entry->Port);
        NetAdapterSetProtocolError(entry->Adapter);
        return;
    }
    entry->SentFrames++;
    struct vali_link_message       context = VALI_MSG_INIT_HANDLE(entry->Driver);
    struct gracht_message_context* message = &context.base;
    bool                           control = NetAdapterRequestIsControl(request);
    if (control) {
        // Drop any stale Gracht context before sending a retry or new control request.
        if (entry->AwaitReply) {
            (void)gracht_client_abandon(entry->Client, &entry->Context.base);
        }
        entry->Context = context;
        message = &entry->Context.base;
        entry->Serial = request->Serial;
        entry->Operation = request->Operation;
        entry->AwaitReply = false;
    }
    int result = -1;
    switch (request->Operation) {
        case SERVICE_CTT_NETADAPTER_GET_INFO_ID:
            result =
                    ctt_netadapter_get_info(entry->Client, message, request->Device, request->Port);
            break;
        case SERVICE_CTT_NETADAPTER_OPEN_ID:
            result = ctt_netadapter_open(entry->Client,
                                         message,
                                         request->Device,
                                         request->Port,
                                         request->Value);
            break;
        case SERVICE_CTT_NETADAPTER_REGISTER_POOL_ID:
            result = ctt_netadapter_register_pool(
                    entry->Client, message, &request->Session, request->Value, &request->Pool);
            break;
        case SERVICE_CTT_NETADAPTER_CONFIGURE_ID:
            result = ctt_netadapter_configure(entry->Client,
                                              message,
                                              &request->Session,
                                              request->Mtu,
                                              CTT_NETADAPTER_RX_FILTER_UNICAST |
                                                      CTT_NETADAPTER_RX_FILTER_BROADCAST);
            break;
        case SERVICE_CTT_NETADAPTER_PREPARE_RUN_ID:
            result = ctt_netadapter_prepare_run(
                    entry->Client, message, &request->Session, request->Run);
            break;
        case SERVICE_CTT_NETADAPTER_START_RUN_ID:
            result = ctt_netadapter_start_run(
                    entry->Client, message, &request->Session, request->Run, request->Value);
            break;
        case SERVICE_CTT_NETADAPTER_STOP_RUN_ID:
            result = ctt_netadapter_stop_run(
                    entry->Client, message, &request->Session, request->Run, request->Value);
            break;
        case SERVICE_CTT_NETADAPTER_CLOSE_ID:
            result = ctt_netadapter_close(entry->Client, message, &request->Session);
            break;
        case SERVICE_CTT_NETADAPTER_GET_LINK_ID:
            result = ctt_netadapter_get_link(entry->Client, message, &request->Session);
            break;
        case SERVICE_CTT_NETADAPTER_GET_COUNTERS_ID:
            result = ctt_netadapter_get_counters(entry->Client, message, &request->Session);
            break;
        case SERVICE_CTT_NETADAPTER_POST_RX_BATCH_ID:
            result = ctt_netadapter_post_rx_batch(entry->Client,
                                                  message,
                                                  &request->Session,
                                                  request->Run,
                                                  request->Value,
                                                  &request->Ack,
                                                  request->Packets,
                                                  request->Count);
            break;
        case SERVICE_CTT_NETADAPTER_SUBMIT_TX_BATCH_ID:
            result = ctt_netadapter_submit_tx_batch(entry->Client,
                                                    message,
                                                    &request->Session,
                                                    request->Run,
                                                    request->Value,
                                                    &request->Ack,
                                                    request->Packets,
                                                    request->Count);
            break;
        case SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID:
            result = ctt_netadapter_acknowledge(
                    entry->Client, message, &request->Session, &request->Ack);
            break;
        case SERVICE_CTT_NETADAPTER_DRAIN_ID:
            result = ctt_netadapter_drain(entry->Client,
                                          message,
                                          &request->Session,
                                          request->Value,
                                          request->After,
                                          request->Count,
                                          &request->Ack);
            break;
    }
    if (control) {
        entry->AwaitReply = result == 0;
    }
    // A request whose send failed did not reach the driver. The scheduler's retry
    // timers send it later, as they do when a reply is lost. The batch, run, or
    // registration ID stays the same, so the driver can spot duplicates. The
    // fresh Gracht message ID only routes the reply.
    __UpdateSendState(entry, request, result);
}

bool
NetAdapterTransportHasMessage(
    _In_ const struct AdapterEntry* entry)
{
    int bytesAvailable = 0;

    // The descriptor reads this from memory that it shares with the kernel, so
    // the question costs no system call.
    if (ioctl(entry->Endpoint, FIONREAD, &bytesAvailable) != 0) {
        WARNING_ONCE(netadapter_message_check,
                     "NET-ADAPTER: device %u port %u: asking for the messages of the driver failed: %i",
                     entry->Device, entry->Port, errno);
        return false;
    }
    return bytesAvailable != 0;
}

void
NetAdapterTransportReadMessage(
    _In_ struct AdapterEntry* entry,
    _In_ uint64_t             now)
{
    int status;

    entry->Now = now;

    // Bad or late messages are ignored. Lost replies time out and retry up
    // to RetryLimit instead of pretending packets were rejected. An empty inbox
    // gives ENODATA. Only EPIPE signals a broken connection that warrants closing.
    status = gracht_client_wait_message(entry->Client, NULL, 0);
    if (status != 0 && errno == EPIPE) {
        WARNING("NET-ADAPTER: device %u port %u: the connection to the driver broke, closing the session",
                entry->Device, entry->Port);
        NetAdapterClose(entry->Adapter);
    }

    // The message can be the reply to the pending control request. The session
    // gets it before the next event is read.
    __GetMessageResult(entry);
}

bool
NetAdapterTransportSendRequests(
    _In_ struct AdapterEntry* entry,
    _In_ uint64_t             now)
{
    const NetAdapterRequest_t* request;

    entry->Now = now;
    for (int i = 0; i < NET_ADAPTER_REQUEST_BUDGET; ++i) {
        // The session core logs a failure and changes its state for it, so the
        // status only says here that there is nothing to send.
        if (NetAdapterNextRequest(entry->Adapter, now, &request) != OS_EOK) {
            return false;
        }
        __HandleMessageRequest(entry, request);
    }
    return true;
}
