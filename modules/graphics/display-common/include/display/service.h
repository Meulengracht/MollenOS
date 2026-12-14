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
 * - Every call, the backend reports included, must come from one serialized
 *   executor. display-common takes no lock around backend calls.
 * - The answers are those of protocols/contracts/display.gr. Outputs are
 *   unchanged on failure.
 */

#ifndef __DISPLAY_SERVICE_H__
#define __DISPLAY_SERVICE_H__

#include <display/backend.h>

struct DisplayService;

/**
 * @brief Creates the service and allocates all of its tables.
 *
 * @param info Identity and limits. Limits must be within DISPLAY_MAX_*,
 *             Formats must name known formats only, StrideAlignment and
 *             MaxImageBytes must not be zero.
 * @param backend Backend calls with every member set. They must stay valid
 *                until DisplayServiceDestroy succeeded.
 * @param control The check for control sessions, with Check set.
 * @param events The event senders, with every member set.
 * @param serviceOut Receives the service on success.
 * @return OS_EOK, OS_EINVALPARAMS for bad arguments, or OS_EOOM.
 */
__EXTERN oserr_t
DisplayServiceCreate(
    _In_  const struct DisplayDeviceInfo*   info,
    _In_  const struct DisplayBackend*      backend,
    _In_  const struct DisplayControlCheck* control,
    _In_  const struct DisplayEventOps*     events,
    _Out_ struct DisplayService**           serviceOut);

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
 * @brief Copies the identity and limits the service was created with.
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
 * @param version Must be DISPLAY_COMMON_VERSION.
 * @param flags Zero for a read-only session, or DISPLAY_OPEN_CONTROL.
 * @param sessionOut Receives the session reference.
 * @return OS_EOK, OS_EPERMISSIONS, OS_ENOENT, OS_ENOTSUPPORTED, OS_EPROTOCOL
 *         or OS_EBUSY as open in display.gr, or the error of the control check.
 */
__EXTERN oserr_t
DisplaySessionOpen(
    _In_  struct DisplayService*       service,
    _In_  const struct DisplayCaller*  caller,
    _In_  uuid_t                       deviceId,
    _In_  uint32_t                     version,
    _In_  uint32_t                     flags,
    _Out_ struct DisplaySessionRef*    sessionOut);

/**
 * @brief Ends a session as close in display.gr.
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
 * @brief Drops the client's reference of an image. The storage is freed now
 * when scanout does not read it, otherwise when the hardware took a later
 * list on every output that showed it.
 * @return OS_EOK or a lookup error. A failed free is logged and retried by
 *         DisplayServiceCollect, the reference is gone either way.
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
 * @brief Reported by the backend: a monitor was plugged in or out. Sends
 * output_changed to every open session.
 * @return OS_EOK, or OS_ENOENT (logged) for an output that does not exist.
 */
__EXTERN oserr_t
DisplayServiceOutputChanged(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ enum DisplayOutputState state);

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
 * @brief Retries the work that failed before: closing sessions whose
 * outputs could not be turned off, and freeing storage the backend could not
 * free. Call it after backend progress.
 * @return OS_EOK or the first error that remains.
 */
__EXTERN oserr_t
DisplayServiceCollect(
    _In_ struct DisplayService* service);

#endif //!__DISPLAY_SERVICE_H__
