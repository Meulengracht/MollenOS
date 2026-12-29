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
 * Session handle service (E1 of docs/display-session-end-design.md)
 * - Each session of a module gets one resource of the module's registration.
 *   The client imports the token of it from the reply of open and holds the
 *   only reference.
 * - When the client closes that reference, or its process ends and the
 *   kernel closes every handle of it, the kernel puts the resource's ID in
 *   the registration's queue and posts the cleanup queue. The cleanup job
 *   reads the IDs and gives each to the module, which ends the session of
 *   that handle. filed does the same for open files
 *   (services/filed/vfs/handles.c).
 *
 * The life of the handle service, and why in this order:
 * 1. The module starts it before it accepts an open
 *    (SessionHandleServiceStart): the cleanup queue, then the registration,
 *    then the cleanup job. The first open needs the registration.
 * 2. The cleanup job waits on the queue without a lock. For each batch of
 *    IDs it takes the module lock and calls EndSession.
 * 3. The unload moves the state to Stopping under the module lock and posts
 *    the registration on the queue (SessionHandleServiceStop). The post
 *    wakes the queue as the kernel's own post does (MarkHandle in
 *    __PostProviderCleanup), so the job wakes, sees Stopping and ends. IDs
 *    that come from then on are not read: the stop of the module's service
 *    that follows ends every session.
 * 4. The unload joins the job, then destroys the registration and the queue
 *    (SessionHandleServiceClose). The job reads the registration, so it must
 *    have ended first.
 * 5. Only then does the module's service stop. The job calls it, so it must
 *    have ended before. The stop revokes the token of every session that is
 *    left, which works without the registration.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <internal/_tls.h>
#include <os/grants.h>
#include <os/handle.h>
#include <os/notification_queue.h>
#include <os/usched/job.h>
#include <ddk/session-handle/service.h>

oserr_t
SessionHandleCreate(
    _In_  struct SessionHandleService* service,
    _In_  uint64_t                     principal,
    _Out_ uuid_t*                      resourceIdOut,
    _Out_ GrantToken_t*                tokenOut)
{
    const char*         name = service->Config.Name;
    GrantTokenOptions_t options = { 0 };
    GrantToken_t        token;
    OSHandle_t          firstReference;
    uuid_t              resourceId;
    oserr_t             status;
    oserr_t             undoStatus;

    if (service->State != SessionHandleServiceRunning) {
        return OS_EBUSY;
    }

    // A token names a security group with a uuid_t. A wider principal would
    // name another group, so it is refused, as filed does.
    if (principal == 0 || principal > UINT32_MAX) {
        ERROR("%s: principal %llu cannot be named by a session token", name, (unsigned long long)principal);
        return OS_EPERMISSIONS;
    }

    // The access mask is zero: the handle is only held, never used for a
    // request.
    TRACE("%s: making a session handle for principal %llu", name, (unsigned long long)principal);
    status = OSHandleCreate(&service->Registration, 0, &firstReference);
    if (status != OS_EOK) {
        ERROR("%s: creating a session handle failed: %u", name, status);
        return status;
    }
    resourceId = firstReference.ID;

    options.ResourceType = GrantTokenResourceTypeProvider;
    options.Scope = 0;
    options.TargetType = GrantTokenTargetTypeSpecific;
    options.TargetGlobalHandleID = (uuid_t)principal;
    options.Flags = GrantTokenFlagsSingleUse;
    TRACE("%s: making the token of session handle %u", name, resourceId);
    status = OSGrantTokenCreate(resourceId, &options, &token);
    if (status != OS_EOK) {
        ERROR("%s: creating the token of session handle %u failed: %u", name, resourceId, status);
        // The resource ends with its only reference. The kernel reports its
        // ID, which then names no session.
        undoStatus = OSHandleRelease(&firstReference);
        if (undoStatus != OS_EOK) {
            ERROR("%s: closing session handle %u after the failed token failed: %u", name, resourceId, undoStatus);
        }
        return status;
    }

    // The token now holds the resource until the client imports it. The
    // module's own reference must go, or the resource would never lose its
    // last reference and its session would never end with its client. The
    // token can only be made before that, as it needs the reference.
    TRACE("%s: closing the module's reference of session handle %u", name, resourceId);
    status = OSHandleRelease(&firstReference);
    if (status != OS_EOK) {
        ERROR("%s: closing the module's reference of session handle %u failed: %u", name, resourceId, status);
        undoStatus = OSGrantTokenRevoke(token.ControlHandleID);
        if (undoStatus != OS_EOK) {
            ERROR("%s: revoking the token of session handle %u failed: %u", name, resourceId, undoStatus);
        }
        return status;
    }

    TRACE("%s: session handle %u is made", name, resourceId);
    *resourceIdOut = resourceId;
    *tokenOut = token;
    return OS_EOK;
}

oserr_t
SessionHandleRevoke(
    _In_ const GrantToken_t* token)
{
    return OSGrantTokenRevoke(token->ControlHandleID);
}

