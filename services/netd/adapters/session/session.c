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
 * Adapter session lifecycle, negotiation, state, and event validation.
 * 
 */

#define __need_minmax
#include <os/osdefs.h>
#include <ddk/utils.h>
#include "session-private.h"

void
NetAdapterGetStatus(
    _In_  const NetAdapterSession_t* adapter,
    _Out_ NetAdapterStatus_t*        statusOut)
{
    memset(statusOut, 0, sizeof(*statusOut));
    statusOut->State = adapter->State;
    statusOut->Mtu = adapter->Mtu;
    statusOut->TxSlots = adapter->Queues[NET_ADAPTER_TX].Slots;
    statusOut->Mac[0] = adapter->Info.current_mac.octet0;
    statusOut->Mac[1] = adapter->Info.current_mac.octet1;
    statusOut->Mac[2] = adapter->Info.current_mac.octet2;
    statusOut->Mac[3] = adapter->Info.current_mac.octet3;
    statusOut->Mac[4] = adapter->Info.current_mac.octet4;
    statusOut->Mac[5] = adapter->Info.current_mac.octet5;
}

void
NetAdapterSetState(
    _In_ NetAdapterSession_t* adapter,
    _In_ enum NetAdapterState state)
{
    NetAdapterStatus_t status;

    if (adapter->State == state) {
        return;
    }

    // Fire the State callback immediately when the state changes. Packets for the
    // new state only start later, so consumers always see the new state and MTU
    // before any packet that depends on them.
    adapter->State = state;
    if (adapter->Callbacks.State) {
        NetAdapterGetStatus(adapter, &status);
        adapter->Callbacks.State(adapter->Callbacks.Context, &status);
    }
}

bool
NetAdapterMatchesSession(
    _In_ const NetAdapterSession_t*           adapter,
    _In_ uuid_t                               driver,
    _In_ const struct ctt_netadapter_session* session)
{
    if (adapter == NULL || session == NULL || session->id == 0) {
        return false;
    }

    // Driver UUID, session ID, and generation must all match.
    return driver == adapter->Driver && 
           session->id == adapter->Session.id && 
           session->generation == adapter->Session.generation;
}

void
NetAdapterMarkFailed(
    _In_ NetAdapterSession_t* adapter,
    _In_ oserr_t              status)
{
    adapter->LastError = status;
    adapter->Control.Pending = false;
    
    // If a session is already open, close it with the driver before tearing down
    // shared buffers. Without a session, jump straight to FAILED. The caller
    // has logged the rule that was broken. This line says what happens next.
    if (adapter->Session.id) {
        ERROR("NET-ADAPTER: device %u port %u failed in state %u with error %u, closing its session",
              adapter->Device, adapter->Port, (uint32_t)adapter->State, status);
        adapter->Intent.CloseRequested = true;
        NetAdapterSetState(adapter, NET_ADAPTER_CLOSING);
    } else {
        ERROR("NET-ADAPTER: device %u port %u failed in state %u with error %u, it has no session to close",
              adapter->Device, adapter->Port, (uint32_t)adapter->State, status);
        NetAdapterSetState(adapter, NET_ADAPTER_FAILED);
    }
}

void
NetAdapterQuarantine(
    _In_ NetAdapterSession_t* adapter,
    _In_ oserr_t              status)
{
    // The pending request is the step that left the session undecided.
    ERROR("NET-ADAPTER: device %u port %u is quarantined in state %u with error %u, request %u was not settled",
          adapter->Device, adapter->Port, (uint32_t)adapter->State, status,
          (uint32_t)adapter->Control.Request.Operation);
    adapter->LastError = status;
    NetAdapterSetState(adapter, NET_ADAPTER_QUARANTINED);
}

void
NetAdapterConfigInitializeDefault(
    _In_ NetAdapterConfig_t* config)
{
    if (config == NULL) {
        return;
    }

    *config = (NetAdapterConfig_t){
        .TxSlots = NET_ADAPTER_TX_SLOTS_DEFAULT,
        .RxSlots = NET_ADAPTER_RX_SLOTS_DEFAULT,
        .Mtu = NET_ADAPTER_MTU_AUTO,
        .MemoryBudget = NET_ADAPTER_MEMORY_BUDGET_DEFAULT,
        .RetryMilliseconds = NET_ADAPTER_RETRY_MILLISECONDS_DEFAULT,
        .RetryLimit = NET_ADAPTER_RETRY_LIMIT_DEFAULT,
        .PollMilliseconds = NET_ADAPTER_POLL_MILLISECONDS_DEFAULT,
        .IdlePollMilliseconds = NET_ADAPTER_IDLE_POLL_MILLISECONDS_DEFAULT,
        .RxRetainedSlots = NET_ADAPTER_RX_RETAINED_SLOTS_DEFAULT,
        .RxCopySlots = NET_ADAPTER_RX_COPY_SLOTS_DEFAULT,
        .BatchWindow = NET_ADAPTER_BATCH_WINDOW_DEFAULT,
        .Features = NET_ADAPTER_FEATURES_DEFAULT
    };
}

