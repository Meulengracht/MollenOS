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
 * Gracht IPC client setup and incoming driver event handlers.
 *
 * Bridges per-port Gracht IPC connections into NetAdapterEvent,
 * NetAdapterLinkChanged, and NetAdapterClose.
 */

#include <ddk/utils.h>
#include <ioset.h>
#include <errno.h>
#include <string.h>

// Generated Gracht client protocol definitions.
#include <ctt_netadapter_service_client.h>

#include "registry-private.h"

static const struct ctt_netadapter_client_events g_netadapterEvents;

int
NetAdapterClientCreate(
    _In_  int                  eventSet,
    _In_  struct AdapterEntry* entry,
    _Out_ gracht_client_t**    clientOut)
{
    struct gracht_link_vali*      link;
    gracht_client_configuration_t config;
    gracht_client_t*              client;
    int                           iod;
    int                           status;
    
    // Give each port its own Gracht client and buffer instead of sharing
    // GetGrachtClient(). Under heavy traffic, one busy adapter cannot stall
    // unrelated control or adapter traffic.
    status = gracht_link_vali_create(&link);
    if (status) {
        return status;
    }
    
    // A send to a driver without room fails at once. The session sends a lost message
    // again, so a queue in the runtime would only add old copies of it.
    gracht_link_vali_set_send_mode(link, GRACHT_LINK_VALI_SEND_NO_WAIT);

    gracht_client_configuration_init(&config);
    gracht_client_configuration_set_link(&config, (struct gracht_link*)link);

    // The events of the client are delivered for this entry.
    gracht_client_configuration_set_context(&config, entry);

    // Size the client's message buffer to the largest allowed protocol frame.
    gracht_client_configuration_set_max_msg_size(
        &config,
        CTT_NETADAPTER_LIMIT_FRAME_BYTES
    );
    
    // From here on, the client manages link and frees it if creation fails.
    status = gracht_client_create(&config, &client);
    if (status) {
        return status;
    }
   
    // Open the underlying IPC connection.
    status = gracht_client_connect(client);
    if (status) {
        gracht_client_shutdown(client);
        return status;
    }

    // Register the netadapter event handlers on this connection.
    status = ctt_netadapter_client_register(client, &g_netadapterEvents);
    if (status) {
        ERROR("NetAdapterClientCreate: registering the netadapter events failed: %i", errno);
        gracht_client_shutdown(client);
        return status;
    }

    // Add the client descriptor to the worker's I/O set so incoming driver
    // replies and events wake the worker thread right away.
    iod = gracht_client_iod(client);
    status = ioset_ctrl(
        eventSet,
        IOSET_ADD,
        iod,
        &(struct ioset_event){
            .events = IOSETIN | IOSETLVT, 
            .data.iod = iod
        }
    );
    if (status) {
        gracht_client_shutdown(client);
        return status;
    }
    *clientOut = client;
    return 0;
}

void
NetAdapterClientDestroy(
    _In_ int              eventSet,
    _In_ gracht_client_t* client)
{
    int iod;
    int status;

    if (client == NULL) {
        return;
    }
    
    // Remove from the worker's I/O set before shutting down the descriptor.
    // A failed removal is only logged, and the client is shut down either way.
    iod = gracht_client_iod(client);
    status = ioset_ctrl(
        eventSet,
        IOSET_DEL,
        iod,
        &(struct ioset_event){
            .events = IOSETIN | IOSETLVT,
            .data.iod = iod
        }
    );
    if (status) {
        WARNING("NetAdapterClientDestroy: removing client descriptor %i from the I/O set failed: %i",
            iod, status);
    }
    gracht_client_shutdown(client);
}

