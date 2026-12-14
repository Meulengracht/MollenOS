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
 * Display service, private state
 * - The tables of sessions, images and outputs, and the calls the source
 *   files of display-common make into each other.
 */

#ifndef __DISPLAY_PRIVATE_H__
#define __DISPLAY_PRIVATE_H__

#include <display/service.h>

// Lists an output can have at once: the one the hardware shows, one a client
// gave and the hardware has not taken yet, and the list that turns the output
// off when the control session ends. apply_state and present refuse a second
// list from a client with OS_EBUSY, so no other list is ever added.
#define DISPLAY_OUTPUT_LISTS 3U

enum DisplayServiceState {
    DisplayServiceRunning,
    // DisplayServiceDestroy was called. No session can be opened.
    DisplayServiceStopping
};

/**
 * Free: The slot holds nothing.
 * Open: The client uses the session.
 * Closing: A close or disconnect could not turn an output off. Only close
 *          resolves the reference. DisplayServiceCollect retries.
 * Draining: The session ended, but images of it still have storage, because
 *           scanout reads them or the backend could not free them. The
 *           reference no longer resolves, and the slot is not reused.
 */
enum DisplaySessionState {
    DisplaySessionStateFree,
    DisplaySessionStateOpen,
    DisplaySessionStateClosing,
    DisplaySessionStateDraining
};

/** What a session may do, decided at open. */
enum DisplaySessionAccess {
    DisplaySessionReadOnly,
    DisplaySessionControl
};

/**
 * Free: The slot holds nothing.
 * Held: The client holds the reference.
 * Released: The client released the reference, or its session ended. The
 *           storage stays until scanout no longer reads it and the backend
 *           freed it.
 */
enum DisplayImageState {
    DisplayImageFree,
    DisplayImageHeld,
    DisplayImageReleased
};

/**
 * One image.
 * CreationId: The ID of the create that made it, for repeated creates.
 * ScanoutUses: Lists of any output that show the image and that the hardware
 *              may still read. The storage is freed only at zero.
 */
struct DisplayImageSlot {
    enum DisplayImageState         State;
    uint64_t                       Generation;
    uint64_t                       CreationId;
    struct DisplayImageDescription Description;
    struct DisplayImageStorage     Storage;
    uint32_t                       ScanoutUses;
};

/**
 * The last present of a session, for a repeated request.
 * RequestId: Zero until the session presented something.
 */
struct DisplayPresentRecord {
    uint64_t                RequestId;
    uint32_t                Output;
    struct DisplayObjectRef Image;
};

/**
 * One session. All tables are allocated with the service.
 * Images: MaxImagesPerSession entries of the service's image storage.
 * ImageCount: Entries that are not free.
 * LastCreationId: The largest creation ID of a successful create.
 */
struct DisplaySessionSlot {
    enum DisplaySessionState    State;
    enum DisplaySessionAccess   Access;
    uint64_t                    Generation;
    struct DisplayCaller        Caller;
    uint64_t                    LastCreationId;
    struct DisplayPresentRecord LastPresent;
    struct DisplayImageSlot*    Images;
    uint32_t                    ImageCount;
};

/**
 * Pending: Given to the hardware, not taken yet.
 * Active: The hardware took it. It is the oldest list of the output.
 */
enum DisplayListState {
    DisplayListPending,
    DisplayListActive
};

/**
 * One list given to the hardware.
 * Session and Image: The image the list shows, and its session. Both are
 *                    NULL for a list that turns the output off.
 * ModeIndex and Mode: The mode of the list. Zero for a list that turns the
 *                     output off.
 */
struct DisplayList {
    enum DisplayListState      State;
    uint64_t                   Sequence;
    struct DisplaySessionSlot* Session;
    struct DisplayImageSlot*   Image;
    uint32_t                   ModeIndex;
    struct DisplayMode         Mode;
};

/**
 * The lists of one output, oldest first. ListCount is zero until the service
 * gave the output its first list: until then it shows what the firmware set.
 * LastSequence: The sequence of the newest list. Each new list gets the next.
 */
struct DisplayOutputSlot {
    struct DisplayList Lists[DISPLAY_OUTPUT_LISTS];
    uint32_t           ListCount;
    uint64_t           LastSequence;
};