// TODO: Check realistic upper/lower bounds instead of only checking for zero.
static bool
__VerifyConfigurationValues(
    _In_ const NetAdapterConfig_t* config)
{
    if (config->TxSlots == 0 || config->RxSlots == 0) {
        return false;
    }

    if (config->MemoryBudget == 0) {
        return false;
    }

    if (config->RetryMilliseconds == 0) {
        return false;
    }

    if (config->RetryLimit == 0) {
        return false;
    }

    if (config->PollMilliseconds == 0 || config->IdlePollMilliseconds == 0) {
        return false;
    }

    if (config->MemoryBudget <= sizeof(NetAdapterSession_t)) {
        return false;
    }

    if (config->BatchWindow == 0 || config->BatchWindow > NET_ADAPTER_WINDOW_MAX) {
        return false;
    }

    // Only the features in NET_ADAPTER_FEATURES_KNOWN can be asked for.
    if (config->Features & ~NET_ADAPTER_FEATURES_KNOWN) {
        return false;
    }

    return true;
}

oserr_t
NetAdapterCreate(
    _In_  uuid_t                       device,
    _In_  uuid_t                       driver,
    _In_  uint32_t                     port,
    _In_  const NetAdapterConfig_t*    config,
    _In_  const NetAdapterCallbacks_t* callbacks,
    _Out_ NetAdapterSession_t**        adapterOut)
{
    NetAdapterSession_t* adapter;

    if (!device || !driver || !config || !adapterOut) {
        return OS_EINVALPARAMS;
    }
    *adapterOut = NULL;
    
    if (!__VerifyConfigurationValues(config)) {
        return OS_EINVALPARAMS;
    }
    
    adapter = calloc(1, sizeof(NetAdapterSession_t));
    if (!adapter) {
        return OS_EOOM;
    }
    
    adapter->Device = device;
    adapter->Driver = driver;
    adapter->Port = port;
    adapter->Config = *config;
    
    if (callbacks) {
        adapter->Callbacks = *callbacks;
    }

    // Every counter starts at 1 so zero stays reserved as "unset".
    adapter->Control.NextSerial = 1;
    adapter->Window.NextBatch = 1;
    adapter->Tx.QueueOrder = 1;
    adapter->Window.Run = 1;
    // Post RX buffers first so incoming traffic starts flowing before TX.
    adapter->Window.PreferRx = true;
    
    *adapterOut = adapter;
    return OS_EOK;
}

void
NetAdapterSetCallbacks(
    _In_ NetAdapterSession_t*         adapter,
    _In_ const NetAdapterCallbacks_t* callbacks)
{
    if (adapter == NULL) {
        return;
    }

    if (callbacks) {
        adapter->Callbacks = *callbacks;
    } else {
        adapter->Callbacks = (NetAdapterCallbacks_t){ 0 };
    }
}

oserr_t
NetAdapterDestroy(
    _In_ NetAdapterSession_t** adapterOut)
{
    NetAdapterSession_t* adapter;
    oserr_t              status;

    if (adapterOut == NULL) {
        return OS_EINVALPARAMS;
    } else if (*adapterOut == NULL) {
        return OS_EOK;
    }
    
    adapter = *adapterOut;
    
    // Wait until the session is fully closed or failed without an open session.
    if (adapter->State != NET_ADAPTER_CLOSED && adapter->State != NET_ADAPTER_FAILED) {
        return OS_EBUSY;
    }

    // Wait until consumers return every kept RX packet.
    if (adapter->Rx.Copy.Retained || adapter->Rx.PoolRetained) {
        return OS_EBUSY;
    }
    
    // Free shared-memory pools first. This fails with OS_EBUSY if a caller
    // still holds a TX packet handle.
    status = NetBuffersDestroy(&adapter->Buffers);
    if (status != OS_EOK) {
        return status;
    }
    
    // Free netd's private lease arrays and backup RX copy buffers.
    free(adapter->Queues[NET_ADAPTER_TX].Leases);
    free(adapter->Queues[NET_ADAPTER_RX].Leases);
    free(adapter->Rx.Copy.Entries);
    free(adapter->Rx.Copy.Bytes);
    free(adapter);
    
    *adapterOut = NULL;
    return OS_EOK;
}

/**
 * @brief Validate and cache a link status snapshot from the driver, then notify
 * the Link callback if the sequence number moved forward.
 * @param adapter Adapter to update.
 * @param link Link report from the driver.
 * @return OS_EOK if applied or safely ignored as an older report, or
 *         OS_EPROTOCOL if the report has invalid enums or conflicts with an
 *         already-seen sequence number.
 */
