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

// The contract version that open accepts.
#define DISPLAY_COMMON_VERSION 1U

// Upper limits of the tables. A module may configure smaller limits in
// struct DisplayDeviceInfo. All tables are allocated when the service is
// created, so a disconnect never needs memory.
#define DISPLAY_MAX_SESSIONS 16U
#define DISPLAY_MAX_OUTPUTS 4U
#define DISPLAY_MAX_IMAGES 16U

// Flag bit 0 of open: the session may change what the outputs show.
#define DISPLAY_OPEN_CONTROL 1U

// Both formats of version 1 have 4 bytes for each pixel.
#define DISPLAY_BYTES_PER_PIXEL 4U

enum DisplayBackendKind {
    DisplayBackendTest = 1,
    DisplayBackendBcm2711,
    DisplayBackendBcm2712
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
 */
struct DisplayDeviceInfo {
    uuid_t                  DeviceId;
    uint64_t                DeviceGeneration;
    enum DisplayBackendKind Backend;
    uint32_t                MaxSessions;
    uint32_t                OutputCount;
    uint32_t                MaxImagesPerSession;
    uint64_t                MaxImageBytes;
    uint32_t                Formats;
    uint32_t                StrideAlignment;
};

/** One output. Modes have the indexes 0 to ModeCount - 1. */
struct DisplayOutputInfo {
    enum DisplayOutputState State;
    uint32_t                ModeCount;
};

/** One mode of an output. RefreshRate is in millihertz. Flags is zero. */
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
 * What an output should show. For DisplayStateOff, Mode and Image are zero.
 * For DisplayStateImage, Mode is an index into the modes of the output.
 */
struct DisplayState {
    enum DisplayStateKind   Kind;
    uint32_t                Mode;
    struct DisplayObjectRef Image;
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

#endif //!__DISPLAY_TYPES_H__
