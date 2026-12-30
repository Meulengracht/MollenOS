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
 * Display types
 * - The native forms of the values of the display contract
 *   (protocols/contracts/display_types.gr), and the limits of display-common.
 *   The enum values are the same as the wire values.
 */

#ifndef __DISPLAY_TYPES_H__
#define __DISPLAY_TYPES_H__

#include <os/osdefs.h>
#include <os/types/capabilities.h>
#include <os/types/grants.h>

// The versions of the contract that open accepts: every version from
// DISPLAY_FIRST_VERSION to DISPLAY_COMMON_VERSION. get_device reports
// DISPLAY_COMMON_VERSION. Version 2 adds the wait on rendering
// (attach_render_source, present_rendered and render_source_ready).
// Version 3 adds the token of the session handle to the reply of open. The
// reply carries it for every version, so a client must be built with the
// contract of version 3 to read it.
#define DISPLAY_FIRST_VERSION 1U
#define DISPLAY_RENDER_WAIT_VERSION 2U
#define DISPLAY_SESSION_HANDLE_VERSION 3U
#define DISPLAY_COMMON_VERSION 3U

// Bit 0 of DisplayDeviceInfo.Features: the device can wait on rendering.
// display-common sets it when the backend has render source calls
// (struct DisplayRenderSourceOps).
#define DISPLAY_FEATURE_RENDER_WAIT (1ULL << 0)

// Bit 1 of DisplayDeviceInfo.Features: the device shows a copy of an image, and
// the console session names the rows it changes in a shown image (update_rows).
// display-common sets it when the backend has the call UpdateRows
// (struct DisplayBackendOps).
#define DISPLAY_FEATURE_UPDATE_ROWS (1ULL << 1)

// Bit 2 of DisplayDeviceInfo.Features: the device has a hardware cursor plane
// (set_cursor and move_cursor). display-common sets it when the backend has
// SetCursor and MoveCursor (struct DisplayBackendOps).
#define DISPLAY_FEATURE_CURSOR (1ULL << 2)

// Dimensions and byte stride of the hardware cursor image.
#define DISPLAY_CURSOR_WIDTH  64U
#define DISPLAY_CURSOR_HEIGHT 64U
#define DISPLAY_CURSOR_STRIDE (DISPLAY_CURSOR_WIDTH * DISPLAY_BYTES_PER_PIXEL)

// How long a held present waits for rendering, in nanoseconds (Q3 of the
// render wait design). The time counts from the first
// DisplayServiceRenderProgress that sees the present. Vali's V3D backend needs
// two equal readings 500 ms apart to find a hung job and then a reset, so a
// shorter time would show images that a reset was still going to finish.
#define DISPLAY_RENDER_DEADLINE_NS 2000000000ULL

// Upper limits of the tables. A module may configure smaller limits in
// struct DisplayDeviceInfo. All tables are allocated when the service is
// created, so a disconnect never needs memory.
#define DISPLAY_MAX_SESSIONS 16U
#define DISPLAY_MAX_OUTPUTS 4U
#define DISPLAY_MAX_IMAGES 16U

// Flag bit 0 of open: the session may change what the outputs show.
#define DISPLAY_OPEN_CONTROL 1U

// Flag bit 1 of open: the session is the console. Its picture is shown while no
// control session shows one. The two flags cannot be used together.
#define DISPLAY_OPEN_CONSOLE 2U

// Images the console session can have: the one it shows, and a new one of
// another size while the old one is still on the screen.
#define DISPLAY_CONSOLE_IMAGES 2U

// Bit 0 of DisplayMode.Flags: the monitor prefers this mode.
#define DISPLAY_MODE_PREFERRED 1U

// Both formats of version 1 have 4 bytes for each pixel.
#define DISPLAY_BYTES_PER_PIXEL 4U

enum DisplayBackendKind {
    DisplayBackendTest = 1,
    DisplayBackendBcm2711,
    DisplayBackendBcm2712,
    DisplayBackendFirmware,
    DisplayBackendVirtioGpu
};

enum DisplayObjectType {
    DisplayObjectImage = 1
};

enum DisplayFormat {
    DisplayFormatXrgb8888 = 1,
    DisplayFormatArgb8888 = 2
};

// The bit of a format in DisplayDeviceInfo.Formats.
#define DISPLAY_FORMAT_BIT(format) (1U << (uint32_t)(format))

// Every format bit that display-common knows.
#define DISPLAY_KNOWN_FORMATS \
    (DISPLAY_FORMAT_BIT(DisplayFormatXrgb8888) | DISPLAY_FORMAT_BIT(DisplayFormatArgb8888))

enum DisplayLayout {
    DisplayLayoutLinear = 1
};

enum DisplayOutputState {
    DisplayOutputConnected = 1,
    DisplayOutputDisconnected,
    DisplayOutputUnknown
};

enum DisplayStateKind {
    DisplayStateOff = 1,
    DisplayStateImage
};

enum DisplayCursorKind {
    DisplayCursorOff = 1,
    DisplayCursorImage
};

/**
 * The identity of a caller. The receiving transport supplies it, it is never
 * read from a message.
 * Principal: The security group of the caller. Never zero.
 * Endpoint: The connection that replies and events go to.
 * Capabilities: The capabilities of the sender's process, as the kernel
 *               reported them with the message (os/types/capabilities.h).
 */
