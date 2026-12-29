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
 * Display sessions
 * - Opening, finding and closing sessions, the one control session and the one
 *   console session.
 */

#include <os/syslog.h>
#include "private.h"

static bool
__SameCaller(
    _In_ const struct DisplayCaller* left,
    _In_ const struct DisplayCaller* right)
{
    return left->Principal == right->Principal && left->Endpoint == right->Endpoint;
}

static void
__SessionReference(
    _In_  const struct DisplayService* service,
    _In_  uint32_t                     index,
    _Out_ struct DisplaySessionRef*    reference)
{
    reference->DeviceGeneration = service->Info.DeviceGeneration;
    reference->Slot = index + 1;
    reference->Generation = service->Sessions[index].Generation;
}

/**
 * @brief Reads what a session may do from the flags of open.
 * @return OS_EOK, or OS_ENOTSUPPORTED for an unknown flag and for both flags
 *         together.
 */
static oserr_t
__AccessFromFlags(
    _In_  uint32_t                   flags,
    _Out_ enum DisplaySessionAccess* accessOut)
{
    switch (flags) {
        case 0:
            *accessOut = DisplaySessionReadOnly;
            return OS_EOK;
        case DISPLAY_OPEN_CONTROL:
            *accessOut = DisplaySessionControl;
            return OS_EOK;
        case DISPLAY_OPEN_CONSOLE:
            *accessOut = DisplaySessionConsole;
            return OS_EOK;
        default:
            return OS_ENOTSUPPORTED;
    }
}

/**
 * @brief Tells whether a session keeps other callers from opening one with this
 * access: control and the console go to one session each. A closing session
 * still counts, because its outputs are not turned off yet.
 */
static bool
__HoldsAccess(
    _In_ const struct DisplaySessionSlot* session,
    _In_ enum DisplaySessionAccess        access)
{
    if (access == DisplaySessionReadOnly || session->Access != access) {
        return false;
    }
    return session->State == DisplaySessionStateOpen || session->State == DisplaySessionStateClosing;
}

oserr_t
DisplayFindSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut)
{
    struct DisplaySessionSlot* session;

    if (!caller->Principal) {
        return OS_EPERMISSIONS;
    }
    if (reference->DeviceGeneration != service->Info.DeviceGeneration) {
        return OS_ENOENT;
    }
    if (!reference->Slot || reference->Slot > service->Info.MaxSessions) {
        return OS_ENOENT;
    }

    // A draining session has ended for its client. Only its storage is left.
    session = &service->Sessions[reference->Slot - 1];
    if (session->State != DisplaySessionStateOpen && session->State != DisplaySessionStateClosing) {
        return OS_ENOENT;
    }
    if (session->Generation != reference->Generation) {
        return OS_ENOENT;
    }

    // Knowing the reference gives no access. The caller the transport
    // authenticated must be the one that opened the session.
    if (!__SameCaller(&session->Caller, caller)) {
        return OS_EPERMISSIONS;
    }
    *sessionOut = session;
    return OS_EOK;
}

oserr_t
DisplayFindImageSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut)
{
    struct DisplaySessionSlot* session;
    oserr_t                    status;

    status = DisplayFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->State != DisplaySessionStateOpen || service->State != DisplayServiceRunning) {
        return OS_EBUSY;
    }
    if (session->Access == DisplaySessionReadOnly) {
        return OS_EPERMISSIONS;
    }
    *sessionOut = session;
    return OS_EOK;
}

oserr_t
DisplayFindControlSession(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* reference,
    _Out_ struct DisplaySessionSlot**     sessionOut)
{
    struct DisplaySessionSlot* session;
    oserr_t                    status;

    status = DisplayFindImageSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->Access != DisplaySessionControl) {
        return OS_EPERMISSIONS;
    }
    *sessionOut = session;
    return OS_EOK;
}

/**
 * @brief Looks for the caller's own session and for a free slot.
 * @param access What the caller asks for in its open.
 * @param ownOut Receives the index of the caller's open or closing session,
 *               or MaxSessions when it has none.
 * @param freeOut Receives the index of the first free slot that can be used
 *                again, or MaxSessions when there is none.
 * @return OS_EBUSY when another session has the access and only one can have it
 *         (control and the console), otherwise OS_EOK.
 */
static oserr_t
__ScanSessions(
    _In_  struct DisplayService*      service,
    _In_  const struct DisplayCaller* caller,
    _In_  enum DisplaySessionAccess   access,
    _Out_ uint32_t*                   ownOut,
    _Out_ uint32_t*                   freeOut)
{
    struct DisplaySessionSlot* session;
    oserr_t                    status = OS_EOK;
    uint32_t                   i;

    *ownOut = service->Info.MaxSessions;
    *freeOut = service->Info.MaxSessions;
    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State == DisplaySessionStateFree) {
            // Never wrap a generation. A slot whose generation is used up
            // stays unused, so an old reference can never become valid again.
            if (session->Generation != UINT64_MAX && *freeOut == service->Info.MaxSessions) {
                *freeOut = i;
            }
            continue;
        }
        if (session->State == DisplaySessionStateDraining) {
            continue;
        }
        if (__SameCaller(&session->Caller, caller)) {
            *ownOut = i;
        } else if (__HoldsAccess(session, access)) {
            status = OS_EBUSY;
        }
    }
    return status;
}

/**
 * @brief Asks the module whether the caller may open a session with this access.
 * A read-only session needs no check.
 */
static oserr_t
__CheckAccess(
    _In_ struct DisplayService*      service,
    _In_ const struct DisplayCaller* caller,
    _In_ enum DisplaySessionAccess   access)
{
    switch (access) {
        case DisplaySessionControl:
            return service->Control.Check(service->Control.Context, caller);
        case DisplaySessionConsole:
            return service->Control.CheckConsole(service->Control.Context, caller);
        case DisplaySessionReadOnly:
            break;
    }
    return OS_EOK;
}

