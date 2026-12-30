/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Progress records of sessions (feature bit 4). A record is one page that
 * only the service writes. It tells a reader the newest accepted request ID
 * of a session and the request ID up to which every job of it has ended,
 * which is what wait_jobs answers. See graphics/progress_record.h for the
 * rules and ddk/graphics/progress_record_layout.h for the layout.
 *
 * Lifetime of a record: None -> Live at the session's first import, Live ->
 * Ending when the closing session has no job left, Ending -> None once every
 * reader token is revoked, CPU access has ended and the storage is gone.
 * Nothing here allocates or blocks.
 *
 * Waking readers (R8 of docs/display-render-wait-design.md): a reader such
 * as the display module waits on the Changes word with a futex. After a
 * counted change in which EndedThrough or State moved, the service wakes
 * every waiter on that word. A change of AcceptedThrough alone is counted and
 * wakes nobody, because no reader waits for a job to be accepted. The wake is
 * the one system call made here. It does not block, and it comes after the
 * values and Changes were stored.
 */
#include "private.h"
#include <ddk/graphics/progress_record.h>
#include <limits.h>
#include <os/futex.h>
#include <os/syslog.h>
#include <string.h>

/**
 * What one store of new values changed in a record.
 * Unchanged: Neither value moved.
 * AcceptedOnly: Only AcceptedThrough moved. No reader waits for that, so the
 *               change wakes nobody.
 * Ended: EndedThrough moved. AcceptedThrough may have moved as well.
 */
enum __ValuesChange {
    __ValuesUnchanged,
    __ValuesAcceptedOnly,
    __ValuesEnded
};

/**
 * Whether a counted change wakes the readers that wait on Changes.
 * Quiet: No reader waits for this change, or no reader can exist yet.
 * WakeReaders: EndedThrough or State moved.
 */
enum __ChangeWake {
    __ChangeQuiet,
    __ChangeWakeReaders
};

/** The index of a session table entry, for logs and for reader entries. */
static uint32_t
__SessionIndex(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session)
{
    return (uint32_t)(session - service->Sessions);
}

/** Store the state of a live record and keep it as the last stored state. */
static void
__StoreState(
    _InOut_ struct GraphicsSessionProgress* progress,
    _In_    enum GraphicsProgressState      state)
{
    atomic_store_explicit(&progress->Record->State, (uint32_t)state, memory_order_release);
    progress->RecordState = state;
}

/**
 * @brief Wake every reader that waits on the Changes word of a record.
 * The futex is shared (no FUTEX_FLAG_PRIVATE): the kernel finds it by the
 * physical address of the page, so the wake reaches a reader that waits on
 * its own read-only mapping of the record. The service cannot know whether a
 * reader waits, because readers cannot write the record, so it always wakes.
 * OS_ENOENT means that no waiter was queued, which is the normal case and is
 * not logged. Any other failure is logged once for each record. The record
 * keeps its new values either way, and a reader then sees them when its own
 * deadline ends its wait.
 */
static void
__WakeReaders(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsSessionProgress*   progress)
{
    OSFutexParameters_t parameters = { 0 };
    oserr_t             status;

    // For a wake, Expected0 is the most waiters to wake.
    parameters.Futex0 = (_Atomic(int)*)&progress->Record->Changes;
    parameters.Expected0 = INT_MAX;
    parameters.Flags = FUTEX_FLAG_WAKE;
    status = OSFutex(&parameters, NULL);
    if (status == OS_EOK || status == OS_ENOENT) {
        return;
    }
    if (progress->WakeLog == GraphicsProgressFaultNotLogged) {
        ERROR("graphics: waking the readers of the progress record of session %u (generation %llu) failed: %u. "
            "Later ones of this record are not logged",
            __SessionIndex(service, session),
            (unsigned long long)session->Generation,
            status);
        progress->WakeLog = GraphicsProgressFaultLogged;
    }
}

/**
 * @brief Count one change of the record, and wake its readers when the
 *        change is one they wait for. Called after the changed values were
 *        stored, so a reader that loads Changes with acquire order sees
 *        them, and a woken reader finds them.
 */
static void
__CountChange(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsSessionProgress*   progress,
    _In_    enum __ChangeWake                 wake)
{
    // Only the service writes the record, so a store of the kept count is
    // enough, and the page is not read back. The count wraps around.
    progress->Changes++;
    atomic_store_explicit(&progress->Record->Changes, progress->Changes, memory_order_release);
    if (wake == __ChangeWakeReaders) {
        __WakeReaders(service, session, progress);
    }
}