static oserr_t
__UpdateLink(
    _In_ NetAdapterSession_t*              adapter,
    _In_ const struct ctt_netadapter_link* link)
{
    // Treat link reports as untrusted driver input. Require a nonzero sequence
    // for ordering and check that status and duplex fall in known ranges.
    if (!link->sequence || link->status < CTT_NETADAPTER_LINK_STATUS_UNKNOWN ||
        link->status > CTT_NETADAPTER_LINK_STATUS_UP ||
        link->duplex < CTT_NETADAPTER_DUPLEX_UNKNOWN || link->duplex > CTT_NETADAPTER_DUPLEX_FULL) {
        ERROR("NET-ADAPTER: device %u port %u: link report %llu has status %u and duplex %u, which netd does not know",
              adapter->Device, adapter->Port, (unsigned long long)link->sequence,
              (uint32_t)link->status, (uint32_t)link->duplex);
        return OS_EPROTOCOL;
    }

    // Ignore older reports that arrive late so cached link state never rolls back.
    if (link->sequence < adapter->Link.sequence) {
        return OS_EOK;
    }

    // Same sequence with identical values is a harmless repeat. Same sequence
    // with changed values breaks protocol rules.
    if (link->sequence == adapter->Link.sequence) {
        if (link->status != adapter->Link.status || link->duplex != adapter->Link.duplex ||
            link->speed_bps != adapter->Link.speed_bps) {
            ERROR("NET-ADAPTER: device %u port %u: link report %llu was repeated with other values",
                  adapter->Device, adapter->Port, (unsigned long long)link->sequence);
            return OS_EPROTOCOL;
        }
        return OS_EOK;
    }
    adapter->Link = *link;
    
    if (adapter->Callbacks.Link) {
        adapter->Callbacks.Link(adapter->Callbacks.Context, link);
    }
    return OS_EOK;
}

oserr_t
NetAdapterLinkChanged(
    _In_ NetAdapterSession_t*                 adapter,
    _In_ uuid_t                               driver,
    _In_ const struct ctt_netadapter_session* session,
    _In_ const struct ctt_netadapter_link*    link)
{
    oserr_t status;

    if (!NetAdapterMatchesSession(adapter, driver, session)) {
        return OS_ENOENT;
    }
    
    if (adapter->State == NET_ADAPTER_CLOSED || adapter->Intent.CloseRequested ||
        adapter->State == NET_ADAPTER_QUARANTINED) {
        return OS_ENOENT;
    }
    
    if (!link) {
        return OS_EINVALPARAMS;
    }
    
    status = __UpdateLink(adapter, link);
    if (status != OS_EOK) {
        NetAdapterMarkFailed(adapter, status);
    }
    return status;
}

void
NetAdapterRefreshCounters(
    _In_ NetAdapterSession_t* adapter)
{
    if (adapter == NULL) {
        return;
    }
    adapter->Intent.CountersNeeded = true;
}

void
NetAdapterStop(
    _In_ NetAdapterSession_t* adapter)
{
    if (adapter == NULL) {
        return;
    }

    // A stop that the driver has already answered stays as it is.
    if (adapter->Intent.Stop == ADAPTER_STOP_NONE) {
        adapter->Intent.Stop = ADAPTER_STOP_REQUESTED;
    }
}

void
NetAdapterClose(
    _In_ NetAdapterSession_t* adapter)
{
    if (adapter == NULL) {
        return;
    }
    adapter->Intent.CloseRequested = true;
}

oserr_t
NetAdapterStart(
    _In_ NetAdapterSession_t* adapter)
{
    if (adapter == NULL) {
        return OS_EINVALPARAMS;
    }

    // Only a stopped adapter can begin a new traffic run.
    if (adapter->State != NET_ADAPTER_STOPPED) {
        return OS_EBUSY;
    }

    adapter->Intent.Stop = ADAPTER_STOP_NONE;

    // Each start gets a fresh run ID so packets from an earlier run are rejected.
    if (adapter->Window.Run == UINT64_MAX) {
        ERROR("NET-ADAPTER: device %u port %u has used up its run ids", adapter->Device, adapter->Port);
        NetAdapterMarkFailed(adapter, OS_EOVERFLOW);
        return OS_EOVERFLOW;
    }
    adapter->Window.Run++;
    // Enter PREPARE so the scheduler re-prepares the driver and primes RX buffers.
    NetAdapterSetState(adapter, NET_ADAPTER_PREPARE);
    return OS_EOK;
}

