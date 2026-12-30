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

#include <ddk/display/service.h>

// Lists an output can have at once: the one the hardware shows, one a client
// gave and the hardware has not taken yet, the list that turns the output off or
// shows the console when the control session ends, and the list that turns the
// output off when the console session ends right after that. apply_state, present
// and present_rendered refuse a second list from a client with OS_EBUSY, and a
// stored console state waits until no list is pending, so no other list is ever
// added. A held present takes the place of the client's list that was not taken
// yet, and it is dropped before the list for the end of the session is added.
#define DISPLAY_OUTPUT_LISTS 4U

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

/**
 * What a session may do, decided at open.
 * ReadOnly: Read the outputs and their modes.
 * Control: Change what the outputs show. One session at a time.
 * Console: Make images and store the console state of an output, which is shown
 *          while no control session shows a picture. One session at a time.
 */
enum DisplaySessionAccess {
    DisplaySessionReadOnly,
    DisplaySessionControl,
    DisplaySessionConsole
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
 * The console state of an output.
 * None: No state is stored.
 * Waiting: A state is stored, and the newest list of the output is not its list.
 *          DisplayConsoleShow gives the list when the console may be shown.
 * Given: The newest list of the output is the list of the stored state.
 * Failed: A state is stored, and the hardware refused its list after the answer
 *         to apply_state was sent. It is tried again when the next control
 *         session ends, and not before, as a start that fails can take long.
 */
enum DisplayConsoleState {
    DisplayConsoleNone,
    DisplayConsoleWaiting,
    DisplayConsoleGiven,
    DisplayConsoleFailed
};

/**
 * What the console session wants an output to show.
 * ListNumber: The number of the list of modes the state was chosen from.
 * List: The list that shows it: its session, its image and its mode. The
 *       sequence and the state of the list are not set. ListNumber and List are
 *       only valid while State is not DisplayConsoleNone.
 */
struct DisplayConsole {
    enum DisplayConsoleState State;
    uint32_t                 ListNumber;
    struct DisplayList       List;
};

/**
 * Whether an output currently shows a hardware cursor image.
 */
enum DisplayCursorSlotState {
    DisplayCursorNone = 0,
    DisplayCursorActive
};

/**
 * The lists of one output, oldest first. ListCount is zero until the service
 * gave the output its first list, and again after the output stopped. The output
 * is off then.
 * LastSequence: The sequence of the newest list. Each new list gets the next.
 * ControlledBy: The control session that decides what the output shows, or NULL.
 *               A session decides from its first apply_state that the hardware
 *               got, off included, or that left the output without a list, until
 *               it ends. The console is not shown meanwhile.
 * Console: The console state of the output.
 * CursorState, CursorSession, CursorImage: The active hardware cursor plane on
 *              this output and the image it keeps alive until hidden or replaced.
 */
struct DisplayOutputSlot {
    struct DisplayList          Lists[DISPLAY_OUTPUT_LISTS];
    uint32_t                    ListCount;
    uint64_t                    LastSequence;
    struct DisplaySessionSlot*  ControlledBy;
    struct DisplayConsole       Console;
    enum DisplayCursorSlotState CursorState;
    struct DisplaySessionSlot*  CursorSession;
    struct DisplayImageSlot*    CursorImage;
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
 * @brief Resolves an open session that may make images and apply states: the
 * control session or the console session.
 * @return OS_EOK, an error of DisplayFindSession, OS_EBUSY for a closing
 *         session or a stopping service, or OS_EPERMISSIONS for a read-only
 *         session.
 */
oserr_t
DisplayFindImageSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut);

/**
 * @brief Resolves an open session that may change what the outputs show.
 * @return OS_EOK, an error of DisplayFindImageSession, or OS_EPERMISSIONS for
 *         any session but the control session.
 */
oserr_t
DisplayFindControlSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut);

/**
 * @brief Ends a session: turns off the outputs that show its images, or gives
 * them back to the console, then releases its images and revokes the token of
 * its session handle.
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
 * @brief Reads the description of an output from the backend after checking the
 * index. Reaches no hardware.
 * @return OS_EOK, OS_ENOENT for an index out of range, or the backend error.
 */
oserr_t
DisplayDescribeOutput(
    _In_  struct DisplayService*    service,
    _In_  uint32_t                  output,
    _Out_ struct DisplayOutputInfo* infoOut);

