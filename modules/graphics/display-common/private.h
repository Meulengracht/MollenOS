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
// off when the control session ends. apply_state, present and
// present_rendered refuse a second list from a client with OS_EBUSY, so no
// other list is ever added. A held present takes the place of the client's
// list that was not taken yet, and it is dropped before the list that turns
// the output off is added.
#define DISPLAY_OUTPUT_LISTS 3U

enum DisplayServiceState {
    DisplayServiceRunning,
    // DisplayServiceDestroy was called. No session can be opened.
    DisplayServiceStopping
};

/**
 * Free: The slot holds nothing.
 * Open: The client uses the session.
 * Closing: A close, a disconnect or a closed session handle could not turn
 *          an output off. Only close resolves the reference.
 *          DisplayServiceCollect retries.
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
 * Whether an image has a shared token (share_image).
 * DisplayImageNotShared: No shared token exists.
 * DisplayImageShared: The backend made the token, and any process can attach
 *                     it until UnshareImage succeeds. The storage is not
 *                     freed meanwhile.
 */
enum DisplayImageShareState {
    DisplayImageNotShared,
    DisplayImageShared
};

/**
 * The render source of an image (attach_render_source).
 * DisplayRenderSourceNone: No attach was asked for.
 * DisplayRenderSourceAttaching: The backend's Attach succeeded, and the
 *                               module has not reported the result yet.
 * DisplayRenderSourceReady: The module reported a source. present_rendered
 *                           reads it.
 * DisplayRenderSourceFailed: The attach failed, or the source reported
 *                            another session generation. A new attach may
 *                            start.
 */
enum DisplayRenderSourceState {
    DisplayRenderSourceNone,
    DisplayRenderSourceAttaching,
    DisplayRenderSourceReady,
    DisplayRenderSourceFailed
};

/**
 * Whether the image's one warning of a present shown before its jobs ended
 * was logged (the deadline rule, R7 of the render wait design).
 */
enum DisplayRenderWarning {
    DisplayRenderNotWarned,
    DisplayRenderWarned
};

/**
 * The render source of one image.
 * GraphicsDeviceId: The device of the attach. A repeat must name the same.
 * Source: The module's source while State is Ready, otherwise NULL.
 * SessionGeneration: The importing session's generation the module reported.
 *                    Every reading must report the same.
 */
struct DisplayRenderSource {
    enum DisplayRenderSourceState State;
    uuid_t                        GraphicsDeviceId;
    void*                         Source;
    uint64_t                      SessionGeneration;
    enum DisplayRenderWarning     Warning;
};

/**
 * One image.
 * CreationId: The ID of the create that made it, for repeated creates.
 * ScanoutUses: Lists of any output that show the image or are held to show
 *              it, and that the hardware may still read. The storage is
 *              freed only at zero.
 * Share, SharedToken: The shared token of the image and whether it exists. A
 *                     repeated share_image answers with the same token, and
 *                     release revokes it.
 * Render: The render source. It ends when the storage is freed, because a
 *         held present of a released image still reads it.
 */
struct DisplayImageSlot {
    enum DisplayImageState         State;
    uint64_t                       Generation;
    uint64_t                       CreationId;
    struct DisplayImageDescription Description;
    struct DisplayImageStorage     Storage;
    uint32_t                       ScanoutUses;
    enum DisplayImageShareState    Share;
    GrantToken_t                   SharedToken;
    struct DisplayRenderSource     Render;
};

/**
 * The last present of a session, for a repeated request. present and
 * present_rendered share it.
 * RequestId: Zero until the session presented something.
 * RenderPoint: The render point of present_rendered, zero for present.
 */
struct DisplayPresentRecord {
    uint64_t                RequestId;
    uint32_t                Output;
    struct DisplayObjectRef Image;
    uint64_t                RenderPoint;
};

/**
 * One session. All tables are allocated with the service.
 * Version: The contract version the client named in open.
 * Images: MaxImagesPerSession entries of the service's image storage.
 * ImageCount: Entries that are not free.
 * LastCreationId: The largest creation ID of a successful create.
 * Handle: The session handle the module made at open. A repeated open
 *         answers with its token, and a closed handle names the session by
 *         its resource ID. Its token is revoked when the session ends. Only
 *         an open or closing session has a handle, so the slot's state tells
 *         whether Handle is valid.
 */
struct DisplaySessionSlot {
    enum DisplaySessionState    State;
    enum DisplaySessionAccess   Access;
    uint32_t                    Version;
    uint64_t                    Generation;
    struct DisplayCaller        Caller;
    struct DisplaySessionHandle Handle;
    uint64_t                    LastCreationId;
    struct DisplayPresentRecord LastPresent;
    struct DisplayImageSlot*    Images;
    uint32_t                    ImageCount;
};

/**
 * WaitingRender: A held present. The backend does not have it yet, and it
 *                has no sequence yet. It is always the newest list of its
 *                output.
 * Pending: Given to the hardware, not taken yet.
 * Active: The hardware took it. It is the oldest list of the output.
 */
enum DisplayListState {
    DisplayListWaitingRender,
    DisplayListPending,
    DisplayListActive
};