void
NetAdapterSnapshot(
    _In_  const NetAdapterSession_t* adapter,
    _Out_ NetAdapterSnapshot_t*      snapshotOut)
{
    if (!adapter || !snapshotOut) {
        return;
    }

    memset(snapshotOut, 0, sizeof(*snapshotOut));
    snapshotOut->State = adapter->State;
    snapshotOut->Mtu = adapter->Mtu;
    snapshotOut->LastError = adapter->LastError;
    snapshotOut->Run = adapter->Window.Run;
    snapshotOut->AdmittedBatch = adapter->Window.Admitted;
    snapshotOut->RetiredBatch = adapter->Window.Retired;
    
    for (uint32_t i = 0; i < adapter->Window.Size; ++i) {
        if (adapter->Window.Batches[i].State != ADAPTER_BATCH_FREE) {
            snapshotOut->PendingBatches++;
        }
    }
    
    snapshotOut->Info = adapter->Info;
    snapshotOut->Link = adapter->Link;
    snapshotOut->Counters = adapter->Counters;
    snapshotOut->RxPoolRetained = adapter->Rx.PoolRetained;
    snapshotOut->RxRetentionLimit = adapter->Rx.RetentionLimit;
    snapshotOut->RxCopyRetained = adapter->Rx.Copy.Retained;
    snapshotOut->RxFallbackCopies = adapter->Rx.FallbackCopies;
    snapshotOut->RxDropped = adapter->Rx.Dropped;
    
    if (adapter->Buffers) {
        NetBuffersGetStats(adapter->Buffers, &snapshotOut->Buffers);
    }
}

void
NetAdapterSetProtocolError(
    _In_ NetAdapterSession_t* adapter)
{
    if (!adapter) {
        return;
    }

    // The driver can end while the transport still waits for a reply. The reply
    // that could not be read then belongs to a session that is closed already.
    if (adapter->State == NET_ADAPTER_CLOSED) {
        return;
    }

    if (!adapter->Control.Pending) {
        NetAdapterMarkFailed(adapter, OS_EPROTOCOL);
        return;
    }
    
    switch (adapter->Control.Request.Operation) {
        case SERVICE_CTT_NETADAPTER_OPEN_ID:
        case SERVICE_CTT_NETADAPTER_CLOSE_ID:
            NetAdapterQuarantine(adapter, OS_EPROTOCOL);
            break;
        default:
            NetAdapterMarkFailed(adapter, OS_EPROTOCOL);
            break;
    }
}

static bool
__VerifyNetAdapterInfo(
    _In_ NetAdapterSession_t* adapter)
{
    // Confirm the requested port index exists on this device.
    if (adapter->Port >= adapter->Info.port_count) {
        ERROR("NET-ADAPTER: device %u port %u does not exist, the driver reports %u ports",
              adapter->Device, adapter->Port, adapter->Info.port_count);
        return false;
    }

    // This client only implements NET_ADAPTER_PROTOCOL_VERSION.
    if (adapter->Info.min_version > NET_ADAPTER_PROTOCOL_VERSION ||
        adapter->Info.max_version < NET_ADAPTER_PROTOCOL_VERSION) {
        ERROR("NET-ADAPTER: device %u port %u: the driver speaks protocol versions %u to %u, netd speaks %u",
              adapter->Device, adapter->Port, adapter->Info.min_version, adapter->Info.max_version,
              NET_ADAPTER_PROTOCOL_VERSION);
        return false;
    }

    // Minimum MTU must be positive and no larger than the maximum MTU.
    if (!adapter->Info.min_mtu || adapter->Info.min_mtu > adapter->Info.max_mtu) {
        ERROR("NET-ADAPTER: device %u port %u: the driver reports an MTU range of %u to %u",
              adapter->Device, adapter->Port, adapter->Info.min_mtu, adapter->Info.max_mtu);
        return false;
    }

    // Batch and window limits must be nonzero, and batch size must fit inside
    // our fixed-size NetAdapterRequest_t packet array.
    if (!adapter->Info.max_batch_size || !adapter->Info.max_pending_batches ||
        adapter->Info.max_batch_size > NET_ADAPTER_BATCH_MAX) {
        ERROR("NET-ADAPTER: device %u port %u: the driver reports %u packets per batch and %u pending batches, "
              "netd needs 1 to %u packets and at least one batch",
              adapter->Device, adapter->Port, adapter->Info.max_batch_size, adapter->Info.max_pending_batches,
              NET_ADAPTER_BATCH_MAX);
        return false;
    }

    return true;
}

/** 
 * @brief Validate driver capabilities from GET_INFO and pick the session's MTU,
 * batch window, and batch size before opening the session.
 */
