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
 * Driver event checking and handling.
 * 
 * Checks admission, completion, drain, and ACK events from the driver and
 * updates the session state. Has no IPC dependencies because client.c copies
 * generated callback data into a NetAdapterEvent_t first.
 */

#include <os/syslog.h>
#include "session-private.h"

static bool
__PacketIdsEqual(
        const struct ctt_netadapter_packet_id* left,
        const struct ctt_netadapter_packet_id* right)
{
    return left->queue_id == right->queue_id && 
           left->slot_id == right->slot_id &&
           left->submission_sequence == right->submission_sequence;
}

// Logs the rule that an event of the driver broke. Every such event fails the
// session, so each rule is logged once at most. The line carries what
// identifies the event: its operation, its id and its record count.
// Returns OS_EPROTOCOL, so a check can reject and return in one statement.
static oserr_t
__RejectEvent(
    _In_ const NetAdapterSession_t* adapter,
    _In_ const NetAdapterEvent_t*   event,
    _In_ const char*                rule)
{
    ERROR("NET-ADAPTER: device %u port %u: event %u (id %llu, %u records) was rejected: %s",
          adapter->Device, adapter->Port, (uint32_t)event->Operation, (unsigned long long)event->Id,
          event->Count, rule);
    return OS_EPROTOCOL;
}

// Logs that a step of applying an event failed, with the status of the step.
// Returns that status.
static oserr_t
__ReportEventError(
    _In_ const NetAdapterSession_t* adapter,
    _In_ const NetAdapterEvent_t*   event,
    _In_ const char*                step,
    _In_ oserr_t                    status)
{
    ERROR("NET-ADAPTER: device %u port %u: event %u (id %llu, %u records) failed while %s: %u",
          adapter->Device, adapter->Port, (uint32_t)event->Operation, (unsigned long long)event->Id,
          event->Count, step, status);
    return status;
}

/**
 * @brief Check that the driver's progress report agrees with itself and with
 * what netd has sent so far.
 * @param adapter Adapter to check against.
 * @param progress Progress snapshot attached to an incoming event.
 * @return true if the progress numbers are consistent, false otherwise.
 */
static bool
__IsSessionProgressValid(
        NetAdapterSession_t*                  adapter,
        const struct ctt_netadapter_progress* progress)
{
    // Every event carries a snapshot of the driver's session progress. Because
    // events can arrive out of order, a report may look older than one we saw
    // earlier. Here we only check self-consistency against what netd has sent,
    // while __HandleSessionProgress makes sure local progress only moves forward.
    //
    // Rules checked:
    // - Retired work cannot exceed consumed batches or highest completions.
    // - Consumed batches must be strictly below NextBatch (never sent yet).
    // - Retired batches and completions cannot go past the latest ACK we sent,
    //   since only our ACK lets the driver drop saved copies of old work.
    return progress->retired_batch_id <= progress->consumed_batch_id &&
           progress->consumed_batch_id < adapter->Window.NextBatch &&
           progress->retired_completion_sequence <= progress->highest_completion_sequence &&
           progress->retired_batch_id <= adapter->Ack.Sent.through_batch_id &&
           progress->retired_completion_sequence <= adapter->Ack.Sent.through_completion_sequence;
}

/** 
 * @brief Merge a validated progress report into the adapter state.
 * Only ever moves local counters forward, never back. When the driver reports
 * that it retired acknowledged batches or completions, those window slots are
 * freed for reuse. Sending an ACK alone never frees space.
 *
 * @param adapter Adapter to update.
 * @param progress Validated progress snapshot.
 * @return OS_EOK on success, or an error if confirming completions failed.
 */