/**
 * @brief The newest list of an output, or NULL when it has none.
 */
struct DisplayList*
DisplayNewestList(
    _In_ struct DisplayOutputSlot* output);

/**
 * @brief Tells whether an output has a list the hardware has not taken yet.
 * A held present counts too: it takes the place of such a list.
 */
bool
DisplayHasPendingList(
    _In_ const struct DisplayOutputSlot* output);

/**
 * @brief Gives a list to the hardware through Apply, and records it.
 * @param list The list. Its sequence is set here.
 * @return OS_EOK, OS_EBUSY when the output has no room for another list, or
 *         the backend error. Nothing changes on failure, unless the backend
 *         reported the output as stopped (DisplayServiceOutputStopped). The
 *         output has no list then.
 */
oserr_t
DisplayApplyList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ struct DisplayList*    list);

/**
 * @brief The apply_state of the console session. Stores the state, and shows it
 * when the console may be shown now. A state for OFF drops the stored state, and
 * turns the output off when it shows the console.
 * @param list The list of the checked state. Its image is NULL for OFF.
 * @param listNumber The number of the list of modes the state is from.
 * @return OS_EOK, also when the state is only stored. OS_EBUSY for OFF while the
 *         hardware has not taken the list of the console. Otherwise the backend
 *         error: the state is not stored, and the one before stays when the
 *         output still has a list.
 */
oserr_t
DisplayConsoleApply(
    _In_ struct DisplayService*           service,
    _In_ const struct DisplaySessionSlot* session,
    _In_ uint32_t                         output,
    _In_ const struct DisplayList*        list,
    _In_ uint32_t                         listNumber);

/**
 * @brief Tells whether the console must be put on an output: a state is stored
 * that the output does not show, its session is open, and no control session
 * decides what the output shows. The one rule of when the console is shown.
 */
bool
DisplayConsoleIsDue(
    _In_ const struct DisplayOutputSlot* output);

/**
 * @brief Gives the hardware the list of the stored console state. The caller
 * checked DisplayConsoleIsDue. A state from an older list of modes is dropped.
 * @return OS_EOK. OS_ENOENT for a dropped state. OS_EBUSY when the backend takes
 *         no list yet, and the state then waits. Otherwise the backend error, and
 *         the state has failed.
 */
oserr_t
DisplayConsoleGive(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output);

/**
 * @brief Puts the console on an output when it is due and no list is pending.
 * While a list is pending, the state waits for the next DisplayServiceCollect.
 * @return OS_EOK when nothing was to be done, otherwise as DisplayConsoleGive.
 */
oserr_t
DisplayConsoleShow(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output);

/**
 * @brief Notes that the newest list of an output is no longer that of the
 * console, because another list came or the output stopped. The stored state
 * waits then.
 */
void
DisplayConsoleOffScreen(
    _In_ struct DisplayOutputSlot* output);

/**
 * @brief Notes that a session ends. When it is the control session that decided
 * what the output shows, the console may be shown again, also a state whose list
 * the hardware refused before. Makes no backend call.
 */
void
DisplayConsoleControlEnds(
    _In_ struct DisplayOutputSlot*        output,
    _In_ const struct DisplaySessionSlot* session);

/**
 * @brief Drops every console state that shows the image, because the client
 * released it or its session ended. An output that shows it keeps it until its
 * next list.
 */
void
DisplayConsoleForgetImage(
    _In_ struct DisplayService*         service,
    _In_ const struct DisplayImageSlot* image);

/**
 * @brief Ends what a session does with the outputs. Drops its held presents
 * first. Every output whose newest list shows an image of the session then gets
 * the list of the console, when one is due, or a list that turns it off. An
 * output that the session had turned off gets the console too.
 * @return OS_EOK or the first backend error. Outputs that got a new list before
 *         the error keep it. Held presents are dropped either way.
 */
oserr_t
DisplayTurnOffSessionOutputs(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session);

/**
 * @brief Hides every hardware cursor that a session currently shows and
 * releases its image use.
 * @return OS_EOK or the first backend error. Cursors hidden before an error
 *         stay hidden.
 */
oserr_t
DisplayClearSessionCursors(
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
 * share: the output, the image, no list of the output waiting, a picture of the
 * same session on the output, and an image that fits the mode the output shows.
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