static oserr_t
__UpdateAdapterInfo(
    _In_ NetAdapterSession_t*     adapter,
    _In_ const NetAdapterReply_t* reply)
{
    adapter->Info = reply->Info;
    
    // Treat capability values from the driver as untrusted input.
    if (!__VerifyNetAdapterInfo(adapter)) {
        return OS_EPROTOCOL;
    }
    
    // An MTU of zero selects the automatic default (driver's current MTU capped
    // at NET_ADAPTER_MTU_DEFAULT). Explicit MTU values stay unchanged.
    if (adapter->Config.Mtu) {
        adapter->Mtu = adapter->Config.Mtu;
    } else {
        adapter->Mtu = MIN(adapter->Info.current_mtu, NET_ADAPTER_MTU_DEFAULT);
        
        // Raise the automatic default up to the driver's minimum if needed.
        if (adapter->Mtu < adapter->Info.min_mtu) {
            adapter->Mtu = adapter->Info.min_mtu;
        }
    }
    
    // Make sure the chosen MTU fits device limits and leaves room for the
    // 14-byte Ethernet header without overflowing uint32_t.
    if (adapter->Mtu < adapter->Info.min_mtu || adapter->Mtu > adapter->Info.max_mtu ||
        adapter->Mtu > UINT32_MAX - NET_ADAPTER_ETHERNET_HEADER_SIZE) {
        ERROR("NET-ADAPTER: device %u port %u: an MTU of %u is outside the range %u to %u of the driver",
              adapter->Device, adapter->Port, adapter->Mtu, adapter->Info.min_mtu, adapter->Info.max_mtu);
        return OS_ENOTSUPPORTED;
    }
    
    adapter->Window.Size = MIN(adapter->Config.BatchWindow, adapter->Info.max_pending_batches);
    adapter->Window.BatchSize = MIN(adapter->Info.max_batch_size, NET_ADAPTER_BATCH_MAX);
    NetAdapterSetState(adapter, NET_ADAPTER_OPEN);
    return OS_EOK;
}

void
NetAdapterReclaimClosedBuffers(
    _In_ NetAdapterSession_t* adapter)
{
    // Buffers stay alive until the driver confirms the close or has ended.
    if (adapter->State != NET_ADAPTER_CLOSED) {
        return;
    }

    // Keep pools and copy buffers allocated while consumers hold RX packets.
    if (adapter->Rx.Copy.Retained || adapter->Rx.PoolRetained) {
        return;
    }
    
    // Callers may still hold TX packets being built after close. NetBuffersDestroy
    // returns OS_EBUSY until the last one is cancelled, which calls here again.
    if (NetBuffersDestroy(&adapter->Buffers) == OS_EOK) {
        free(adapter->Queues[NET_ADAPTER_TX].Leases);
        free(adapter->Queues[NET_ADAPTER_RX].Leases);
        adapter->Queues[NET_ADAPTER_TX].Leases = NULL;
        adapter->Queues[NET_ADAPTER_RX].Leases = NULL;
        
        free(adapter->Rx.Copy.Entries);
        free(adapter->Rx.Copy.Bytes);
        adapter->Rx.Copy.Entries = NULL;
        adapter->Rx.Copy.Bytes = NULL;
    }
}

// Cancels and releases every lease the worker still manages, in both pools.
// It stops at the first lease that cannot be released and returns its error.
static oserr_t
__CancelWorkerLeases(
    _In_ NetAdapterSession_t* adapter)
{
    oserr_t oserr;

    for (int poolIndex = 0; poolIndex < 2; ++poolIndex) {
        if (!adapter->Queues[poolIndex].Leases) {
            continue;
        }
        for (uint32_t n = 0; n < adapter->Queues[poolIndex].Slots; ++n) {
            struct AdapterLease* entry = &adapter->Queues[poolIndex].Leases[n];
            if (!__AdapterLeaseIsManagedByWorker(entry)) {
                continue;
            }

            oserr = NetAdapterReleaseLease(adapter, entry, OS_ECANCELLED, false);
            if (oserr != OS_EOK) {
                ERROR("NET-ADAPTER: device %u port %u: releasing slot %u of the %s pool at close failed: %u",
                      adapter->Device, adapter->Port, n, poolIndex == NET_ADAPTER_TX ? "TX" : "RX", oserr);
                return oserr;
            }
        }
    }
    return OS_EOK;
}

/** 
 * @brief Finish closing once nothing can access the shared memory any more:
 * after a successful CLOSE reply, or after the driver has ended. Any worker
 * leases still queued or prepared are cancelled and released. Packets held by
 * callers (kept RX packets or TX packets being built) stay valid until returned.
 */