static oserr_t
__HandleSessionProgress(
    _In_ NetAdapterSession_t*                  adapter,
    _In_ const struct ctt_netadapter_progress* progress)
{
    NetBufferStats_t stats;
    NetBuffersGetStats(adapter->Buffers, &stats);
    
    // Reset the ACK retry timer only when the driver confirms newer work than
    // before. Old or repeated reports must not keep pushing the timeout back.
    if (progress->retired_batch_id > adapter->Window.Retired ||
        progress->retired_completion_sequence > stats.AcknowledgedCompletion) {
        adapter->Ack.Attempts = 0;
        adapter->Ack.Deadline = 0;
    }
    
    // Free saved batch copies up to retired_batch_id so those window slots can
    // hold new batches. Window.Retired only moves forward.
    if (progress->retired_batch_id > adapter->Window.Retired) {
        for (uint32_t i = 0; i < adapter->Window.Size; ++i) {
            if (adapter->Window.Batches[i].State != ADAPTER_BATCH_FREE &&
                adapter->Window.Batches[i].Request.Value <= progress->retired_batch_id) {
                adapter->Window.Batches[i].State = ADAPTER_BATCH_FREE;
            }
        }
        adapter->Window.Retired = progress->retired_batch_id;
    }
    
    // Track the newest completion sequence produced by the driver.
    if (progress->highest_completion_sequence > adapter->Window.Highest) {
        adapter->Window.Highest = progress->highest_completion_sequence;
    }
    
    // Request a drain if the driver is ahead of what we have processed and no
    // drain is currently running.
    if (adapter->Drain.State == ADAPTER_DRAIN_IDLE && adapter->Window.Highest > stats.ProcessedCompletion) {
        adapter->Drain.Needed = true;
    }
    
    // Tell the buffer manager which completions the driver has confirmed retired.
    return NetBuffersConfirmAcknowledged(
        adapter->Buffers,
        &adapter->Session,
        progress->retired_completion_sequence
    );
}

/** 
 * @brief Apply a batch admission event telling netd which packets the driver
 * accepted or rejected.
 *
 * Every entry in the event is checked before modifying any leases. Late
 * duplicate admissions (for example after resending a batch) must match the
 * results saved the first time and never fire completion callbacks again.
 *
 * @param adapter Adapter to update.
 * @param event Admission event from the driver.
 * @param now Current monotonic time in milliseconds.
 * @return OS_EOK on success, OS_ENOENT if stale, or an error code on protocol failure.
 */
