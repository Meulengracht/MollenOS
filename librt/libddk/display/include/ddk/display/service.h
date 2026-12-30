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
 * Display service
 * - Sessions, outputs, images and the lists given to the hardware of one
 *   display device. It has no hardware code and parses no IPC.
 * - Every call, the backend reports included, must be made with the module lock
 *   held, the lock given to DisplayProtocolAttach. The requests of the contract
 *   take it themselves (protocol.c). The service takes no lock. A backend call
 *   may sleep while the lock is held.
 * - The answers are those of protocols/contracts/display.gr. Outputs are
 *   unchanged on failure.
 */

#ifndef __DISPLAY_SERVICE_H__
#define __DISPLAY_SERVICE_H__

#include <ddk/display/backend.h>

struct DisplayService;

/**
 * @brief Creates the service and allocates all of its tables.
 *
 * @param info Identity and limits. Limits must be within DISPLAY_MAX_*,
 *             Formats must name known formats only, StrideAlignment and
 *             MaxImageBytes must not be zero, Features must be zero.
 * @param backend Backend calls with every member of Ops set. Only UpdateRows,
 *                and the SetCursor/MoveCursor pair, may be NULL. RenderSources
 *                is NULL, or has every member set. They must stay valid until
 *                DisplayServiceDestroy succeeded.
 * @param control The checks for control sessions and the console session, with
 *                Check and CheckConsole set.
 * @param handles The session handle calls, with Create and Revoke set. Every
 *                session gets a handle, so a service without them is not
 *                created.
 * @param events The event senders, with every member set.
 * @param serviceOut Receives the service on success.
 * @return OS_EOK, OS_EINVALPARAMS for bad arguments, or OS_EOOM.
 */
__EXTERN oserr_t
DisplayServiceCreate(
    _In_  const struct DisplayDeviceInfo*       info,
    _In_  const struct DisplayBackend*          backend,
    _In_  const struct DisplayControlCheck*     control,
    _In_  const struct DisplaySessionHandleOps* handles,
    _In_  const struct DisplayEventOps*         events,
    _Out_ struct DisplayService**               serviceOut);

/**
 * @brief Ends every session and frees the service once all image storage is
 * freed. Control sessions turn their outputs off as in DisplaySessionClose.
 *
 * @param service The service. It stays valid when the call fails.
 * @return OS_EOK when the service was freed. OS_EBUSY while scanout still
 *         reads an image: the backend must report the lists it takes, and
 *         the module calls this again. Otherwise the first backend error.
 *         After the first call no session can be opened.
 */
__EXTERN oserr_t
DisplayServiceDestroy(
    _In_ struct DisplayService* service);

/**
 * @brief Copies the identity and limits the service was created with, and
 * the feature bits display-common set.
 */
__EXTERN void
DisplayServiceDescribe(
    _In_  const struct DisplayService* service,
    _Out_ struct DisplayDeviceInfo*    infoOut);

/**
 * @brief Opens a session, or returns the caller's session again.
 *
 * @param caller Identity from the receiving transport.
 * @param deviceId The device of this service.
 * @param version From DISPLAY_FIRST_VERSION to DISPLAY_COMMON_VERSION. The
 *                session keeps it: only a session of version 2 or later may
 *                use the wait on rendering.
 * @param flags Zero for a read-only session, or DISPLAY_OPEN_CONTROL.
 * @param sessionOut Receives the session reference.
 * @param tokenOut Receives the token of the session handle, which only the
 *                 caller's security group can import. A repeated open
 *                 receives the token of the first one.
 * @return OS_EOK, OS_EPERMISSIONS, OS_ENOENT, OS_ENOTSUPPORTED, OS_EPROTOCOL
 *         or OS_EBUSY as open in display.gr, the error of the control check,
 *         or the error of the module's Create (logged). A failed open leaves
 *         no session and no handle.
 */
__EXTERN oserr_t
DisplaySessionOpen(
    _In_  struct DisplayService*       service,
    _In_  const struct DisplayCaller*  caller,
    _In_  uuid_t                       deviceId,
    _In_  uint32_t                     version,
    _In_  uint32_t                     flags,
    _Out_ struct DisplaySessionRef*    sessionOut,
    _Out_ GrantToken_t*                tokenOut);