/**
 * @brief Store new values in a live record, AcceptedThrough first.
 * EndedThrough only grows. A smaller value would mean that a job which had
 * ended became pending again, which points at a fault in the core. It is not
 * stored, and it is logged once for each record.
 * @return What changed. The caller counts a change unless it is Unchanged.
 */
static enum __ValuesChange
__StoreValues(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsSessionProgress*   progress,
    _In_    uint64_t                          accepted,
    _In_    uint64_t                          ended)
{
    enum __ValuesChange change = __ValuesUnchanged;

    if (accepted != progress->AcceptedThrough) {
        atomic_store_explicit(&progress->Record->AcceptedThrough, accepted, memory_order_release);
        progress->AcceptedThrough = accepted;
        change = __ValuesAcceptedOnly;
    }
    if (ended > progress->EndedThrough) {
        atomic_store_explicit(&progress->Record->EndedThrough, ended, memory_order_release);
        progress->EndedThrough = ended;
        change = __ValuesEnded;
    } else if (ended < progress->EndedThrough && progress->ShrinkLog == GraphicsProgressFaultNotLogged) {
        ERROR("graphics: session %u (generation %llu) has a pending job at or below request %llu, "
            "which had ended. Later ones of this record are not logged",
            __SessionIndex(service, session),
            (unsigned long long)session->Generation,
            (unsigned long long)progress->EndedThrough);
        progress->ShrinkLog = GraphicsProgressFaultLogged;
    }
    return change;
}

oserr_t
GraphicsProgressRecordMake(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsSessionProgress* progress = &session->Resources.Progress;
    const struct GraphicsStorageOps* storage = service->Backend.Storage;
    void*                           address = NULL;
    void*                           pages = NULL;
    oserr_t                         status;
    oserr_t                         undo;

    if (!__GraphicsHasProgressRecords(service) || progress->State != GraphicsProgressSlotNone) {
        return OS_EOK;
    }

    // Create rounds up to whole pages and zeroes them, so Reserved and the
    // rest of the page start as zero.
    status = storage->Create(service->Backend.Device, sizeof(GraphicsProgressRecord_t), &pages);
    if (status != OS_EOK) {
        ERROR("graphics: creating the progress record of session %u failed: %u",
            __SessionIndex(service, session), status);
        return status;
    }

    // The service writes the record for its whole life, so its CPU access
    // stays open until the record ends. Readers make no access calls.
    status = storage->BeginCpu(
        service->Backend.Device,
        pages,
        0,
        sizeof(GraphicsProgressRecord_t),
        GraphicsCpuWrite,
        &address
    );
    if (status != OS_EOK) {
        ERROR("graphics: opening CPU access to the progress record of session %u failed: %u",
            __SessionIndex(service, session), status);
        undo = storage->Destroy(service->Backend.Device, pages);
        if (undo != OS_EOK) {
            // Nothing refers to the storage any more. It stays until the
            // process ends.
            ERROR("graphics: destroying the progress record of session %u after a failed CPU access failed: %u",
                __SessionIndex(service, session), undo);
        }
        return status;
    }

    // No reader has a token yet, so the order of these first stores does
    // not matter. Changes counts them as one change, and nobody can wait on
    // the record yet, so nobody is woken.
    progress->Storage = pages;
    progress->Record = address;
    progress->Record->Version = GRAPHICS_PROGRESS_RECORD_VERSION;
    progress->Record->SessionGeneration = session->Generation;
    __StoreState(progress, GraphicsProgressOpen);
    progress->AcceptedThrough = 0;
    progress->EndedThrough = 0;
    progress->ShrinkLog = GraphicsProgressFaultNotLogged;
    progress->WakeLog = GraphicsProgressFaultNotLogged;
    progress->Changes = 0;
    (void)__StoreValues(
        service,
        session,
        progress,
        session->Resources.LastSubmissionId,
        GraphicsJobsEndedThrough(service, session)
    );
    __CountChange(service, session, progress, __ChangeQuiet);
    progress->State = GraphicsProgressSlotLive;
    return OS_EOK;
}