static oserr_t
__HandleAdmission(
    _In_ NetAdapterSession_t*     adapter,
    _In_ const NetAdapterEvent_t* event,
    _In_ uint64_t                 now)
{
    struct AdapterBatch* batch;
    struct AdapterBatch* next;
    uint32_t             accepted = 0;
    enum ctt_netadapter_direction direction;

    // Ignore admissions of batches already retired.
    if (event->Id <= adapter->Window.Retired) {
        return OS_ENOENT;
    }
    
    batch = NetAdapterFindBatch(adapter, event->Id);
    if (!batch) {
        return __RejectEvent(adapter, event, "the batch is not one that netd waits for");
    }
    direction = batch->Request.Operation == SERVICE_CTT_NETADAPTER_POST_RX_BATCH_ID ? CTT_NETADAPTER_DIRECTION_RX
                                                                                    : CTT_NETADAPTER_DIRECTION_TX;

    // Failed admission replies carry no per-packet statuses. Ignore them and
    // let the normal retry timer handle resending the batch up to RetryLimit.
    if (event->Status != OS_EOK) {
        if (event->Count) {
            return __RejectEvent(adapter, event, "a failed admission carries records");
        }
        WARNING("NET-ADAPTER: device %u port %u: the driver did not admit batch %llu: %u, it is sent again",
                adapter->Device, adapter->Port, (unsigned long long)event->Id, event->Status);
        return OS_EOK;
    }
    
    // A successful reply must cover every packet in the batch and show that the
    // driver has consumed at least this batch ID.
    if (event->Count != batch->Request.Count) {
        return __RejectEvent(adapter, event, "the admission does not cover every packet of the batch");
    }
    if (event->Progress.consumed_batch_id < event->Id) {
        return __RejectEvent(adapter, event, "the driver admits a batch it has not consumed");
    }
    
    // Check every admission record before modifying any leases or callbacks.
    for (uint32_t i = 0; i < event->Count; ++i) {
        if (!__PacketIdsEqual(&event->Admissions[i].id, &batch->Request.Packets[i].id)) {
            return __RejectEvent(adapter, event, "an admission names another packet than the batch has in that place");
        }

        if (!OSERR_VALID(event->Admissions[i].status)) {
            return __RejectEvent(adapter, event, "an admission has a status that is not a status code");
        }
        if (batch->State == ADAPTER_BATCH_ADMITTED && batch->Results[i] != event->Admissions[i].status) {
            return __RejectEvent(adapter, event, "a repeated admission changes the result of a packet");
        }
        
        if (batch->State != ADAPTER_BATCH_ADMITTED) {
            oserr_t oserr = NetBuffersValidateAdmission(
                adapter->Buffers,
                &adapter->Session,
                direction,
                &event->Admissions[i]
            );
            if (oserr != OS_EOK) {
                return __ReportEventError(adapter, event, "checking an admission against its pool slot", oserr);
            }
        }
    }
    // Duplicate admission for an already-admitted batch: nothing more to apply.
    if (batch->State == ADAPTER_BATCH_ADMITTED) {
        return OS_EOK;
    }
    
    // Apply each packet's admission result. Rejected packets release right away.
    // Accepted packets stay with the driver, unless their completion beat the
    // admission reply (ready == true), in which case we release them now.
    for (uint32_t i = 0; i < event->Count; ++i) {
        NetBufferLease_t lease;
        bool             ready;
        oserr_t          status;
        
        status = NetBuffersAdmission(
            adapter->Buffers,
            &adapter->Session,
            direction,
            &event->Admissions[i],
            &lease,
            &ready
        );
        if (status != OS_EOK) {
            return __ReportEventError(adapter, event, "applying an admission to its pool slot", status);
        }
        
        batch->Results[i] = event->Admissions[i].status;
        if (batch->Results[i] != OS_EOK) {
            struct AdapterLease* entry = NetAdapterFindLease(adapter, &lease);
            if (entry == NULL) {
                return __RejectEvent(adapter, event, "a refused packet has no lease");
            }
            
            status = NetAdapterReleaseLease(
                adapter,
                entry,
                batch->Results[i],
                false
            );
            if (status != OS_EOK) {
                return __ReportEventError(adapter, event, "releasing a refused packet", status);
            }
            continue;
        }

        accepted++;
        if (!ready) {
            continue;
        }
        status = NetAdapterReleaseCompletedLease(adapter, &lease);
        if (status != OS_EOK) {
            return __ReportEventError(adapter, event, "releasing a packet that completed before its admission", status);
        }
    }
    batch->State = ADAPTER_BATCH_ADMITTED;
    
    // Advance Window.Admitted across contiguous admitted batches so the next ACK
    // can let the driver drop them. Stop at the first batch still waiting.
    while ((next = NetAdapterFindBatch(adapter, adapter->Window.Admitted + 1)) &&
           next->State == ADAPTER_BATCH_ADMITTED) {
        adapter->Window.Admitted++;
    }
    
    // On RX, fail the adapter if RetryLimit batches in a row have zero accepted
    // buffers. Wait RetryMilliseconds before refilling after a partial reject.
    if (batch->Request.Operation == SERVICE_CTT_NETADAPTER_POST_RX_BATCH_ID) {
        if (accepted) {
            adapter->Rx.Failures = 0;
        } else if (++adapter->Rx.Failures >= adapter->Config.RetryLimit) {
            ERROR("NET-ADAPTER: device %u port %u: the driver refused every RX buffer of %u batches in a row",
                  adapter->Device, adapter->Port, adapter->Rx.Failures);
            return OS_EBUFFER;
        }
        
        if (accepted == event->Count) {
            adapter->Rx.RetryAt = now;
        } else {
            adapter->Rx.RetryAt = __NetAdapterDeadline(
                now,
                adapter->Config.RetryMilliseconds
            );
        }
    }
    return OS_EOK;
}