/**
 * @brief Ends a session as close in display.gr, and revokes the token of its
 * session handle.
 *
 * @return OS_EOK, a lookup error, or the backend error of turning an output
 *         off. On that error the session stays closing and only another
 *         close resolves it. DisplayServiceCollect also retries it.
 */
__EXTERN oserr_t
DisplaySessionClose(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session);

/**
 * @brief Describes one output.
 * @return OS_EOK, a lookup error, OS_EBUSY for a closing session, OS_ENOENT
 *         for an index at or above OutputCount, or the backend error.
 */
__EXTERN oserr_t
DisplayOutputQuery(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* session,
    _In_  uint32_t                        output,
    _Out_ struct DisplayOutputInfo*       infoOut);

/**
 * @brief Describes one mode of an output.
 * @return As DisplayOutputQuery, and OS_ENOENT for an index at or above the
 *         output's ModeCount.
 */
__EXTERN oserr_t
DisplayModeQuery(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* session,
    _In_  uint32_t                        output,
    _In_  uint32_t                        index,
    _Out_ struct DisplayMode*             modeOut);

/**
 * @brief Creates an image, or returns the image an earlier create with the
 * same creation ID made.
 *
 * @param creationId Not zero, larger than the last one of the session for a
 *                   new image.
 * @param description What the client asks for. Checked as create_image in
 *                    display.gr.
 * @param imageOut Receives the image reference.
 * @param storageOut Receives the token and size. Its Storage member is the
 *                   backend's own and must not leave the service.
 * @return OS_EOK or an error as create_image in display.gr.
 */
__EXTERN oserr_t
DisplayImageCreate(
    _In_  struct DisplayService*                service,
    _In_  const struct DisplayCaller*           caller,
    _In_  const struct DisplaySessionRef*       session,
    _In_  uint64_t                              creationId,
    _In_  const struct DisplayImageDescription* description,
    _Out_ struct DisplayObjectRef*              imageOut,
    _Out_ struct DisplayImageStorage*           storageOut);

/**
 * @brief Gives a second grant token for an image, which the graphics service
 * can attach, or the one an earlier call gave (share_image in display.gr).
 *
 * @param image A held image of the session.
 * @param tokenOut Receives the token. Read and write, receiver Any.
 * @return OS_EOK, an error of DisplayFindControlSession, OS_ENOENT for an
 *         image the session does not hold, or the backend error (logged).
 *         A failed share leaves nothing behind.
 */
__EXTERN oserr_t
DisplayImageShare(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* session,
    _In_  const struct DisplayObjectRef*  image,
    _Out_ GrantToken_t*                   tokenOut);

/**
 * @brief Drops the client's reference of an image and revokes its shared
 * token. The storage is freed now when scanout does not read it, otherwise
 * when the hardware took a later list on every output that showed it.
 * @return OS_EOK or a lookup error. A failed revoke or free is logged and
 *         retried by DisplayServiceCollect, the reference is gone either way.
 */
__EXTERN oserr_t
DisplayImageRelease(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ const struct DisplayObjectRef*  image);

/**
 * @brief Checks a state without any backend call that reaches the hardware.
 * @return OS_EOK or an error as check_state in display.gr.
 */
__EXTERN oserr_t
DisplayStateCheck(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayState*      state);

/**
 * @brief Checks a state and gives it to the backend as a new list.
 * @return OS_EOK, an error of DisplayStateCheck, OS_EBUSY while an earlier
 *         list of the output was not taken yet, or the backend error.
 */
__EXTERN oserr_t
DisplayStateApply(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayState*      state);

/**
 * @brief Shows an image on an output in the mode the output has.
 * @return OS_EOK or an error as present in display.gr.
 */
__EXTERN oserr_t
DisplayImagePresent(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayObjectRef*  image,
    _In_ uint64_t                        requestId);

/**
 * @brief Shows, replaces or hides the hardware cursor plane of an output
 * (set_cursor in display.gr).
 * @return OS_EOK, OS_ENOTSUPPORTED without DISPLAY_FEATURE_CURSOR, a session or
 *         validation error, or the backend error.
 */
