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
 * - The hardware side reports back through DisplayServiceListTaken and
 *   DisplayServiceOutputChanged (display/service.h).
 */

#ifndef __DISPLAY_BACKEND_H__
#define __DISPLAY_BACKEND_H__

#include <display/types.h>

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
 * Backend calls. They run on the same serialized executor as display-common.
 * They must not call back into display-common and must not wait for another
 * request on that executor.
 *
 * DescribeOutput and DescribeMode answer from state the backend keeps. They
 * never touch the hardware, because check_state uses them.
 *
 * CreateImage makes storage of at least size bytes that the scaler can read,
 * and a grant token for it that only receiver may attach. On failure it
 * leaves nothing behind. DestroyImage revokes the token and frees the storage.
 * display-common calls it only when scanout no longer reads the storage.
 * Failure keeps the storage valid, and display-common calls it again later.
 *
 * Apply gives the hardware a new list for the output: the scanout, or nothing
 * when scanout is NULL (the output is turned off). Present gives the hardware
 * a new list that shows another image in the mode the output already has.
 * Success means the list was given to the hardware. Failure means the
 * hardware still uses the list it had. Later the backend reports through
 * DisplayServiceListTaken that the hardware took the list with this sequence.
 * Until then the hardware may still read the images of earlier lists.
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
};

/** The backend calls and the device state they receive. */
struct DisplayBackend {
    const struct DisplayBackendOps* Ops;
    void*                           Device;
};

/**
 * Decides whether a caller may open a control session. The module supplies
 * it. Returns OS_EOK to allow it, OS_EPERMISSIONS to refuse it, or another
 * error when the check itself failed. The error is the answer to open.
 */
struct DisplayControlCheck {
    oserr_t (*Check)(
        _In_ void*                       context,
        _In_ const struct DisplayCaller* caller);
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
};

#endif //!__DISPLAY_BACKEND_H__