oserr_t
SessionHandleServiceStart(
    _In_  struct SessionHandleService*      service,
    _In_  const struct SessionHandleConfig* config,
    _Out_ uuid_t*                           jobOut)
{
    uuid_t  job;
    oserr_t status;

    status = OSNotificationQueueCreate(0, &service->CleanupQueue);
    if (status != OS_EOK) {
        ERROR("%s: creating the cleanup queue of the session handles failed: %u", config->Name, status);
        return status;
    }

    status = OSHandleRegisterProvider(&service->CleanupQueue, &service->Registration);
    if (status != OS_EOK) {
        ERROR("%s: registering as the handle service of the session handles failed: %u", config->Name, status);
        OSHandleDestroy(&service->CleanupQueue);
        return status;
    }

    // The job reads the state under the module lock, which the caller holds,
    // so it cannot see None.
    service->Config = *config;
    service->State = SessionHandleServiceRunning;
    job = usched_job_queue(SessionHandleCleanupJob, service);
    if (job == UUID_INVALID) {
        ERROR("%s: queueing the cleanup job of the session handles failed", config->Name);
        service->State = SessionHandleServiceNone;
        OSHandleDestroy(&service->Registration);
        OSHandleDestroy(&service->CleanupQueue);
        return OS_EOOM;
    }
    *jobOut = job;
    return OS_EOK;
}

/**
 * @brief Gives the IDs of one batch to the module, under the module lock.
 * @return false when the unload asked the job to end, true otherwise.
 */
static bool
__EndSessions(
    _In_ struct SessionHandleService* service,
    _In_ const uuid_t*                resourceIds,
    _In_ uint32_t                     count)
{
    const struct SessionHandleConfig* config = &service->Config;
    uint32_t                          i;

    usched_mtx_lock(config->Lock);
    if (service->State != SessionHandleServiceRunning) {
        usched_mtx_unlock(config->Lock);
        return false;
    }
    for (i = 0; i < count; i++) {
        TRACE("%s: session handle %u was closed", config->Name, resourceIds[i]);
        config->EndSession(config->Context, resourceIds[i]);
    }
    usched_mtx_unlock(config->Lock);
    TRACE("%s: the sessions of %u closed session handles are ended", config->Name, count);
    return true;
}

/**
 * @brief Tells whether the unload asked the job to end. Takes the module
 * lock.
 */
static bool
__Stopping(
    _In_ struct SessionHandleService* service)
{
    bool stopping;

    usched_mtx_lock(service->Config.Lock);
    stopping = service->State != SessionHandleServiceRunning;
    usched_mtx_unlock(service->Config.Lock);
    return stopping;
}

bool
SessionHandleServiceNext(
    _In_ struct SessionHandleService* service)
{
    const char*        name = service->Config.Name;
    struct ioset_event event;
    OSAsyncContext_t*  asyncContext = __tls_current()->async_context;
    uuid_t             resourceIds[SESSION_HANDLE_CLEANUP_BATCH];
    uint32_t           count;
    int                eventCount;
    oserr_t            status;

    // A usched job starts each asynchronous call with a fresh context, and
    // waits without a lock, so the module's other jobs keep running.
    if (asyncContext != NULL) {
        OSAsyncContextInitialize(asyncContext);
    }
    status = OSNotificationQueueWait(&service->CleanupQueue, &event, 1, 0, NULL, &eventCount, asyncContext);
    TRACE("%s: the cleanup job woke with status %u", name, status);
    if (__Stopping(service)) {
        return false;
    }
    if (status != OS_EOK) {
        if (status != OS_EINTERRUPTED) {
            ERROR("%s: waiting on the cleanup queue of the session handles failed: %u", name, status);
            if (usched_job_sleep_us(SESSION_HANDLE_FAILED_WAIT_PAUSE_US) != 0) {
                ERROR("%s: the cleanup job failed to sleep after the failed wait: %i", name, errno);
            }
        }
        return true;
    }

    // A wakeup only says that IDs may be waiting. Read until none is left,
    // also when there are more than one read takes. A wakeup with no IDs
    // left, for example after an earlier read took them, gives an empty
    // read.
    do {
        TRACE("%s: reading the closed session handles", name);
        status = OSHandleReadCleanup(&service->Registration, resourceIds, SESSION_HANDLE_CLEANUP_BATCH, &count);
        if (status != OS_EOK) {
            // The kernel keeps the IDs and posts the queue again, so the next
            // round reads them.
            ERROR("%s: reading the closed session handles failed: %u", name, status);
            return true;
        }
        if (!__EndSessions(service, resourceIds, count)) {
            return false;
        }
    } while (count != 0);
    return true;
}

void
SessionHandleCleanupJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct SessionHandleService* service = argument;

    // The unload ends the job with SessionHandleServiceStop.
    (void)cancellationToken;
    while (SessionHandleServiceNext(service)) { }
}

void
SessionHandleServiceStop(
    _In_ struct SessionHandleService* service)
{
    oserr_t status;

    if (service->State != SessionHandleServiceRunning) {
        return;
    }
    service->State = SessionHandleServiceStopping;

    // A post of the registration reaches the queue as a post of the kernel
    // does. It stays on the queue when the job does not wait yet, so the
    // next wait returns at once.
    status = OSNotificationQueuePost(&service->Registration, IOSETIN);
    if (status != OS_EOK) {
        ERROR("%s: waking the cleanup job for the unload failed: %u, the unload waits for the next "
              "closed session handle", service->Config.Name, status);
    }
}

void
SessionHandleServiceClose(
    _In_ struct SessionHandleService* service)
{
    if (service->State != SessionHandleServiceStopping) {
        return;
    }

    // The registration goes first. Its queue then gets no more posts, and
    // OSHandleDestroy logs a failure itself.
    OSHandleDestroy(&service->Registration);
    OSHandleDestroy(&service->CleanupQueue);
    service->State = SessionHandleServiceClosed;
}
