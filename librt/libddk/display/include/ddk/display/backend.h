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
 * Display backend
 * - The calls display-common makes into the hardware side of a display
 *   module, and the callbacks a module supplies for control and events.
 * - The hardware side reports back through DisplayServiceListTaken,
 *   DisplayServiceOutputStopped and DisplayServiceOutputChanged
 *   (display/service.h).
 * - A module that can wait on rendering also supplies render source calls
 *   (struct DisplayRenderSourceOps), and reports through
 *   DisplayServiceRenderSourceDone and DisplayServiceRenderProgress.
 * - Every module supplies the session handle calls (struct
 *   DisplaySessionHandleOps), and reports a closed handle through
 *   DisplayServiceSessionHandleClosed.
 */

#ifndef __DISPLAY_BACKEND_H__
#define __DISPLAY_BACKEND_H__

#include <ddk/display/types.h>

/**
 * What one list of an output shows.
 * ModeIndex: Index of the mode in the modes of the output.
 * Storage: The backend's storage object of the image (DisplayImageStorage).
 * Description: Format and placement of the pixels. display-common has checked
 *              it against the device limits and the storage size.
 */
struct DisplayScanout {
    uint32_t                              ModeIndex;
    void*                                 Storage;
    const struct DisplayImageDescription* Description;
};

/**
 * What the hardware cursor plane shows on one output.
 * Storage: The backend's storage object of the cursor image.
 * Description: Checked description of the 64x64 ARGB8888 linear image.
 * X, Y: Position on the output in pixels.
 * HotX, HotY: Cursor hotspot offset in pixels, below 64.
 */
struct DisplayCursor {
    void*                                 Storage;
    const struct DisplayImageDescription* Description;
    int32_t                               X;
    int32_t                               Y;
    uint32_t                              HotX;
    uint32_t                              HotY;
};

/**
 * Backend calls. They run with the module lock held, as display-common does
 * (display/protocol.h). They may sleep, but they must not take that lock, must
 * not wait for another request of the display contract, and must not call back
 * into display-common. The one call back that is allowed is
 * DisplayServiceOutputStopped from a failing Apply.
 *
 * DescribeOutput and DescribeMode answer from state the backend keeps. They
 * never touch the hardware, because check_state uses them. The list of modes
 * may only change between two calls into display-common, and it then gets
 * another ListNumber.
 *
 * CreateImage makes storage of at least size bytes that the scaler can read,
 * and a grant token for it that only receiver may attach. On failure it
 * leaves nothing behind. DestroyImage revokes the token and frees the storage.
 * display-common calls it only when scanout no longer reads the storage and
 * the shared token of the image is revoked. Failure keeps the storage valid,
 * and display-common calls it again later.
 *
 * ShareImage makes a second grant token for the whole storage of an image,
 * for reading and writing, that any process can attach (receiver Any, during
 * bring-up). display-common keeps the token and calls ShareImage at most once
 * for each image until UnshareImage of that token succeeded. On failure it
 * leaves nothing behind and tokenOut unchanged. UnshareImage revokes that
 * token. Attachments made before stay valid. Failure keeps the token valid,
 * and display-common calls UnshareImage again later.
 *
 * Apply gives the hardware a new list for the output: the scanout, or nothing
 * when scanout is NULL (the output is turned off). A scanout with another mode
 * than the output has changes the mode. Present gives the hardware a new list
 * that shows another image in the mode the output already has. The ModeIndex of
 * that scanout can belong to a list of modes that is gone, so Present must not
 * use it.
 *
 * Success means the list was given to the hardware. Failure means that the new
 * list is not used, and that the hardware may still read the list it had. There
 * is one exception: when Apply stopped the output for a new mode and could not
 * start it again, no list is left. The backend then calls
 * DisplayServiceOutputStopped before Apply returns the error.
 * After a success the backend reports later through
 * DisplayServiceListTaken that the hardware took the list with this sequence.
 * Until then the hardware may still read the images of earlier lists.
 *
 * UpdateRows is for a backend that copies an image to the screen, and NULL for
 * every other one. The console session changed the rows from firstRow on in the
 * image of the list that the hardware took last on the output. The backend
 * copies them to the screen, now or later. display-common has checked that this
 * list shows an image of the console session, that rowCount is not zero, and
 * that the rows lie inside the image. The call sets the bit
 * DISPLAY_FEATURE_UPDATE_ROWS. It cannot fail, as its request has no answer.
 *
 * SetCursor and MoveCursor are optional and must be both NULL or both set. When
 * set, display-common sets DISPLAY_FEATURE_CURSOR. SetCursor shows cursor on
 * output, or hides the cursor when cursor is NULL. MoveCursor moves the active
 * cursor on output to (x, y).
 */