static oserr_t
__HandleClose(
    _In_ NetAdapterSession_t* adapter)
{
    oserr_t oserr;

    if (adapter->Buffers) {
        oserr = NetBuffersClosed(adapter->Buffers, &adapter->Session);
        if (oserr != OS_EOK) {
            ERROR("NET-ADAPTER: device %u port %u: marking the pools closed failed: %u",
                  adapter->Device, adapter->Port, oserr);
            return oserr;
        }

        oserr = __CancelWorkerLeases(adapter);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    memset(adapter->Window.Batches, 0, sizeof(adapter->Window.Batches));

    adapter->Drain.State = ADAPTER_DRAIN_IDLE;
    adapter->Drain.Needed = false;
    NetAdapterSetState(adapter, NET_ADAPTER_CLOSED);
    NetAdapterReclaimClosedBuffers(adapter);
    return OS_EOK;
}

oserr_t
NetAdapterDriverEnded(
    _In_ NetAdapterSession_t* adapter)
{
    oserr_t oserr;

    if (adapter == NULL) {
        return OS_EINVALPARAMS;
    }

    // Both states are only reached without a driver that uses the pools.
    if (adapter->State == NET_ADAPTER_CLOSED || adapter->State == NET_ADAPTER_FAILED) {
        return OS_EOK;
    }

    // No reply can arrive any more, also not for an OPEN or CLOSE that was
    // never settled. Without a pending request a late reply is ignored.
    adapter->Control.Pending = false;
    adapter->Intent.CloseRequested = true;

    // The steps are logged by __HandleClose when they fail. The pools then stay
    // allocated, as the records that say who uses them cannot be trusted.
    oserr = __HandleClose(adapter);
    if (oserr != OS_EOK) {
        NetAdapterQuarantine(adapter, oserr);
        return oserr;
    }
    return OS_EOK;
}

// Allocate the shared packet pools, worker lease arrays, and backup RX copy buffers.
static oserr_t
__CreateBuffers(
    _In_ NetAdapterSession_t* adapter,
    _In_ uint64_t             metadata)
{
    oserr_t           oserr;
    NetBufferConfig_t config = {
        adapter->Queues[NET_ADAPTER_TX].Slots,
        adapter->Queues[NET_ADAPTER_RX].Slots,
        adapter->Mtu + NET_ADAPTER_ETHERNET_HEADER_SIZE,
        adapter->Config.MemoryBudget - metadata,
        adapter->Features
    };

    oserr = NetBuffersCreate(
        &adapter->Session,
        &adapter->Info,
        &config,
        &adapter->Buffers
    );
    if (oserr != OS_EOK) {
        ERROR("NET-ADAPTER: device %u port %u: creating pools of %u TX and %u RX slots failed: %u",
              adapter->Device, adapter->Port, config.TxSlots, config.RxSlots, oserr);
        return oserr;
    }
    
    for (int i = 0; i < 2; ++i) {
        adapter->Queues[i].Leases = calloc(adapter->Queues[i].Slots, sizeof(struct AdapterLease));
        if (!adapter->Queues[i].Leases) {
            ERROR("NET-ADAPTER: device %u port %u: failed to allocate %u lease records",
                  adapter->Device, adapter->Port, adapter->Queues[i].Slots);
            return OS_EOOM;
        }
    }
    
    if (adapter->Rx.Copy.Count) {
        adapter->Rx.Copy.Entries = calloc(adapter->Rx.Copy.Count, sizeof(*adapter->Rx.Copy.Entries));
        adapter->Rx.Copy.Bytes = calloc(
            adapter->Rx.Copy.Count,
            adapter->Mtu + NET_ADAPTER_ETHERNET_HEADER_SIZE
        );
        if (!adapter->Rx.Copy.Entries || !adapter->Rx.Copy.Bytes) {
            ERROR("NET-ADAPTER: device %u port %u: failed to allocate %u RX copy buffers",
                  adapter->Device, adapter->Port, adapter->Rx.Copy.Count);
            return OS_EOOM;
        }
    }
    return OS_EOK;
}

oserr_t
NetAdapterSetupBuffers(
    _In_ NetAdapterSession_t* adapter)
{
    struct AdapterQueue* tx = &adapter->Queues[NET_ADAPTER_TX];
    struct AdapterQueue* rx = &adapter->Queues[NET_ADAPTER_RX];
    uint64_t             metadata;
    uint32_t             reserve;
    uint64_t             copyUnit;

    // Cap slot counts to what the driver supports, and leave at least one slot
    // in max_unacked_completions for TX so receive traffic never locks out send.
    tx->Slots = MIN(adapter->Config.TxSlots, adapter->Info.max_slots_per_pool);
    rx->Slots = MIN(adapter->Config.RxSlots, adapter->Info.max_slots_per_pool);
    adapter->Rx.Target = MIN(rx->Slots, adapter->Info.max_outstanding_rx);
    if (!adapter->Info.max_unacked_completions) {
        ERROR("NET-ADAPTER: device %u port %u: the driver allows no unacknowledged completions",
              adapter->Device, adapter->Port);
        return OS_EPROTOCOL;
    }
    
    adapter->Rx.Target = MIN(adapter->Rx.Target, adapter->Info.max_unacked_completions - 1);
    if (!adapter->Rx.Target || adapter->Rx.Target < adapter->Info.min_rx_slots) {
        ERROR("NET-ADAPTER: device %u port %u: netd can post %u RX slots, the driver needs at least %u",
              adapter->Device, adapter->Port, adapter->Rx.Target, adapter->Info.min_rx_slots);
        return OS_ENOTSUPPORTED;
    }
    
    // Subtract adapter struct, lease tables, and backup RX copy buffers from
    // MemoryBudget first so the remaining budget goes to the shared pools.
    metadata = sizeof(*adapter) + 
        ((uint64_t)tx->Slots + rx->Slots) *
        sizeof(struct AdapterLease);
    
    // Always reserve RX slots for the driver so consumers holding kept packets
    // cannot starve the receive ring: a quarter of the pool, and at least the
    // driver's minimum and one slot.
    reserve = MAX(rx->Slots / 4, MAX(adapter->Info.min_rx_slots, 1U));
    adapter->Rx.RetentionLimit = rx->Slots > reserve ? MIN(adapter->Config.RxRetainedSlots, rx->Slots - reserve) : 0;
    adapter->Rx.Copy.Count = MIN(adapter->Config.RxCopySlots, rx->Slots);
   
    copyUnit = sizeof(struct AdapterRxCopy) + (uint64_t)adapter->Mtu + NET_ADAPTER_ETHERNET_HEADER_SIZE;
    if (adapter->Rx.Copy.Count && copyUnit > (UINT64_MAX - metadata) / adapter->Rx.Copy.Count) {
        ERROR("NET-ADAPTER: device %u port %u: the size of %u RX copy buffers cannot be counted",
              adapter->Device, adapter->Port, adapter->Rx.Copy.Count);
        return OS_EOVERFLOW;
    }
    
    metadata += copyUnit * adapter->Rx.Copy.Count;
    if (metadata >= adapter->Config.MemoryBudget || metadata > SIZE_MAX) {
        ERROR("NET-ADAPTER: device %u port %u: the records of the session need %llu bytes, the memory budget is %llu",
              adapter->Device, adapter->Port, (unsigned long long)metadata,
              (unsigned long long)adapter->Config.MemoryBudget);
        return OS_EOVERFLOW;
    }
    return __CreateBuffers(adapter, metadata);
}

oserr_t
NetAdapterHandleRequest(
    _In_ NetAdapterSession_t*     adapter,
    _In_ uuid_t                   driver,
    _In_ uint64_t                 serial,
    _In_ const NetAdapterReply_t* reply,
    _In_ uint64_t                 now)
{
    oserr_t status;
    uint8_t op;

    if (!adapter || !reply) {
        return OS_EINVALPARAMS;
    }
    
    // Accept only the reply matching the active driver and pending request serial.
    // Late or misrouted replies from earlier requests must be ignored.
    if (driver != adapter->Driver || !adapter->Control.Pending || serial != adapter->Control.Request.Serial) {
        return OS_ENOENT;
    }
    
    // Reject out-of-range status codes. For OPEN, quarantine the adapter, since
    // the driver might have created a session.
    op = adapter->Control.Request.Operation;
    if (!OSERR_VALID(reply->Status)) {
        ERROR("NET-ADAPTER: device %u port %u: the reply to request %u has status %u, which is not a status code",
              adapter->Device, adapter->Port, (uint32_t)op, (uint32_t)reply->Status);
        if (op == SERVICE_CTT_NETADAPTER_OPEN_ID) {
            NetAdapterQuarantine(adapter, OS_EPROTOCOL);
            return OS_EPROTOCOL;
        }
        NetAdapterMarkFailed(adapter, OS_EPROTOCOL);
        return OS_EPROTOCOL;
    }
    
    // A failed CLOSE cannot prove the driver stopped touching shared buffers.
    // Quarantine the adapter instead of freeing memory.
    if (reply->Status != OS_EOK) {
        ERROR("NET-ADAPTER: device %u port %u: the driver refused request %u with %u",
              adapter->Device, adapter->Port, (uint32_t)op, reply->Status);
        if (op == SERVICE_CTT_NETADAPTER_CLOSE_ID) {
            NetAdapterQuarantine(adapter, reply->Status);
            return reply->Status;
        }
        NetAdapterMarkFailed(adapter, reply->Status);
        return reply->Status;
    }
    adapter->Control.Pending = false;
    
    status = OS_EOK;
    switch (op) {
        case SERVICE_CTT_NETADAPTER_GET_INFO_ID:
            status = __UpdateAdapterInfo(adapter, reply);
            break;
        case SERVICE_CTT_NETADAPTER_OPEN_ID:
            // Require a full session identity so future messages can be matched
            // and the session can be closed later. Quarantine if missing.
            if (!reply->Session.id || !reply->Session.generation) {
                ERROR("NET-ADAPTER: device %u port %u: OPEN succeeded without a session id and generation",
                      adapter->Device, adapter->Port);
                adapter->Control.Pending = true;
                NetAdapterQuarantine(adapter, OS_EPROTOCOL);
                return OS_EPROTOCOL;
            }
            adapter->Session = reply->Session;
            // A successful OPEN enables exactly the features it asked for.
            if (reply->Value != adapter->Control.Request.Value) {
                ERROR("NET-ADAPTER: device %u port %u: OPEN enabled features 0x%llx, netd asked for 0x%llx",
                      adapter->Device, adapter->Port, (unsigned long long)reply->Value,
                      (unsigned long long)adapter->Control.Request.Value);
                status = OS_EPROTOCOL;
                break;
            }
            adapter->Features = reply->Value;

            // Check the initial link report before allocating shared buffers.
            // Both steps log why they fail.
            status = __UpdateLink(adapter, &reply->Link);
            if (status != OS_EOK) {
                break;
            }
            status = NetAdapterSetupBuffers(adapter);
            if (status != OS_EOK) {
                break;
            }

            // The registry can only match events to the session once it has
            // stored the identity of this reply. A link change that the driver
            // sent before that was dropped, so ask for the link once. The
            // request goes out when the session is RUNNING.
            adapter->Intent.LinkNeeded = true;
            NetAdapterSetState(adapter, NET_ADAPTER_REGISTER_TX);
            break;
        case SERVICE_CTT_NETADAPTER_REGISTER_POOL_ID:
            status = NetBuffersRegistered(adapter->Buffers,
                                          &adapter->Session,
                                          adapter->Control.Request.Pool.direction,
                                          reply->PoolId);
            if (status != OS_EOK) {
                ERROR("NET-ADAPTER: device %u port %u: pool id %u of the driver was not accepted: %u",
                      adapter->Device, adapter->Port, reply->PoolId, status);
                break;
            }
            // Register RX right after TX, then configure once both pools are set.
            NetAdapterSetState(adapter,
                               adapter->Control.Request.Pool.direction == CTT_NETADAPTER_DIRECTION_TX
                                       ? NET_ADAPTER_REGISTER_RX
                                       : NET_ADAPTER_CONFIGURE);
            break;
        case SERVICE_CTT_NETADAPTER_CONFIGURE_ID:
            NetAdapterSetState(adapter, NET_ADAPTER_PREPARE);
            break;
        case SERVICE_CTT_NETADAPTER_PREPARE_RUN_ID:
            NetAdapterSetState(adapter, NET_ADAPTER_PRIME);
            break;
        case SERVICE_CTT_NETADAPTER_START_RUN_ID:
            NetAdapterSetState(adapter, NET_ADAPTER_RUNNING);
            __NetAdapterRestartPolls(adapter, now);
            break;
        case SERVICE_CTT_NETADAPTER_STOP_RUN_ID: {
            NetBufferStats_t stats;
            NetBuffersGetStats(adapter->Buffers, &stats);
            // reply->Value is the last completion sequence the driver will emit for
            // this run. It must be at least what we already saw or processed.
            if (reply->Value < stats.ProcessedCompletion || reply->Value < adapter->Window.Highest) {
                ERROR("NET-ADAPTER: device %u port %u: STOP_RUN ends at completion %llu, "
                      "but completion %llu was already reported",
                      adapter->Device, adapter->Port, (unsigned long long)reply->Value,
                      (unsigned long long)MAX(stats.ProcessedCompletion, adapter->Window.Highest));
                status = OS_EPROTOCOL;
                break;
            }
            adapter->Intent.StopBarrier = reply->Value;
            adapter->Intent.Stop = ADAPTER_STOP_REPLIED;
            adapter->Drain.Needed = stats.ProcessedCompletion < adapter->Intent.StopBarrier;
            break;
        }
        case SERVICE_CTT_NETADAPTER_GET_LINK_ID:
            status = __UpdateLink(adapter, &reply->Link);
            adapter->Intent.LinkNeeded = false;
            break;
        case SERVICE_CTT_NETADAPTER_GET_COUNTERS_ID:
            adapter->Counters = reply->Counters;
            adapter->Intent.CountersNeeded = false;
            break;
        case SERVICE_CTT_NETADAPTER_CLOSE_ID:
            status = __HandleClose(adapter);
            break;
        default:
            ERROR("NET-ADAPTER: device %u port %u: a reply arrived for request %u, which has no reply",
                  adapter->Device, adapter->Port, (uint32_t)op);
            status = OS_EPROTOCOL;
            break;
    }
    
    // Any setup error or bad reply triggers normal failure teardown.
    if (status != OS_EOK) {
        NetAdapterMarkFailed(adapter, status);
    }
    return status;
}