/**
 * One display device.
 * NextObjectGeneration: The generation of the next image. Shared by all
 *                       sessions, so references of two sessions differ.
 *                       Zero after the last value, which stops new images.
 */
struct DisplayService {
    enum DisplayServiceState   State;
    struct DisplayDeviceInfo   Info;
    struct DisplayBackend      Backend;
    struct DisplayControlCheck Control;
    struct DisplayEventOps     Events;
    struct DisplaySessionSlot* Sessions;
    struct DisplayImageSlot*   ImageStorage;
    struct DisplayOutputSlot*  Outputs;
    uint64_t                   NextObjectGeneration;
};

/**
 * @brief Resolves an open or closing session after checking the caller.
 * @return OS_EOK, OS_EPERMISSIONS for another caller or a zero principal,
 *         or OS_ENOENT for a stale or bad reference.
 */
oserr_t
DisplayFindSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut);

/**
 * @brief Resolves an open session that may change what the outputs show.
 * @return OS_EOK, an error of DisplayFindSession, OS_EBUSY for a closing
 *         session or a stopping service, or OS_EPERMISSIONS for a read-only
 *         session.
 */
oserr_t
DisplayFindControlSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut);

/**
 * @brief Ends a session: turns off the outputs that show its images, then
 * releases its images.
 * @return OS_EOK, or the backend error of turning an output off. The
 *         session is closing then, and nothing else changed.
 */
oserr_t
DisplayCloseSessionSlot(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session);

/**
 * @brief Resolves a held image of a session.
 * @return OS_EOK or OS_ENOENT.
 */
oserr_t
DisplayFindImage(
    _In_  struct DisplayService*         service,
    _In_  struct DisplaySessionSlot*     session,
    _In_  const struct DisplayObjectRef* reference,
    _Out_ struct DisplayImageSlot**      imageOut);

/**
 * @brief Builds the reference of an image slot.
 */
void
DisplayImageReference(
    _In_  struct DisplaySessionSlot*     session,
    _In_  const struct DisplayImageSlot* image,
    _Out_ struct DisplayObjectRef*       referenceOut);

/**
 * @brief Checks a description against the device limits.
 * @param bytesOut Receives Offset plus Stride times Height on success.
 * @return OS_EOK, OS_ENOTSUPPORTED for a format or layout the device does not
 *         have, or OS_EINVALPARAMS for sizes it does not accept.
 */
oserr_t
DisplayCheckDescription(
    _In_  const struct DisplayService*          service,
    _In_  const struct DisplayImageDescription* description,
    _Out_ uint64_t*                             bytesOut);

/**
 * @brief Checks that an image can be shown: its description passes
 * DisplayCheckDescription, it fits its storage, and its size is the size of
 * the mode.
 * @return OS_EOK, an error of DisplayCheckDescription, or OS_EINVALPARAMS.
 */
oserr_t
DisplayCheckImageForMode(
    _In_ const struct DisplayService*   service,
    _In_ const struct DisplayImageSlot* image,
    _In_ const struct DisplayMode*      mode);

/**
 * @brief Drops the client's reference of an image. Frees the storage when
 * scanout does not read it. A failed free is logged and left for
 * DisplayServiceCollect.
 */
void
DisplayReleaseImageSlot(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session,
    _In_ struct DisplayImageSlot*   image);

/**
 * @brief Counts a list that shows the image.
 */
void
DisplayImageUseBegin(
    _In_ struct DisplayImageSlot* image);

/**
 * @brief Ends the count of a list that showed the image. At zero, sends
 * released to a held image of an open session, or frees a released image.
 */
void
DisplayImageUseEnd(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session,
    _In_ struct DisplayImageSlot*   image);

/**
 * @brief Frees the storage of released images that scanout no longer reads,
 * and frees a draining session whose images are all gone.
 * @return OS_EOK or the first error of the backend.
 */
oserr_t
DisplayCollectImages(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session);

/**
 * @brief Gives the hardware a list that turns off every output whose newest
 * list shows an image of the session.
 * @return OS_EOK or the first backend error. Outputs turned off before the
 *         error keep their new list.
 */
oserr_t
DisplayTurnOffSessionOutputs(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session);

#endif //!__DISPLAY_PRIVATE_H__