struct DisplayBackendOps {
    oserr_t (*DescribeOutput)(
        _In_  void*                     device,
        _In_  uint32_t                  output,
        _Out_ struct DisplayOutputInfo* infoOut);
    oserr_t (*DescribeMode)(
        _In_  void*               device,
        _In_  uint32_t            output,
        _In_  uint32_t            index,
        _Out_ struct DisplayMode* modeOut);
    oserr_t (*CreateImage)(
        _In_  void*                                 device,
        _In_  const struct DisplayImageDescription* description,
        _In_  uint64_t                              size,
        _In_  uint64_t                              receiver,
        _Out_ struct DisplayImageStorage*           storageOut);
    oserr_t (*DestroyImage)(
        _In_ void*                             device,
        _In_ const struct DisplayImageStorage* storage);
    oserr_t (*ShareImage)(
        _In_  void*                             device,
        _In_  const struct DisplayImageStorage* storage,
        _Out_ GrantToken_t*                     tokenOut);
    oserr_t (*UnshareImage)(
        _In_ void*                             device,
        _In_ const struct DisplayImageStorage* storage,
        _In_ const GrantToken_t*               token);
    oserr_t (*Apply)(
        _In_ void*                        device,
        _In_ uint32_t                     output,
        _In_ const struct DisplayScanout* scanout,
        _In_ uint64_t                     sequence);
    oserr_t (*Present)(
        _In_ void*                        device,
        _In_ uint32_t                     output,
        _In_ const struct DisplayScanout* scanout,
        _In_ uint64_t                     sequence);
    void (*UpdateRows)(
        _In_ void*    device,
        _In_ uint32_t output,
        _In_ uint32_t firstRow,
        _In_ uint32_t rowCount);
    oserr_t (*SetCursor)(
        _In_ void*                       device,
        _In_ uint32_t                    output,
        _In_ const struct DisplayCursor* cursor);
    oserr_t (*MoveCursor)(
        _In_ void*    device,
        _In_ uint32_t output,
        _In_ int32_t  x,
        _In_ int32_t  y);
};

/**
 * What a module needs to start an attach (attach_render_source in
 * display.gr).
 * Image: The image. The module passes it back to
 *        DisplayServiceRenderSourceDone.
 * GraphicsDeviceId: The graphics device whose session imported the image.
 * SharedToken: The shared token of the image (share_image), which the
 *              graphics service compares in open_progress.
 */
struct DisplayRenderSourceRequest {
    struct DisplayImageKey Image;
    uuid_t                 GraphicsDeviceId;
    GrantToken_t           SharedToken;
};

/**
 * Render source calls. Optional: a backend without them has no bit
 * DISPLAY_FEATURE_RENDER_WAIT, and attach_render_source and present_rendered
 * answer OS_ENOTSUPPORTED. When given, every member must be set. They run with
 * the module lock held, as the backend calls do, and must not wait.
 *
 * Attach records the request and returns. It must not wait for the graphics
 * service: the module does that work without the module lock, and then takes the
 * lock and reports the result with DisplayServiceRenderSourceDone. On failure
 * nothing is recorded and no report follows. display-common calls it at most
 * once for each image while an attach runs.
 *
 * Read gives the current values of a render source the module reported.
 * It reads memory the module mapped and makes no call that waits.
 *
 * Destroy ends a render source: the module unmaps the record and frees what
 * it holds for it. display-common forgets the source either way, so the
 * module logs a failure itself. display-common calls it once for each
 * source, when the image's storage is freed, or at once for a report about
 * an image that is gone.
 *
 * PresentHeld tells the module that present_rendered held a present. No
 * other call follows it until the module's worker calls
 * DisplayServiceRenderProgress, so the module wakes its worker, and the
 * first check of the present comes within one period of the worker.
 * display-common calls it once for each held present, after the present was
 * stored. It must not wait.
 */