// Checks one completion record of a chunk against the chunk, the drain it
// belongs to and its pool slot. Nothing is changed.
// Returns OS_EOK, OS_EPROTOCOL for a record that breaks a rule, OS_EBUSY if
// earlier completions are missing, or the error of the buffer manager.
// OS_EBUSY is not logged, because a drain recovers from it.
static oserr_t
__ValidateCompletion(
    _In_ NetAdapterSession_t*     adapter,
    _In_ const NetAdapterEvent_t* event,
    _In_ uint32_t                 index)
{
    const struct ctt_netadapter_completion* completion = &event->Completions[index];
    bool                                    repeated = false;
    oserr_t                                 oserr;

    // Sequence 0 is unused, and records cannot exceed the driver's newest.
    if (!completion->completion_sequence ||
        completion->completion_sequence > event->Progress.highest_completion_sequence) {
        return __RejectEvent(adapter, event, "a completion has a sequence the driver has not reached");
    }

    // Records inside a single chunk must have consecutive sequence numbers.
    if (index && (event->Completions[index - 1].completion_sequence == UINT64_MAX ||
                  completion->completion_sequence !=
                          event->Completions[index - 1].completion_sequence + 1)) {
        return __RejectEvent(adapter, event, "the completions of a chunk do not follow each other");
    }

    // Drain chunks must stay inside the range requested for this drain.
    if (event->Id &&
        (completion->completion_sequence <= adapter->Drain.After ||
         completion->completion_sequence - adapter->Drain.After > adapter->Window.BatchSize ||
         (adapter->Drain.State == ADAPTER_DRAIN_ENDED &&
          completion->completion_sequence > adapter->Drain.Through))) {
        return __RejectEvent(adapter, event, "a completion is outside the range of its drain");
    }

    // Two completion records for the same packet within one chunk are refused. A
    // packet ID only names a packet together with its direction.
    // The pool slot is checked first, because its answer comes before this one.
    for (uint32_t j = 0; j < index; ++j) {
        if (completion->direction == event->Completions[j].direction &&
            __PacketIdsEqual(&completion->id, &event->Completions[j].id)) {
            repeated = true;
        }
    }

    // OS_EEXISTS means an exact duplicate of an already-stored completion.
    oserr = NetBuffersValidateCompletion(
        adapter->Buffers,
        &adapter->Session,
        completion
    );
    if (oserr == OS_EBUSY) {
        return oserr;
    }
    if (oserr != OS_EOK && oserr != OS_EEXISTS) {
        return __ReportEventError(adapter, event, "checking a completion against its pool slot", oserr);
    }

    if (repeated) {
        return __RejectEvent(adapter, event, "two completions of a chunk name the same packet");
    }
    return OS_EOK;
}

/** 
 * @brief Validate and apply a chunk of completion records from the driver.
 * Every record in the chunk is validated before any packet is delivered or
 * freed. Duplicate packet IDs inside one chunk are rejected.
 *
 * @param adapter Adapter receiving the completions.
 * @param event Completion event.
 * @return OS_EOK on success, OS_ENOENT for stale drain chunks, OS_EBUSY if
 *         earlier completions are missing, or OS_EPROTOCOL on invalid records.
 */
static oserr_t
__HandleCompletions(
    _In_ NetAdapterSession_t*     adapter,
    _In_ const NetAdapterEvent_t* event)
{
    uint64_t lastSequence;
    oserr_t  oserr;
    
    // Reject empty completion events. A nonzero ID ties the chunk to an active
    // drain request, so late chunks from timed-out drains are ignored.
    if (!event->Count) {
        return __RejectEvent(adapter, event, "a completion event carries no records");
    }
    if (event->Id && (adapter->Drain.State == ADAPTER_DRAIN_IDLE || event->Id != adapter->Drain.Id)) {
        return OS_ENOENT;
    }
    
    // Validate the entire chunk before releasing any buffers or firing callbacks.
    for (uint32_t i = 0; i < event->Count; ++i) {
        oserr = __ValidateCompletion(adapter, event, i);
        if (oserr != OS_EOK) {
            goto stopped;
        }
    }

    // All records passed validation. Apply them and deliver completed packets.
    for (uint32_t i = 0; i < event->Count; ++i) {
        oserr = NetAdapterCompletePacket(adapter, &event->Completions[i]);
        if (oserr == OS_EBUSY) {
            goto stopped;
        }
        if (oserr != OS_EOK) {
            oserr = __ReportEventError(adapter, event, "delivering a completed packet", oserr);
            goto stopped;
        }
    }
    
    // Track the highest sequence received in this drain. The scheduler waits
    // until all sequences up to Drain.Through are processed before finishing.
    lastSequence = event->Completions[event->Count - 1].completion_sequence;
    if (event->Id && lastSequence > adapter->Drain.SeenThrough) {
        adapter->Drain.SeenThrough = lastSequence;
    }
    return OS_EOK;

stopped:
    // OS_EBUSY means a gap exceeded the completion window. Trigger a drain to
    // fetch the missing completions instead of failing the adapter.
    if (oserr == OS_EBUSY) {
        adapter->Drain.Needed = true;
    }
    return oserr;
}

