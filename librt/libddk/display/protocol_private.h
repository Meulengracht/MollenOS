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
 * Display protocol, private part
 * - The state of one request, and the copies between the wire structures
 *   and the native ones. Copies are field by field, so no C padding or
 *   enum size reaches the wire.
 */

#ifndef __DISPLAY_PROTOCOL_PRIVATE_H__
#define __DISPLAY_PROTOCOL_PRIVATE_H__

#include <ddk/display/protocol.h>
#include <ctt_display_service_server.h>

/**
 * The service and the authenticated caller of one request.
 * Lock: The module lock, held from DisplayRequestBegin to DisplayRequestEnd.
 */
struct DisplayRequest {
    struct DisplayService* Service;
    struct DisplayCaller   Caller;
    struct usched_mtx*     Lock;
};

/**
 * @brief Takes the module lock, checks that a message came through the attached
 * server and reads its caller. The wait for the lock can take as long as a mode
 * switch.
 * @return OS_EOK with the lock held, which DisplayRequestEnd releases, or
 *         OS_EPERMISSIONS with the lock released.
 */
oserr_t
DisplayRequestBegin(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayRequest*       requestOut);

/**
 * @brief Releases the module lock of a request. The request must not use the
 * service after that. It is called before the answer is sent, as the send can
 * wait for the client.
 */
void
DisplayRequestEnd(
    _In_ const struct DisplayRequest* request);

static inline struct DisplaySessionRef
__DisplaySessionFromWire(
    _In_ const struct ctt_displaysessionref* reference)
{
    struct DisplaySessionRef native = {
        .DeviceGeneration = reference->DeviceGeneration,
        .Slot = reference->Slot,
        .Generation = reference->Generation
    };
    return native;
}

static inline struct ctt_displaysessionref
__DisplaySessionToWire(
    _In_ const struct DisplaySessionRef* reference)
{
    struct ctt_displaysessionref wire = {
        .DeviceGeneration = reference->DeviceGeneration,
        .Slot = reference->Slot,
        .Generation = reference->Generation
    };
    return wire;
}

static inline struct DisplayObjectRef
__DisplayObjectFromWire(
    _In_ const struct ctt_displayobjectref* reference)
{
    struct DisplayObjectRef native = {
        .Slot = reference->Slot,
        .Generation = reference->Generation,
        .Type = reference->Type
    };
    return native;
}

static inline struct ctt_displayobjectref
__DisplayObjectToWire(
    _In_ const struct DisplayObjectRef* reference)
{
    struct ctt_displayobjectref wire = {
        .Slot = reference->Slot,
        .Generation = reference->Generation,
        .Type = reference->Type
    };
    return wire;
}

/**
 * The enum values below are copied as numbers. display-common checks every
 * value, so an unknown one stays unknown and is refused there.
 */
static inline struct DisplayImageDescription
__DisplayDescriptionFromWire(
    _In_ const struct ctt_displayimagedescription* description)
{
    struct DisplayImageDescription native = {
        .Format = (enum DisplayFormat)description->Format,
        .Layout = (enum DisplayLayout)description->Layout,
        .Width = description->Width,
        .Height = description->Height,
        .Stride = description->Stride,
        .Offset = description->Offset
    };
    return native;
}

static inline struct DisplayState
__DisplayStateFromWire(
    _In_ const struct ctt_displaystate* state)
{
    struct DisplayState native = {
        .Kind = (enum DisplayStateKind)state->Kind,
        .Mode = state->Mode,
        .ListNumber = state->ListNumber,
        .Image = __DisplayObjectFromWire(&state->Image)
    };
    return native;
}

#endif //!__DISPLAY_PROTOCOL_PRIVATE_H__