void
GraphicsProgressRecordUpdate(
    _In_    struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsSessionProgress* progress = &session->Resources.Progress;
    enum __ValuesChange             change;

    if (progress->State != GraphicsProgressSlotLive) {
        return;
    }
    change = __StoreValues(
        service,
        session,
        progress,
        session->Resources.LastSubmissionId,
        GraphicsJobsEndedThrough(service, session)
    );
    if (change == __ValuesEnded) {
        __CountChange(service, session, progress, __ChangeWakeReaders);
    } else if (change == __ValuesAcceptedOnly) {
        __CountChange(service, session, progress, __ChangeQuiet);
    }
}

void
GraphicsProgressRecordsStop(
    _InOut_ struct GraphicsService* service)
{
    struct GraphicsSessionProgress* progress;
    uint32_t                        i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        progress = &service->Sessions[i].Resources.Progress;
        if (progress->State != GraphicsProgressSlotLive) {
            continue;
        }
        if (progress->RecordState == GraphicsProgressStopped) {
            continue;
        }
        __StoreState(progress, GraphicsProgressStopped);
        __CountChange(service, &service->Sessions[i], progress, __ChangeWakeReaders);
    }
}

/**
 * @brief Revoke one reader token of a record.
 * @return OS_EOK when there was nothing to revoke or Revoke succeeded, or the
 *         Revoke error with the token kept for a retry.
 */
static oserr_t
__RevokeReader(
    _InOut_ struct GraphicsService*         service,
    _InOut_ struct GraphicsSessionProgress* progress,
    _InOut_ struct GraphicsProgressReader*  reader)
{
    oserr_t status;

    if (reader->State != GraphicsProgressReaderExported) {
        return OS_EOK;
    }
    status = service->Backend.Storage->ClientViews->Revoke(
        service->Backend.Device,
        progress->Storage,
        &reader->Token
    );
    if (status != OS_EOK) {
        return status;
    }

    // Mappings the reader already made stay valid, as for client views. The
    // service has no use for the token, and its secret should not stay.
    memset(reader, 0, sizeof(*reader));
    return OS_EOK;
}

/**
 * @brief Revoke the tokens a closing session got as a reader, from the
 *        record of every session, its own included.
 * @return OS_EOK, or the first Revoke error. Every token is still tried.
 */