/** 
 * @brief Process the end marker for a drain request.
 * The marker reports the sequence range (After + 1 .. Through) and the driver's
 * newest sequence at the time (Highest). Chunks may still arrive after this
 * marker, so the scheduler finishes the drain only once local processing catches
 * up to Through.
 *
 * The marker also carries the link and the fault status that the driver has. Both
 * are taken like the events about them, so a drain repairs an event that was lost.
 *
 * @param adapter Adapter handling the drain.
 * @param event Drain-end event from the driver.
 * @return OS_EOK if valid, OS_ENOENT if from an older drain, or OS_EPROTOCOL.
 */
static oserr_t
__HandleDrainEnd(
    _In_ NetAdapterSession_t*     adapter,
    _In_ const NetAdapterEvent_t* event)
{
    oserr_t oserr;

    if (adapter->Drain.State == ADAPTER_DRAIN_IDLE || event->Id != adapter->Drain.Id) {
        return OS_ENOENT;
    }
    
    if (event->After != adapter->Drain.After) {
        return __RejectEvent(adapter, event, "the drain end starts after another completion than the drain asked for");
    }
    
    if (event->After > UINT64_MAX - event->Count) {
        return __RejectEvent(adapter, event, "the range of the drain end cannot be counted");
    }
    
    if (event->Through != event->After + event->Count) {
        return __RejectEvent(adapter, event, "the drain end does not cover the records it counts");
    }
    
    if (event->Highest > event->Progress.highest_completion_sequence) {
        return __RejectEvent(adapter, event, "the drain end is ahead of the progress report it carries");
    }

    if (!OSERR_VALID(event->Fault)) {
        return __RejectEvent(adapter, event, "the drain end has a fault that is not a status code");
    }

    // A failed drain carries the link and the fault too. An older link changes
    // nothing, and a fault is only taken once. NetAdapterUpdateLink logs the rule
    // that a link broke.
    oserr = NetAdapterUpdateLink(adapter, &event->Link);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (event->Fault != OS_EOK) {
        NetAdapterReportFault(
            adapter,
            &(struct ctt_netadapter_fault) { .status = event->Fault },
            " (from a drain end)"
        );
    }

    // Failed drains stay active and retry with a new drain ID once their
    // deadline expires.
    if (event->Status != OS_EOK) {
        if (event->Count) {
            return __RejectEvent(adapter, event, "a failed drain end counts records");
        }
        WARNING("NET-ADAPTER: device %u port %u: the driver failed drain %llu: %u, it is tried again",
                adapter->Device, adapter->Port, (unsigned long long)event->Id, event->Status);
        return OS_EOK;
    }

    if (event->Through > event->Highest || event->Through < adapter->Drain.SeenThrough) {
        return __RejectEvent(adapter, event, "the drain end stops before a completion that was already seen, "
                                             "or after the newest of the driver");
    }
    // Zero records is only valid when the driver had nothing newer than After.
    if (!event->Count && event->Highest != event->After) {
        return __RejectEvent(adapter, event, "an empty drain end although the driver has newer completions");
    }
    // Repeated end markers must match the original Through and Highest.
    if (adapter->Drain.State == ADAPTER_DRAIN_ENDED && (event->Through != adapter->Drain.Through ||
                                                        event->Highest != adapter->Drain.Highest)) {
        return __RejectEvent(adapter, event, "a repeated drain end has other values");
    }

    adapter->Drain.Through = event->Through;
    adapter->Drain.Highest = event->Highest;
    adapter->Drain.State = ADAPTER_DRAIN_ENDED;
    return OS_EOK;
}

/** 
 * @brief Validate an ACK confirmation event from the driver.
 * Checks that the echoed ACK values stay within what netd sent, and on success
 * confirms the driver's retired progress covers the echoed range.
 *
 * @param adapter Adapter receiving the confirmation.
 * @param event ACK progress event.
 * @return OS_EOK or driver failure status, or OS_EPROTOCOL on invalid data.
 */
