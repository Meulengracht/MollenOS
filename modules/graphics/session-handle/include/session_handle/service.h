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
 * Session handle service
 * - A module that serves sessions gives each session a handle that its
 *   client holds. The module is the handle service of the kernel for them
 *   (os/handle.h), as filed is for open files. When the client closes its
 *   handle, or its process ends and the kernel closes it, the kernel reports
 *   the ID of the handle's resource, and the module ends the session.
 * - This library holds what every such module needs: the cleanup queue, the
 *   registration with the kernel, the cleanup job that reads the IDs, and
 *   the calls that make a handle and revoke its token. The module supplies
 *   its lock and the call that ends the session of an ID
 *   (struct SessionHandleConfig).
 * - Used by modules/graphics/bcm-display and modules/graphics/v3d. The order
 *   of the calls and the reasons for it are at the top of service.c.
 */

#ifndef __SESSION_HANDLE_SERVICE_H__
#define __SESSION_HANDLE_SERVICE_H__

#include <os/osdefs.h>
#include <os/types/grants.h>
#include <os/types/handle.h>
#include <os/usched/mutex.h>

// How many resource IDs the cleanup job reads at once (OSHandleReadCleanup).
// More pending IDs take more reads.
#define SESSION_HANDLE_CLEANUP_BATCH 16U

// How long the cleanup job sleeps after a failed wait, so a wait that keeps
// failing does not take the whole core: 16 ms, about one frame at 60 Hz.
#define SESSION_HANDLE_FAILED_WAIT_PAUSE_US 16000U

/**
 * Where the handle service is in its life.
 * None: No cleanup queue and no registration exist.
 * Running: The cleanup queue and the registration exist, and the cleanup job
 *          waits on the queue for the IDs of closed session handles.
 * Stopping: The unload asked the cleanup job to end. No new handle is made,
 *           and the job reads no more IDs.
 * Closed: The registration and the queue are destroyed. The kernel freed
 *         every resource of the registration.
 */
enum SessionHandleServiceState {
    SessionHandleServiceNone = 0,
    SessionHandleServiceRunning,
    SessionHandleServiceStopping,
    SessionHandleServiceClosed
};

/**
 * The part of the module.
 * Name: The start of every log line, for example "bcm-display". Must stay
 *       valid until the close.
 * Lock: The module lock. The cleanup job takes it to read the state and
 *       around the EndSession calls of one batch, and never waits for the
 *       kernel with it held.
 * EndSession: Ends the session whose handle has this resource ID. The
 *             cleanup job calls it with Lock held. An ID that no session has
 *             is normal, as a client that closed its session before its
 *             handle leaves one. It logs its own failures, and must not
 *             wait.
 * Context: Passed to EndSession.
 */
struct SessionHandleConfig {
    const char*        Name;
    struct usched_mtx* Lock;
    void               (*EndSession)(
        _In_ void*  context,
        _In_ uuid_t resourceId);
    void*              Context;
};

/**
 * The handle service of one module. Zero it before the first start.
 * State: Changed with Config.Lock held, read by the cleanup job with it
 *        held. SessionHandleCreate reads it on the job that serves an open.
 *        The modules have one execution unit and a job runs until it waits,
 *        so the two never run at the same time.
 * CleanupQueue: The notification queue the kernel posts to when a resource
 *               of the registration lost its last reference.
 * Registration: The registration with the kernel (OSHandleRegisterProvider).
 *               The session handles are its resources.
 */
struct SessionHandleService {
    enum SessionHandleServiceState State;
    OSHandle_t                     CleanupQueue;
    OSHandle_t                     Registration;
    struct SessionHandleConfig     Config;
};

/**
 * @brief Creates the cleanup queue, registers it with the kernel and queues
 * the cleanup job. Call it before the module accepts the first open, with
 * the module lock held. On failure it undoes what it made, in reverse order,
 * and the state stays None.
 *
 * @param service The service. Its state must be None.
 * @param config The part of the module, copied. Every member but Context is
 *               required.
 * @param jobOut Receives the cleanup job, which the module joins at the
 *               unload.
 * @return OS_EOK, or the first error (logged).
 */
__EXTERN oserr_t
SessionHandleServiceStart(
    _In_  struct SessionHandleService*      service,
    _In_  const struct SessionHandleConfig* config,
    _Out_ uuid_t*                           jobOut);

/**
 * @brief Tells the cleanup job to end: moves the state to Stopping and wakes
 * the job through its queue. Call it with the module lock held, which the
 * job takes to read the state. It does not wait. The unload joins the job
 * afterwards. Does nothing unless the state is Running.
 */
__EXTERN void
SessionHandleServiceStop(
    _In_ struct SessionHandleService* service);

/**
 * @brief Destroys the registration, then the cleanup queue. Call it after
 * the cleanup job ended. The kernel then frees every resource of the
 * registration, so a handle that a client still holds names nothing. Does
 * nothing unless the state is Stopping.
 */
__EXTERN void
SessionHandleServiceClose(
    _In_ struct SessionHandleService* service);

/**
 * @brief Makes the handle of a new session: a resource of the registration,
 * a single-use token of it that only the security group principal can
 * import, and then closes the module's own first reference. From then on the
 * token holds the resource until the client imports it or the token is
 * revoked. Does not wait.
 *
 * @param principal The security group of the caller of open, from the
 *                  kernel's receive credentials.
 * @param resourceIdOut Receives the ID the kernel reports when the last
 *                      reference is gone. The kernel never uses it again.
 * @param tokenOut Receives the token for the reply of open.
 * @return OS_EOK, OS_EBUSY when the service is not running, OS_EPERMISSIONS
 *         for a principal that a token cannot name, or the error of the
 *         kernel call that failed (logged). On failure nothing is left, and
 *         the outputs are unchanged.
 */
__EXTERN oserr_t
SessionHandleCreate(
    _In_  struct SessionHandleService* service,
    _In_  uint64_t                     principal,
    _Out_ uuid_t*                      resourceIdOut,
    _Out_ GrantToken_t*                tokenOut);

/**
 * @brief Revokes the token of a session handle when its session ends. A
 * token that was never imported lets go of the resource. A token the client
 * imported is used up: the revoke only frees it, and the client's handle
 * stays. Works in every state of the service.
 * @return OS_EOK, or the kernel's error, which the caller logs with the
 *         number of the session.
 */
__EXTERN oserr_t
SessionHandleRevoke(
    _In_ const GrantToken_t* token);

/**
 * @brief The body of the cleanup job. It runs SessionHandleServiceNext until
 * that returns false after SessionHandleServiceStop.
 * @param argument The service.
 */
__EXTERN void
SessionHandleCleanupJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

/**
 * @brief One round of the cleanup job: waits on the cleanup queue without a
 * lock, then reads the IDs of closed session handles in batches of
 * SESSION_HANDLE_CLEANUP_BATCH until none is left, and gives each to
 * EndSession with the module lock held. A failed wait or read is logged, and
 * the round ends.
 * @return false once the unload asked the job to end, true otherwise.
 */
__EXTERN bool
SessionHandleServiceNext(
    _In_ struct SessionHandleService* service);

#endif //!__SESSION_HANDLE_SERVICE_H__