static oserr_t
__CloseReaderTokens(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsSessionProgress* progress;
    uint32_t                        readerIndex = __SessionIndex(service, session);
    oserr_t                         firstError = OS_EOK;
    oserr_t                         status;
    uint32_t                        i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        progress = &service->Sessions[i].Resources.Progress;
        if (progress->State == GraphicsProgressSlotNone) {
            continue;
        }
        status = __RevokeReader(service, progress, &progress->Readers[readerIndex]);
        if (status != OS_EOK) {
            ERROR("graphics: revoking the token of reader session %u for the progress record of session %u failed: %u",
                readerIndex, i, status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
    }
    return firstError;
}

/**
 * @brief Write the final state of a closing session's record, then let go of
 *        its reader tokens, its CPU access and its storage, in that order.
 * The storage may be destroyed only after every token for it was revoked,
 * and only after its CPU access ended. A failed step keeps the record in
 * Ending, and the next call starts again at that step.
 * @return OS_EOK when the record is gone or never existed, or the first
 *         error.
 */
static oserr_t
__EndRecord(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsSessionProgress* progress = &session->Resources.Progress;
    enum GraphicsProgressState      finalState;
    enum __ValuesChange             change;
    enum __ChangeWake               wake = __ChangeQuiet;
    oserr_t                         firstError = OS_EOK;
    oserr_t                         status;
    uint32_t                        i;

    if (progress->State == GraphicsProgressSlotNone) {
        return OS_EOK;
    }
    if (progress->State == GraphicsProgressSlotLive) {
        // No job is pending now, so EndedThrough reaches AcceptedThrough. A
        // stopping service keeps Stopped, which tells readers more. The final
        // values and state are one change. It wakes the readers unless
        // neither EndedThrough nor State moved, as when Stopped was already
        // stored and no job ended since.
        finalState = service->Stopping ? GraphicsProgressStopped : GraphicsProgressClosed;
        change = __StoreValues(
            service,
            session,
            progress,
            session->Resources.LastSubmissionId,
            GraphicsJobsEndedThrough(service, session)
        );
        if (change == __ValuesEnded || progress->RecordState != finalState) {
            wake = __ChangeWakeReaders;
        }
        __StoreState(progress, finalState);
        __CountChange(service, session, progress, wake);
        progress->State = GraphicsProgressSlotEnding;
    }

    for (i = 0; i < service->Info.MaxSessions; i++) {
        status = __RevokeReader(service, progress, &progress->Readers[i]);
        if (status != OS_EOK) {
            ERROR("graphics: revoking the token of reader session %u for the progress record of session %u failed: %u",
                i, __SessionIndex(service, session), status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
    }
    if (firstError != OS_EOK) {
        return firstError;
    }

    if (progress->Record != NULL) {
        status = service->Backend.Storage->EndCpu(service->Backend.Device, progress->Storage);
        if (status != OS_EOK) {
            ERROR("graphics: ending CPU access to the progress record of session %u failed: %u",
                __SessionIndex(service, session), status);
            return status;
        }
        progress->Record = NULL;
    }
    status = service->Backend.Storage->Destroy(service->Backend.Device, progress->Storage);
    if (status != OS_EOK) {
        ERROR("graphics: destroying the progress record of session %u failed: %u",
            __SessionIndex(service, session), status);
        return status;
    }
    progress->Storage = NULL;
    progress->AcceptedThrough = 0;
    progress->EndedThrough = 0;
    progress->ShrinkLog = GraphicsProgressFaultNotLogged;
    progress->WakeLog = GraphicsProgressFaultNotLogged;
    progress->State = GraphicsProgressSlotNone;
    return OS_EOK;
}

oserr_t
GraphicsCloseProgress(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    oserr_t readerStatus;
    oserr_t recordStatus;

    if (!__GraphicsHasProgressRecords(service)) {
        return OS_EOK;
    }

    // Both steps run on every call, so a failure in one does not hold up the
    // other.
    readerStatus = __CloseReaderTokens(service, session);
    recordStatus = __EndRecord(service, session);
    return readerStatus != OS_EOK ? readerStatus : recordStatus;
}

oserr_t
GraphicsOpenProgress(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const GrantToken_t*              imageToken,
    _Out_   GrantToken_t*                    recordOut,
    _Out_   uint64_t*                        sessionGenerationOut)
{
    struct GraphicsSessionSlot*     reader;
    struct GraphicsSessionSlot*     owner;
    struct GraphicsBufferSlot*      buffer;
    struct GraphicsSessionProgress* progress;
    struct GraphicsProgressReader*  entry;
    GrantToken_t                    token;
    oserr_t                         status;

    status = GraphicsFindSession(service, caller, sessionRef, &reader);
    if (status != OS_EOK) {
        return status;
    }
    if (!__GraphicsHasProgressRecords(service)) {
        return OS_ENOTSUPPORTED;
    }
    if (reader->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }

    // The export ID finds the import, and the secret must match too. Today
    // the kernel gives every token the same secret, so the comparison holds
    // back nothing yet. See graphics/progress_record.h.
    status = GraphicsFindImport(service, imageToken->ExportGlobalHandleID, &owner, &buffer);
    if (status != OS_EOK) {
        return OS_ENOENT;
    }
    if (memcmp(buffer->Import.Secret, imageToken->Secret, sizeof(buffer->Import.Secret)) != 0) {
        return OS_ENOENT;
    }

    // An import is made only after its session's record, and the record
    // ends only after the session's storage is gone. So a live import
    // without a live record points at a fault in the core.
    progress = &owner->Resources.Progress;
    if (progress->State != GraphicsProgressSlotLive) {
        ERROR("graphics: session %u has an import of export %u but no live progress record",
            __SessionIndex(service, owner), (uint32_t)imageToken->ExportGlobalHandleID);
        return OS_ENOENT;
    }

    // One token for each reader session. A repeat gets the token it was
    // given before, so a lost reply is recovered without a new export.
    entry = &progress->Readers[__SessionIndex(service, reader)];
    if (entry->State != GraphicsProgressReaderExported) {
        status = service->Backend.Storage->ClientViews->Export(
            service->Backend.Device,
            progress->Storage,
            GraphicsClientViewRead,
            caller->Principal,
            &token
        );
        if (status != OS_EOK) {
            ERROR("graphics: exporting the progress record of session %u to session %u failed: %u",
                __SessionIndex(service, owner), __SessionIndex(service, reader), status);
            return status;
        }
        entry->Token = token;
        entry->State = GraphicsProgressReaderExported;
    }
    *recordOut = entry->Token;
    *sessionGenerationOut = owner->Generation;
    return OS_EOK;
}