__EXTERN oserr_t
DisplayCursorSet(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayCursorState* cursor);

/**
 * @brief Moves the active hardware cursor plane of an output (move_cursor in
 * display.gr).
 * @return OS_EOK, OS_ENOTSUPPORTED without DISPLAY_FEATURE_CURSOR, a session or
 *         validation error, or the backend error.
 */
__EXTERN oserr_t
DisplayCursorMove(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ int32_t                         x,
    _In_ int32_t                         y);

/**
 * @brief Tells the backend which rows of a shown image the console session
 * changed (update_rows in display.gr). Does nothing for a backend without
 * UpdateRows.
 *
 * @param firstRow The first changed row. Row 0 is the top one.
 * @param rowCount The number of changed rows. Not zero.
 * @return OS_EOK, also when the backend has no UpdateRows. An error of
 *         DisplayFindImageSession, OS_EPERMISSIONS for any session but the
 *         console session, OS_EINVALPARAMS for rows outside the image, or
 *         OS_ENOENT for an image that the session does not hold or that no
 *         output shows. The backend gets nothing after an error.
 */
__EXTERN oserr_t
DisplayImageUpdateRows(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ const struct DisplayObjectRef*  image,
    _In_ uint32_t                        firstRow,
    _In_ uint32_t                        rowCount);

/**
 * @brief Starts the attach of a render source for an image
 * (attach_render_source in display.gr). Calls the backend's Attach and
 * answers. The result comes later through DisplayServiceRenderSourceDone.
 *
 * @param graphicsDeviceId The graphics device whose session imported the
 *                         image's shared token. Not zero.
 * @return OS_EOK or an error as attach_render_source in display.gr, or the
 *         error of Attach (logged). A failed Attach leaves nothing behind.
 */
__EXTERN oserr_t
DisplayRenderSourceAttach(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ const struct DisplayObjectRef*  image,
    _In_ uuid_t                          graphicsDeviceId);

/**
 * @brief Shows an image once the jobs that render it have ended
 * (present_rendered in display.gr). Never waits: a present whose jobs still
 * run is held and answered, and DisplayServiceRenderProgress gives it to the
 * backend later.
 *
 * @param renderPoint The request ID of the last graphics job that writes the
 *                    image, or zero to show it as present does.
 * @return OS_EOK or an error as present_rendered in display.gr.
 */
__EXTERN oserr_t
DisplayImagePresentRendered(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayObjectRef*  image,
    _In_ uint64_t                        requestId,
    _In_ uint64_t                        renderPoint);

/**
 * @brief Reported by the backend: the hardware took the list with this
 * sequence on this output. Earlier lists of the output are no longer read.
 * Sends presented for the image of the list, and released for each image
 * that scanout no longer reads. Frees images the client already released.
 *
 * @param time The time the hardware took the list (monotonic, nanoseconds).
 * @return OS_EOK, or OS_ENOENT (logged) when the output has no list with
 *         that sequence waiting. Nothing changes then.
 */
__EXTERN oserr_t
DisplayServiceListTaken(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ uint64_t               sequence,
    _In_ uint64_t               time);

/**
 * @brief Reported by the backend: the output has stopped and reads no image any
 * more. The backend calls it from a failing Apply (display/backend.h), where the
 * start in a new mode failed after the old mode was stopped.
 * Every list of the output is dropped, also one that is pending or held.
 * Sends released for each image that no other output shows, and presented for
 * none. Frees images the client already released. The output is then off: a
 * present is refused, and the next apply_state starts it again. The sequence
 * numbers of the output go on without a gap.
 *
 * @return OS_EOK, or OS_ENOENT (logged) for an output that does not exist.
 */
__EXTERN oserr_t
DisplayServiceOutputStopped(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output);

/**
 * @brief Reported by the backend: a monitor was plugged in or out, or the list of
 * modes of the output changed while its state stayed the same. Sends output_changed to
 * every open session.
 * @return OS_EOK, or OS_ENOENT (logged) for an output that does not exist.
 */
__EXTERN oserr_t
DisplayServiceOutputChanged(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ enum DisplayOutputState state);