oserr_t
DisplaySessionOpen(
    _In_  struct DisplayService*      service,
    _In_  const struct DisplayCaller* caller,
    _In_  uuid_t                      deviceId,
    _In_  uint32_t                    version,
    _In_  uint32_t                    flags,
    _Out_ struct DisplaySessionRef*   sessionOut,
    _Out_ GrantToken_t*               tokenOut)
{
    enum DisplaySessionAccess   access;
    struct DisplaySessionSlot*  session;
    struct DisplaySessionHandle handle;
    oserr_t                     holderStatus;
    oserr_t                     status;
    uint32_t                    ownIndex;
    uint32_t                    freeIndex;

    if (!caller->Principal) {
        return OS_EPERMISSIONS;
    }
    if (deviceId != service->Info.DeviceId) {
        return OS_ENOENT;
    }
    // Every version up to the one this library speaks works. The session
    // keeps the version, and the calls a version lacks refuse it later.
    if (version < DISPLAY_FIRST_VERSION || version > DISPLAY_COMMON_VERSION) {
        return OS_ENOTSUPPORTED;
    }
    status = __AccessFromFlags(flags, &access);
    if (status != OS_EOK) {
        return status;
    }
    if (service->State != DisplayServiceRunning) {
        return OS_EBUSY;
    }

    // An open that repeats the caller's open returns the same session, so a
    // lost reply costs no slot. Another kind of session, or another version,
    // needs a close first.
    // The repeat also returns the same token. The module closed its own
    // reference of the resource at the first open, so it cannot make a second
    // token. A client that lost the reply imports the token now. A client
    // that imported it already holds the handle, and a second import of the
    // used token fails with no harm.
    holderStatus = __ScanSessions(service, caller, access, &ownIndex, &freeIndex);
    if (ownIndex != service->Info.MaxSessions) {
        session = &service->Sessions[ownIndex];
        if (session->State == DisplaySessionStateClosing) {
            return OS_EBUSY;
        }
        if (session->Access != access || session->Version != version) {
            return OS_EPROTOCOL;
        }
        __SessionReference(service, ownIndex, sessionOut);
        *tokenOut = session->Handle.Token;
        return OS_EOK;
    }

    // The module's check comes first, so a caller that may never control
    // the screen or draw the console learns nothing about other sessions.
    status = __CheckAccess(service, caller, access);
    if (status != OS_EOK) {
        return status;
    }
    if (holderStatus != OS_EOK) {
        return holderStatus;
    }
    if (freeIndex == service->Info.MaxSessions) {
        return OS_EBUSY;
    }

    // The handle comes last, so a refused open leaves no resource behind, and
    // a failed one leaves no session.
    status = service->SessionHandles.Create(service->SessionHandles.Context, caller->Principal, &handle);
    if (status != OS_EOK) {
        ERROR("display: making the session handle of caller %llu failed: %u",
              (unsigned long long)caller->Principal, status);
        return status;
    }

    session = &service->Sessions[freeIndex];
    session->Generation++;
    session->Caller = *caller;
    session->Access = access;
    session->Version = version;
    session->Handle = handle;
    session->LastCreationId = 0;
    session->LastPresent.RequestId = 0;
    session->LastPresent.RenderPoint = 0;
    session->State = DisplaySessionStateOpen;
    __SessionReference(service, freeIndex, sessionOut);
    *tokenOut = handle.Token;
    return OS_EOK;
}

/**
 * @brief Revokes the token of the session's handle. Called once, when the
 * session leaves the closing state. A token the client never imported lets
 * go of the resource, and the kernel reports its ID later. That ID then
 * names no session and is ignored. A token the client imported is used up,
 * and its revoke changes nothing for the client.
 */
static void
__RevokeSessionToken(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    oserr_t status;

    status = service->SessionHandles.Revoke(service->SessionHandles.Context, &session->Handle);
    if (status != OS_EOK) {
        // The kernel disables the token when the module's process ends. A
        // client that imports it before then gets a handle that names no
        // session.
        ERROR("display: revoking the session token of session %u failed: %u",
              (uint32_t)(session - service->Sessions) + 1, status);
    }
}

oserr_t
DisplayCloseSessionSlot(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    oserr_t  status;
    uint32_t i;

    // Closing refuses all calls but close, so nothing new starts while the
    // outputs are turned off.
    session->State = DisplaySessionStateClosing;

    // The outputs go off first, or show the console. If that fails, the images
    // stay held and the session can be closed again as it was.
    status = DisplayTurnOffSessionOutputs(service, session);
    if (status != OS_EOK) {
        ERROR("display: session %u could not turn off its outputs: %u",
              (uint32_t)(session - service->Sessions) + 1, status);
        return status;
    }

    for (i = 0; i < service->Info.MaxImagesPerSession; i++) {
        if (session->Images[i].State == DisplayImageHeld) {
            DisplayReleaseImageSlot(service, session, &session->Images[i]);
        }
    }
    __RevokeSessionToken(service, session);

    // Images that scanout still reads keep the slot until their storage is
    // freed. The generation stays in the slot, so the old reference never
    // matches the next session that uses it.
    if (session->ImageCount != 0) {
        session->State = DisplaySessionStateDraining;
    } else {
        session->State = DisplaySessionStateFree;
    }
    return OS_EOK;
}

oserr_t
DisplaySessionClose(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* reference)
{
    struct DisplaySessionSlot* session;
    oserr_t                    status;

    status = DisplayFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    return DisplayCloseSessionSlot(service, session);
}