// Returns the entry an event of client is for. context is the entry the client
// was created for, and operation is the id of the event. The registry lock must
// be held.
static struct AdapterEntry*
__FindSession(
    _In_ gracht_client_t*                     client,
    _In_ void*                                context,
    _In_ uint8_t                              operation,
    _In_ const struct ctt_netadapter_session* session)
{
    struct AdapterEntry* entry = context;

    // Drop events once the entry no longer has an adapter that uses this client.
    if (entry->Adapter == NULL || entry->Client != client) {
        return NULL;
    }

    // Drop events whose session ID or generation does not match the active port.
    // Log the first one only, so a driver that keeps using an old session cannot
    // fill the log.
    if (entry->Session.id != session->id || entry->Session.generation != session->generation) {
        if (entry->Session.id == 0 && entry->Session.generation == 0) {
            // The identity is zero until the reply to OPEN is applied, and the
            // events of a poll are handled before its reply. A driver that reports
            // its link right after that reply gets here, which is normal. The
            // session asks for the link once it is open.
            if (entry->EarlyEvents++ == 0) {
                TRACE("NET-ADAPTER: device %u port %u: event %u for session %llu generation %llu was dropped, "
                      "the port has no session yet",
                      entry->Device, entry->Port, (uint32_t)operation,
                      (unsigned long long)session->id, (unsigned long long)session->generation);
            }
        } else if (entry->DroppedEvents++ == 0) {
            WARNING("NET-ADAPTER: device %u port %u: event %u for session %llu generation %llu was dropped, "
                    "the port has session %llu generation %llu",
                    entry->Device, entry->Port, (uint32_t)operation,
                    (unsigned long long)session->id, (unsigned long long)session->generation,
                    (unsigned long long)entry->Session.id, (unsigned long long)entry->Session.generation);
        }
        return NULL;
    }
    return entry;
}

// Hands an event of the driver to the session core. A stale event changes
// nothing and is answered with OS_ENOENT. An event that breaks a rule fails
// the session, and the session core logs the rule. That leaves one answer to
// report here: an event the session core does not know.
static void
__DeliverEvent(
    _In_ struct AdapterEntry*     entry,
    _In_ const NetAdapterEvent_t* event)
{
    oserr_t oserr;

    oserr = NetAdapterEvent(entry->Adapter, entry->Driver, event, entry->Now);
    if (oserr == OS_EINVALPARAMS) {
        ERROR("NET-ADAPTER: device %u port %u: the session core does not know event %u",
              entry->Device, entry->Port, (uint32_t)event->Operation);
    }
}

// Fails the session of a port whose driver sent more records than one event
// may carry. The records are not read.
static void
__RejectOversizedEvent(
    _In_ struct AdapterEntry* entry,
    _In_ uint32_t             count)
{
    ERROR("NET-ADAPTER: device %u port %u: the driver sent an event with %u records, a batch holds %u",
          entry->Device, entry->Port, count, NET_ADAPTER_BATCH_MAX);
    NetAdapterSetProtocolError(entry->Adapter);
}

static void
__OnBatchAdmitted(
        gracht_client_t*                       client,
        void*                                  context,
        const struct ctt_netadapter_session*   session,
        const uint64_t                         run,
        const uint64_t                         batch,
        const oserr_t                          status,
        const struct ctt_netadapter_admission* records,
        const uint32_t                         count,
        const struct ctt_netadapter_progress*  progress)
{
    struct AdapterEntry* entry = __FindSession(
        client,
        context,
        SERVICE_CTT_NETADAPTER_EVENT_BATCH_ADMITTED_ID,
        session
    );
    NetAdapterEvent_t    event;
    if (!entry) {
        return;
    }
    
    // Generated decoder arrays are temporary and only valid during this callback.
    // Check count first, then copy the records into NetAdapterEvent_t.
    if (count > NET_ADAPTER_BATCH_MAX) {
        __RejectOversizedEvent(entry, count);
        return;
    }
    
    event = (NetAdapterEvent_t){
        .Operation = SERVICE_CTT_NETADAPTER_EVENT_BATCH_ADMITTED_ID,
        .Session = *session,
        .Run = run,
        .Id = batch,
        .Status = status,
        .Count = count,
        .Progress = *progress
    };
    if (count) {
        memcpy(event.Admissions, records, count * sizeof(*records));
    }
    __DeliverEvent(entry, &event);
}

static void
__OnCompletions(
        gracht_client_t*                        client,
        void*                                   context,
        const struct ctt_netadapter_session*    session,
        const uint64_t                          request,
        const struct ctt_netadapter_completion* records,
        const uint32_t                          count,
        const struct ctt_netadapter_progress*   progress)
{
    struct AdapterEntry* entry = __FindSession(
        client,
        context,
        SERVICE_CTT_NETADAPTER_EVENT_COMPLETIONS_ID,
        session
    );
    NetAdapterEvent_t    event;
    
    if (!entry) {
        return;
    }
    
    // Copy completion records out before the generated decoder buffer disappears.
    if (count > NET_ADAPTER_BATCH_MAX) {
        __RejectOversizedEvent(entry, count);
        return;
    }
    event = (NetAdapterEvent_t){
        .Operation = SERVICE_CTT_NETADAPTER_EVENT_COMPLETIONS_ID,
        .Session = *session,
        .Id = request,
        .Count = count,
        .Progress = *progress
    };
    if (count) {
        memcpy(event.Completions, records, count * sizeof(*records));
    }
    __DeliverEvent(entry, &event);
}