struct DisplayCaller {
    uint64_t       Principal;
    uint64_t       Endpoint;
    Capabilities_t Capabilities;
};

/** Names one session slot. Generation changes each time the slot is used. */
struct DisplaySessionRef {
    uint64_t DeviceGeneration;
    uint32_t Slot;
    uint64_t Generation;
};

/** Names one object of a session. Slot, generation and type must all match. */
struct DisplayObjectRef {
    uint32_t Slot;
    uint64_t Generation;
    uint32_t Type;
};

/**
 * The identity and limits of one display device, as the module configures
 * them. See DisplayDeviceInfo in display_types.gr for each field.
 * DeviceId and DeviceGeneration are never zero. DeviceGeneration must differ
 * for each service the module creates in one boot.
 * Features: Zero in the info a module passes to DisplayServiceCreate.
 *           display-common sets the bits from the backend it was given
 *           (DISPLAY_FEATURE_RENDER_WAIT and DISPLAY_FEATURE_UPDATE_ROWS).
 */
struct DisplayDeviceInfo {
    uuid_t                  DeviceId;
    uint64_t                DeviceGeneration;
    enum DisplayBackendKind Backend;
    uint64_t                Features;
    uint32_t                MaxSessions;
    uint32_t                OutputCount;
    uint32_t                MaxImagesPerSession;
    uint64_t                MaxImageBytes;
    uint32_t                Formats;
    uint32_t                StrideAlignment;
};

/**
 * One output. Modes have the indexes 0 to ModeCount - 1.
 * ListNumber: The number of the list of modes. The backend gives every new list
 *             another number, and never zero.
 */
struct DisplayOutputInfo {
    enum DisplayOutputState State;
    uint32_t                ModeCount;
    uint32_t                ListNumber;
};

/**
 * One mode of an output. RefreshRate is in millihertz. Flags is zero or
 * DISPLAY_MODE_PREFERRED.
 */
struct DisplayMode {
    uint32_t Width;
    uint32_t Height;
    uint32_t RefreshRate;
    uint32_t Flags;
};

/**
 * The format and placement of the pixels of an image.
 * Stride: Bytes from the start of one row to the start of the next.
 * Offset: Bytes from the start of the storage to the first pixel.
 */
struct DisplayImageDescription {
    enum DisplayFormat Format;
    enum DisplayLayout Layout;
    uint32_t           Width;
    uint32_t           Height;
    uint32_t           Stride;
    uint64_t           Offset;
};

/**
 * What an output should show. For DisplayStateOff, Mode, ListNumber and Image
 * are zero. For DisplayStateImage, Mode is an index into the modes of the
 * output, and ListNumber is the number of the list the index belongs to.
 */
struct DisplayState {
    enum DisplayStateKind   Kind;
    uint32_t                Mode;
    uint32_t                ListNumber;
    struct DisplayObjectRef Image;
};

/**
 * What the hardware cursor plane of an output should show. For DisplayCursorOff,
 * Image, X, Y, HotX and HotY must be zero. For DisplayCursorImage, Image must
 * be a 64x64 linear ARGB8888 image with stride 256 and offset 0, and HotX/HotY
 * must be below 64.
 */
struct DisplayCursorState {
    enum DisplayCursorKind  Kind;
    struct DisplayObjectRef Image;
    int32_t                 X;
    int32_t                 Y;
    uint32_t                HotX;
    uint32_t                HotY;
};

/**
 * The storage of one image, made by the backend.
 * Storage: The backend's own object. display-common only passes it back.
 * Token: Grant token for the whole storage, for the client.
 * Size: Bytes of storage. At least the size the backend was asked for.
 */
struct DisplayImageStorage {
    void*        Storage;
    GrantToken_t Token;
    uint64_t     Size;
};

/**
 * Names one image for the render source calls of a module. The module keeps
 * it as it got it and passes it back to DisplayServiceRenderSourceDone.
 * SessionSlot and ImageSlot start at 1. Generation is the generation of the
 * image, which no other image of the service ever has.
 */
struct DisplayImageKey {
    uint32_t SessionSlot;
    uint32_t ImageSlot;
    uint64_t Generation;
};

/**
 * The state of the graphics session that a render source follows. The
 * values are those of enum GraphicsProgressState
 * (ddk/graphics/progress_record_layout.h), so a module can copy the record's value.
 * Open: The session takes jobs.
 * Closed: The session closed after every one of its jobs ended.
 * Stopped: The graphics service stopped. Pending jobs may never end.
 */
enum DisplayRenderSessionState {
    DisplayRenderSessionOpen = 1,
    DisplayRenderSessionClosed = 2,
    DisplayRenderSessionStopped = 3
};

/**
 * One reading of a render source: the progress record of the graphics
 * session that imported an image. The fields are those of the record.
 * Changes: Grows by one after each change of the record. Stage 5 of the
 *          render wait design waits on it.
 * State: A value of enum DisplayRenderSessionState. Any other value counts
 *        as a session whose jobs may never end.
 * SessionGeneration: The generation of the importing session. It never
 *                    changes for one record.
 * AcceptedThrough: The request ID of the newest job the session accepted.
 * EndedThrough: Every job with a request ID at or below it has ended.
 */
struct DisplayRenderProgress {
    uint32_t Changes;
    uint32_t State;
    uint64_t SessionGeneration;
    uint64_t AcceptedThrough;
    uint64_t EndedThrough;
};

#endif //!__DISPLAY_TYPES_H__