static oserr_t
__ValidateACK(
    _In_ NetAdapterSession_t*     adapter,
    _In_ const NetAdapterEvent_t* event)
{
    if (event->Count) {
        return __RejectEvent(adapter, event, "an ACK confirmation carries records");
    }
    
    if (event->Ack.through_batch_id > adapter->Ack.Sent.through_batch_id) {
        return __RejectEvent(adapter, event, "the driver confirms a batch that netd has not acknowledged");
    }
    if (event->Ack.through_completion_sequence > adapter->Ack.Sent.through_completion_sequence) {
        return __RejectEvent(adapter, event, "the driver confirms a completion that netd has not acknowledged");
    }

    // A failed confirmation fails the session with the status of the driver.
    if (event->Status != OS_EOK) {
        return __ReportEventError(adapter, event, "the driver applied an ACK", event->Status);
    }
    
    // On success, the driver's retired counts must reach the echoed ACK.
    if (event->Progress.retired_batch_id < event->Ack.through_batch_id) {
        return __RejectEvent(adapter, event, "the driver confirms an ACK for batches it has not retired");
    }
    if (event->Progress.retired_completion_sequence < event->Ack.through_completion_sequence) {
        return __RejectEvent(adapter, event, "the driver confirms an ACK for completions it has not retired");
    }
    return OS_EOK;
}

static oserr_t
__ValidateEvent(
        NetAdapterSession_t*     adapter,
        uuid_t                   driver,
        const NetAdapterEvent_t* event)
{
    oserr_t oserr;

    // Ignore stale or late events once closing starts or while quarantined.
    if (!NetAdapterMatchesSession(adapter, driver, &event->Session) || !adapter->Buffers ||
        adapter->Intent.CloseRequested || adapter->State == NET_ADAPTER_CLOSED ||
        adapter->State == NET_ADAPTER_QUARANTINED) {
        return OS_ENOENT;
    }
    
    // Invalid counts, status codes, or inconsistent progress fail the adapter.
    if (event->Count > adapter->Window.BatchSize) {
        oserr = __RejectEvent(adapter, event, "the event carries more records than a batch holds");
    } else if (event->Status < OS_EOK || event->Status >= __OS_ECOUNT) {
        oserr = __RejectEvent(adapter, event, "the event has a status that is not a status code");
    } else if (!__IsSessionProgressValid(adapter, &event->Progress)) {
        oserr = __RejectEvent(adapter, event, "the progress report of the event contradicts itself "
                                              "or what netd has sent");
    } else {
        return OS_EOK;
    }
    NetAdapterMarkFailed(adapter, oserr);
    return oserr;
}

oserr_t
NetAdapterEvent(
    _In_ NetAdapterSession_t*     adapter,
    _In_ uuid_t                   driver,
    _In_ const NetAdapterEvent_t* event,
    _In_ uint64_t                 now)
{
    oserr_t oserr;

    if (!adapter || !event) {
        return OS_EINVALPARAMS;
    }

    oserr = __ValidateEvent(adapter, driver, event);
    if (oserr != OS_EOK) {
        return oserr;
    }

    switch (event->Operation) {
        case SERVICE_CTT_NETADAPTER_EVENT_BATCH_ADMITTED_ID:
            oserr = __HandleAdmission(adapter, event, now);
            break;
        case SERVICE_CTT_NETADAPTER_EVENT_COMPLETIONS_ID:
            oserr = __HandleCompletions(adapter, event);
            // When completions are missing, __HandleCompletions sets Drain.Needed
            // and returns OS_EBUSY. Return OS_EOK without applying this event's
            // progress report, newer events will update progress later.
            if (oserr == OS_EBUSY) {
                return OS_EOK;
            }
            break;
        case SERVICE_CTT_NETADAPTER_EVENT_DRAIN_END_ID:
            oserr = __HandleDrainEnd(adapter, event);
            break;
        case SERVICE_CTT_NETADAPTER_EVENT_ACK_PROGRESS_ID:
            oserr = __ValidateACK(adapter, event);
            break;
        default:
            return OS_EINVALPARAMS;
    }

    // Stale or unrelated events change nothing and are not treated as errors.
    if (oserr == OS_ENOENT) {
        return oserr;
    }

    // The handlers logged the rule that a refused event broke.
    if (oserr != OS_EOK) {
        NetAdapterMarkFailed(adapter, oserr);
        return oserr;
    }

    oserr = __HandleSessionProgress(adapter, &event->Progress);
    if (oserr != OS_EOK) {
        oserr = __ReportEventError(adapter, event, "confirming the completions the driver retired", oserr);
        NetAdapterMarkFailed(adapter, oserr);
    }
    return oserr;
}