static void
__OnDrainEnd(
        gracht_client_t*                      client,
        void*                                 context,
        const struct ctt_netadapter_session*  session,
        const uint64_t                        id,
        const oserr_t                         status,
        const uint64_t                        after,
        const uint64_t                        through,
        const uint32_t                        count,
        const uint64_t                        highest,
        const struct ctt_netadapter_progress* progress)
{
    struct AdapterEntry* entry = __FindSession(
        client,
        context,
        SERVICE_CTT_NETADAPTER_EVENT_DRAIN_END_ID,
        session
    );
    NetAdapterEvent_t    event;
    
    if (!entry) {
        return;
    }

    event = (NetAdapterEvent_t){
        .Operation = SERVICE_CTT_NETADAPTER_EVENT_DRAIN_END_ID,
        .Session = *session,
        .Id = id,
        .Status = status,
        .After = after,
        .Through = through,
        .Count = count,
        .Highest = highest,
        .Progress = *progress
    };
    __DeliverEvent(entry, &event);
}

static void
__OnAckProgress(
        gracht_client_t*                      client,
        void*                                 context,
        const struct ctt_netadapter_session*  session,
        const struct ctt_netadapter_ack*      ack,
        const oserr_t                         status,
        const struct ctt_netadapter_progress* progress)
{
    struct AdapterEntry* entry = __FindSession(
        client,
        context,
        SERVICE_CTT_NETADAPTER_EVENT_ACK_PROGRESS_ID,
        session
    );
    NetAdapterEvent_t    event;
    
    if (!entry) {
        return;
    }

    event = (NetAdapterEvent_t){
        .Operation = SERVICE_CTT_NETADAPTER_EVENT_ACK_PROGRESS_ID,
        .Session = *session,
        .Status = status,
        .Ack = *ack,
        .Progress = *progress
    };
    __DeliverEvent(entry, &event);
}

static void
__OnLinkChanged(
        gracht_client_t*                     client,
        void*                                context,
        const struct ctt_netadapter_session* session,
        const struct ctt_netadapter_link*    link)
{
    struct AdapterEntry* entry = __FindSession(
        client,
        context,
        SERVICE_CTT_NETADAPTER_EVENT_LINK_CHANGED_ID,
        session
    );
    oserr_t              oserr;

    if (!entry) {
        return;
    }

    // A report for a session that is closing or gone is answered with
    // OS_ENOENT and changes nothing. A report that breaks a rule fails the
    // session, and the session core logs the rule.
    oserr = NetAdapterLinkChanged(entry->Adapter, entry->Driver, session, link);
    if (oserr == OS_EINVALPARAMS) {
        ERROR("NET-ADAPTER: device %u port %u: the driver sent a link change without a link report",
              entry->Device, entry->Port);
    }
}

static void
__OnFault(
        gracht_client_t*                     client,
        void*                                context,
        const struct ctt_netadapter_session* session,
        const struct ctt_netadapter_fault*   fault)
{
    struct AdapterEntry* entry = __FindSession(
        client,
        context,
        SERVICE_CTT_NETADAPTER_EVENT_FAULT_ID,
        session
    );

    if (!entry) {
        return;
    }

    // Driver reported a fatal fault on this session. Start an orderly close and
    // keep the status as the last error. The worker opens a new session once
    // this one is closed (see __ReattachFailedSession in registry.c).
    ERROR("NET-ADAPTER: device %u port %u: the driver reported fault %u in operation %u, batch %llu, "
          "closing the session",
          entry->Device, entry->Port, fault->status, fault->operation_id, (unsigned long long)fault->batch_id);
    entry->Adapter->LastError = fault->status;
    NetAdapterClose(entry->Adapter);
}

// The events a netadapter driver sends. Each port's client delivers them with
// the port's registry entry as its context.
static const struct ctt_netadapter_client_events g_netadapterEvents = {
    .batch_admitted = __OnBatchAdmitted,
    .completions    = __OnCompletions,
    .drain_end      = __OnDrainEnd,
    .ack_progress   = __OnAckProgress,
    .link_changed   = __OnLinkChanged,
    .fault          = __OnFault
};