struct DisplayRenderSourceOps {
    oserr_t (*Attach)(
        _In_ void*                                    device,
        _In_ const struct DisplayRenderSourceRequest* request);
    void (*Read)(
        _In_  void*                         device,
        _In_  void*                         source,
        _Out_ struct DisplayRenderProgress* progressOut);
    void (*Destroy)(
        _In_ void* device,
        _In_ void* source);
    void (*PresentHeld)(
        _In_ void* device);
};

/**
 * The backend calls and the device state they receive.
 * RenderSources: NULL for a backend that cannot wait on rendering.
 */
struct DisplayBackend {
    const struct DisplayBackendOps*      Ops;
    const struct DisplayRenderSourceOps* RenderSources;
    void*                                Device;
};

/**
 * Decides whether a caller may open a control session (Check) or the console
 * session (CheckConsole). The module supplies both. They return OS_EOK to allow
 * it, OS_EPERMISSIONS to refuse it, or another error when the check itself
 * failed. The error is the answer to open.
 */
struct DisplayControlCheck {
    oserr_t (*Check)(
        _In_ void*                       context,
        _In_ const struct DisplayCaller* caller);
    oserr_t (*CheckConsole)(
        _In_ void*                       context,
        _In_ const struct DisplayCaller* caller);
    void* Context;
};

/**
 * The session handle of one session (docs/display-session-end-design.md).
 * The module makes a resource with the kernel's handle service calls for each
 * session, and the client holds the only reference to it. When the client
 * closes that reference, or its process ends, the kernel reports the ID of
 * the resource to the module, which calls DisplayServiceSessionHandleClosed.
 * ResourceId: The ID of the resource. The kernel never gives it to another
 *             resource.
 * Token: The single-use grant token of the resource for the client, sent in
 *        the reply of open. Its ControlHandleID names it for Revoke.
 */
struct DisplaySessionHandle {
    uuid_t       ResourceId;
    GrantToken_t Token;
};

/**
 * Makes and ends session handles. The module supplies them, because
 * display-common makes no OS call itself. Both calls are required. They run
 * with the module lock held, as the backend calls do, and must not wait.
 *
 * Create makes a resource, a single-use token for it that only the security
 * group principal can import, and then closes the module's own first
 * reference. From then on the token holds the resource until the client
 * imports it or the token is revoked. On failure it leaves nothing behind
 * and handleOut unchanged. The error is the answer to open.
 *
 * Revoke revokes the token of a handle when its session ends. A token that
 * was never imported then lets go of the resource, and the kernel reports
 * its ID. A token the client imported is used up: the revoke only frees the
 * token, and the client's reference stays as it is. display-common calls it
 * once for each handle and logs a failure.
 */
struct DisplaySessionHandleOps {
    oserr_t (*Create)(
        _In_  void*                        context,
        _In_  uint64_t                     principal,
        _Out_ struct DisplaySessionHandle* handleOut);
    oserr_t (*Revoke)(
        _In_ void*                              context,
        _In_ const struct DisplaySessionHandle* handle);
    void* Context;
};

/**
 * Sends the events of the contract to one connection. The protocol layer
 * supplies them (DisplayProtocolEvents). They log a failed send themselves,
 * as display-common cannot do anything about it.
 */
struct DisplayEventOps {
    void (*Presented)(
        _In_ uint64_t                       endpoint,
        _In_ uint32_t                       output,
        _In_ const struct DisplayObjectRef* image,
        _In_ uint64_t                       sequence,
        _In_ uint64_t                       time);
    void (*Released)(
        _In_ uint64_t                       endpoint,
        _In_ const struct DisplayObjectRef* image);
    void (*OutputChanged)(
        _In_ uint64_t                endpoint,
        _In_ uint32_t                output,
        _In_ enum DisplayOutputState state);
    void (*RenderSourceReady)(
        _In_ uint64_t                       endpoint,
        _In_ const struct DisplayObjectRef* image,
        _In_ oserr_t                        status);
};

#endif //!__DISPLAY_BACKEND_H__