/**
 * One list of an output.
 * Sequence: Zero while the list is held. Set when the backend gets it.
 * Session and Image: The image the list shows, and its session. Both are
 *                    NULL for a list that turns the output off.
 * ModeIndex and Mode: The mode of the list. Zero for a list that turns the
 *                     output off.
 * RenderPoint: For a held list, the request ID of the graphics job it waits
 *              for. Zero otherwise.
 * Deadline: For a held list, the time after which it is shown anyway. Zero
 *           until DisplayServiceRenderProgress first saw the list.
 * Changes: For a held list, the Changes value of the last reading of the
 *          image's render source.
 */
struct DisplayList {
    enum DisplayListState      State;
    uint64_t                   Sequence;
    struct DisplaySessionSlot* Session;
    struct DisplayImageSlot*   Image;
    uint32_t                   ModeIndex;
    struct DisplayMode         Mode;
    uint64_t                   RenderPoint;
    uint64_t                   Deadline;
    uint32_t                   Changes;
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
    enum DisplayServiceState       State;
    struct DisplayDeviceInfo       Info;
    struct DisplayBackend          Backend;
    struct DisplayControlCheck     Control;
    struct DisplaySessionHandleOps SessionHandles;
    struct DisplayEventOps         Events;
    struct DisplaySessionSlot*     Sessions;
    struct DisplayImageSlot*       ImageStorage;
    struct DisplayOutputSlot*      Outputs;
    uint64_t                       NextObjectGeneration;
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
 * releases its images and revokes the token of its session handle.
 * @return OS_EOK, or the backend error of turning an output off. The
 *         session is closing then, and nothing else changed. A failed
 *         revoke is logged, and the session ends all the same.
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
 * @brief Drops the client's reference of an image. Revokes its shared token,
 * and frees the storage when scanout does not read it. A failed revoke or
 * free is logged and left for DisplayServiceCollect.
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
 * @brief Revokes the shared tokens of released images where an earlier
 * revoke failed, frees the storage of released images that scanout no
 * longer reads, and frees a draining session whose images are all gone.
 * @return OS_EOK or the first error of the backend.
 */
oserr_t
DisplayCollectImages(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session);

/**
 * @brief Drops the held presents of the session first, then gives the
 * hardware a list that turns off every output whose newest list shows an
 * image of the session.
 * @return OS_EOK or the first backend error. Outputs turned off before the
 *         error keep their new list. Held presents are dropped either way.
 */
oserr_t
DisplayTurnOffSessionOutputs(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session);

/**
 * @brief Answers a present whose request ID is not above the last one of
 * the session. present and present_rendered share it.
 * @return OS_EOK for a repeat of the last present, OS_EPROTOCOL for a repeat
 *         with other values, or OS_ENOENT for an older ID.
 */
oserr_t
DisplayRepeatPresent(
    _In_ const struct DisplaySessionSlot* session,
    _In_ uint32_t                         output,
    _In_ const struct DisplayObjectRef*   image,
    _In_ uint64_t                         requestId,
    _In_ uint64_t                         renderPoint);

/**
 * @brief The checks of a new present that present and present_rendered
 * share: the output, the image, no list of the output waiting, and an image
 * that fits the mode the output shows.
 * @param listOut Receives the list that shows the image in that mode. Its
 *                state, sequence and render fields are not set.
 * @return OS_EOK or an error as present in display.gr.
 */
oserr_t
DisplayPresentCheck(
    _In_  struct DisplayService*         service,
    _In_  struct DisplaySessionSlot*     session,
    _In_  uint32_t                       output,
    _In_  const struct DisplayObjectRef* imageRef,
    _Out_ struct DisplayList*            listOut);

/**
 * @brief Gives a checked list to the backend's Present, records it as the
 * newest of the output, and records the present in the session.
 * @return OS_EOK or the backend error (logged). Nothing changes on failure.
 */
oserr_t
DisplayPresentGive(
    _In_ struct DisplayService*         service,
    _In_ uint32_t                       output,
    _In_ struct DisplayList*            list,
    _In_ const struct DisplayObjectRef* imageRef,
    _In_ uint64_t                       requestId,
    _In_ uint64_t                       renderPoint);

/**
 * @brief Records a checked list as a held present of the output, and the
 * present in the session. The image counts one more use at once.
 */
void
DisplayPresentHold(
    _In_ struct DisplayService*         service,
    _In_ uint32_t                       output,
    _In_ const struct DisplayList*      list,
    _In_ const struct DisplayObjectRef* imageRef,
    _In_ uint64_t                       requestId,
    _In_ uint64_t                       renderPoint,
    _In_ uint32_t                       changes);

/**
 * @brief The held present of an output, or NULL when it has none.
 */
struct DisplayList*
DisplayHeldList(
    _In_ struct DisplayOutputSlot* output);

/**
 * @brief Gives the held present of an output to the backend's Present with
 * the next sequence. A present the backend refuses is dropped as in
 * DisplayDropHeldList.
 * @return OS_EOK, or the backend error (logged).
 */
oserr_t
DisplayGiveHeldList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output);

/**
 * @brief Removes the held present of an output and ends its image use. That
 * sends released to an open session when no other list shows the image, or
 * frees the storage of a released image.
 */
void
DisplayDropHeldList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output);

/**
 * @brief Ends the render source of an image that is freed: calls the
 * backend's Destroy for a ready source and clears the state.
 */
void
DisplayRenderSourceEnd(
    _In_ struct DisplayService*   service,
    _In_ struct DisplayImageSlot* image);

#endif //!__DISPLAY_PRIVATE_H__