/**
 * @brief Reported by the module: the attach that Attach started has ended.
 * Sends render_source_ready with the status to the image's session.
 *
 * @param image The key from the request of Attach.
 * @param source The module's render source on success, NULL otherwise.
 *               display-common reads it with Read and ends it with Destroy.
 * @param sessionGeneration The generation of the importing graphics session,
 *                          as open_progress returned it. Every later reading
 *                          of the source must report the same one.
 * @param status OS_EOK when the source works, otherwise why the attach
 *               failed. The image can then be attached again.
 * @return OS_EOK, or OS_ENOENT (logged) when the image is gone, was released
 *         or has no attach running. The source is destroyed then, and no
 *         event goes out.
 */
__EXTERN oserr_t
DisplayServiceRenderSourceDone(
    _In_ struct DisplayService*        service,
    _In_ const struct DisplayImageKey* image,
    _In_ void*                         source,
    _In_ uint64_t                      sessionGeneration,
    _In_ oserr_t                       status);

/**
 * @brief Reported by the module's worker, before DisplayServiceCollect:
 * checks every held present. A held present is given to the backend once its
 * render point has ended. It is also given, with one warning for the image,
 * when the importing session's jobs may never end (state not Open), or 2
 * seconds (DISPLAY_RENDER_DEADLINE_NS) after the first call that saw it. A
 * source that reports another session generation is marked failed, and its
 * present is given as well. A present the backend refuses is dropped.
 *
 * @param now The monotonic time in nanoseconds.
 * @return OS_EOK, or the first error of the backend's Present (logged).
 */
__EXTERN oserr_t
DisplayServiceRenderProgress(
    _In_ struct DisplayService* service,
    _In_ uint64_t               now);

/**
 * What the worker needs while a present is held.
 * Deadline: The earliest deadline of a held present. Zero when a held present
 *           has not been seen by DisplayServiceRenderProgress yet: the worker
 *           calls it again at once.
 * Source: The render source of the present with that deadline.
 * Changes: The Changes value of Source that the last reading saw. A later
 *          stage waits on the record until Changes differs from it.
 */
struct DisplayRenderWait {
    uint64_t Deadline;
    void*    Source;
    uint32_t Changes;
};

/**
 * @brief Tells the worker whether a present is held, so it keeps checking
 * with DisplayServiceRenderProgress.
 * @param waitOut Receives the earliest deadline and its source when a
 *                present is held.
 * @return true while a present is held, false otherwise.
 */
__EXTERN bool
DisplayServiceRenderWaiting(
    _In_  const struct DisplayService* service,
    _Out_ struct DisplayRenderWait*    waitOut);

/**
 * @brief Ends every session of a connection that went away, as close does,
 * but sends nothing to it.
 * @param endpoint From the transport's disconnect callback, never from a
 *                 message.
 * @return OS_EOK or the first backend error. Sessions that failed stay
 *         closing, and DisplayServiceCollect retries them.
 */
__EXTERN oserr_t
DisplayServiceDisconnect(
    _In_ struct DisplayService* service,
    _In_ uint64_t               endpoint);

/**
 * @brief Reported by the module: the kernel reported that the last reference
 * to this session handle resource is gone, because the client closed its
 * handle or its process ended. Ends the session of the handle as
 * DisplayServiceDisconnect ends a session, and sends nothing to its client.
 * A session that is closing already tries again to turn its outputs off.
 * @param resourceId An ID the kernel reported, never one from a message.
 * @return OS_EOK when the session ended, OS_ENOENT (not logged) when no open
 *         or closing session has the handle, which is the normal case for a
 *         client that closed its session first, or the backend error of
 *         turning an output off (logged). The session then stays closing, and
 *         DisplayServiceCollect retries it.
 */
__EXTERN oserr_t
DisplayServiceSessionHandleClosed(
    _In_ struct DisplayService* service,
    _In_ uuid_t                 resourceId);

/**
 * @brief Retries the work that failed before: closing sessions whose
 * outputs could not be turned off, and freeing storage the backend could not
 * free. Call it after backend progress.
 * @return OS_EOK or the first error that remains.
 */
__EXTERN oserr_t
DisplayServiceCollect(
    _In_ struct DisplayService* service);

#endif //!__DISPLAY_SERVICE_H__
