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
 * Screen Session
 * - The calls of the display contract that syslogd makes on its console session
 *   (protocols/contracts/display.gr). A console session may read the output and
 *   its modes, make images, apply a state, name changed rows and close. Every other
 *   call would be refused. screen.c decides when each call is made.
 * - Every call but ScreenSessionUpdateRows waits at most SCREEN_SESSION_ANSWER_MS
 *   for its answer. The other jobs of syslogd run meanwhile. The caller must hold no
 *   lock: the display driver can wait for syslogd before it answers.
 * - ScreenSessionUpdateRows has no answer and never waits. Its caller logs a failure,
 *   and the session goes on.
 * - Any other call that cannot be sent or gets no answer is logged here, and it marks the
 *   session as lost (enum ScreenSessionLink). That is what a driver that is gone
 *   looks like. A refusal of the driver is an answer. The session goes on, and the
 *   caller logs what the refusal means.
 */

#ifndef __SYSLOGD_SCREEN_SESSION_H__
#define __SYSLOGD_SCREEN_SESSION_H__

#include <ctt_display_service.h>
#include <os/osdefs.h>
#include <os/types/handle.h>

// How long the driver may take for an answer. It handles one call at a time, and
// a mode switch before this call can hold it for some seconds (9.4 of
// docs/display-mode-setting-design.md).
#define SCREEN_SESSION_ANSWER_MS 10000U

// The one output that the console uses.
#define SCREEN_SESSION_OUTPUT 0U

/**
 * @brief Whether the driver answers the calls of a session.
 */
enum ScreenSessionLink {
    // Every call so far was answered, with success or with an error.
    SCREEN_SESSION_ANSWERS,
    // A call could not be sent, had no answer in time, or its answer could not be
    // read. The caller must close the session.
    SCREEN_SESSION_LOST
};

/**
 * @brief Whether a display needs to hear which rows of a shown image changed.
 */
enum ScreenSessionRows {
    // The image itself is on the screen.
    SCREEN_SESSION_ROWS_NOT_NEEDED,
    // The display shows a copy, and copies the rows that ScreenSessionUpdateRows
    // names.
    SCREEN_SESSION_ROWS_NEEDED
};

/**
 * @brief An open console session of a display driver.
 *
 * DeviceId and DriverId name the display device and the IPC handle of its driver.
 * The caller sets them before the open.
 * Reference is the reference of the session, from the answer of open.
 * Handle is the session handle. The driver ends the session when it is closed,
 * also by the end of syslogd.
 * StrideAlignment is what the stride of an image must be a multiple of, in bytes.
 * Rows tells whether the changed rows of a shown image must be named.
 * LastCreationId is the ID of the last image that was asked for. IDs grow.
 * Link tells whether the driver still answers.
 */
typedef struct ScreenSession {
    uuid_t                       DeviceId;
    uuid_t                       DriverId;
    struct ctt_displaysessionref Reference;
    OSHandle_t                   Handle;
    uint32_t                     StrideAlignment;
    enum ScreenSessionRows       Rows;
    uint64_t                     LastCreationId;
    enum ScreenSessionLink       Link;
} ScreenSession_t;

/**
 * @brief Opens a console session: asks for the events of the driver, reads what
 * the device needs, opens the session and imports its handle. A session whose
 * handle cannot be imported is closed again. Needs the display-console capability.
 *
 * @return OS_EOK, the answer of the driver, OS_EPROTOCOL when a call failed, or
 *         the error of the import. No session is open after a failure.
 */
__EXTERN oserr_t
ScreenSessionOpen(
    _InOut_ ScreenSession_t* session);

/**
 * @brief Closes the session and its handle. The driver frees the images of the
 * session. When the driver does not answer, the end of the handle still ends the
 * session once the driver runs again.
 */
__EXTERN void
ScreenSessionClose(
    _InOut_ ScreenSession_t* session);

/**
 * @brief Reads the output (get_output).
 *
 * @return OS_EOK, the answer of the driver, or OS_EPROTOCOL when the call failed. Link
 *         tells a failed call from an answer.
 */
__EXTERN oserr_t
ScreenSessionGetOutput(
    _InOut_ ScreenSession_t*              session,
    _Out_ struct ctt_displayoutputinfo* infoOut);

/**
 * @brief Reads one mode of the output (get_mode).
 *
 * @return As ScreenSessionGetOutput. OS_ENOENT when the list of modes is shorter
 *         by now.
 */
__EXTERN oserr_t
ScreenSessionGetMode(
    _InOut_ ScreenSession_t*        session,
    _In_  uint32_t                index,
    _Out_ struct ctt_displaymode* modeOut);

/**
 * @brief Makes an image and maps it for reading and writing (create_image).
 *
 * @param description What to make.
 * @param imageOut Receives the reference of the image.
 * @param mappingOut Receives the attachment of its memory, mapped as a whole.
 *        SHMBuffer gives the address. Release it with SHMRelease.
 * @return OS_EOK, the answer of the driver, OS_EPROTOCOL when the call failed or
 *         the memory is smaller than the image, or the error of the mapping. An
 *         image that cannot be mapped is given back.
 */
__EXTERN oserr_t
ScreenSessionCreateImage(
    _InOut_ ScreenSession_t*                          session,
    _In_    const struct ctt_displayimagedescription* description,
    _Out_   struct ctt_displayobjectref*              imageOut,
    _Out_   OSHandle_t*                               mappingOut);

/**
 * @brief Gives an image back (release_image). Its mapping must be released before,
 * as the driver can only use the memory again when nobody has it mapped.
 *
 * @return As ScreenSessionGetOutput.
 */
__EXTERN oserr_t
ScreenSessionReleaseImage(
    _InOut_ ScreenSession_t*                   session,
    _In_ const struct ctt_displayobjectref* image);

/**
 * @brief Makes an image the picture of the console in a mode (apply_state). The
 * driver shows it while no program shows a picture.
 *
 * @param mode Index of the mode. The image must have its size.
 * @param listNumber Number of the list the mode was read from.
 * @return As ScreenSessionGetOutput. OS_ENOENT when the output has another list of
 *         modes by now.
 */
__EXTERN oserr_t
ScreenSessionApply(
    _InOut_ ScreenSession_t*                   session,
    _In_ uint32_t                           mode,
    _In_ uint32_t                           listNumber,
    _In_ const struct ctt_displayobjectref* image);

/**
 * @brief Names the rows of a shown image that were drawn (update_rows). It has no
 * answer, and the send never waits. Any job may call it, also while another one uses
 * the session, so it takes the names of the driver and the session and no
 * ScreenSession_t. A failure says nothing about the session.
 *
 * @param driverId IPC handle of the driver.
 * @param session Reference of the session.
 * @param rowCount Not zero. The rows must lie inside the image.
 * @return OS_EOK, or OS_EPROTOCOL when the call could not be sent, with errno set.
 *         The caller logs that.
 */
__EXTERN oserr_t
ScreenSessionUpdateRows(
    _In_ uuid_t                              driverId,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint32_t                            firstRow,
    _In_ uint32_t                            rowCount);

#endif //!__SYSLOGD_SCREEN_SESSION_H__
