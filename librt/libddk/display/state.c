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
 * Display outputs and lists
 * - Output and mode queries, the checks of a state, and the lists given to
 *   the hardware by apply_state, present and the end of a control session.
 * - Each list of an output has a sequence. The backend reports the sequence
 *   of the list the hardware took. Every older list of that output is then
 *   no longer read, and only then do its images count one use less.
 * - A held present (present_rendered while the jobs that render its image
 *   still run) is a list the backend does not have yet. It gets its sequence
 *   only when it is given to the backend, so the sequences keep no gap.
 *   render.c decides when that happens. This file keeps the lists.
 * - console.c decides when the list of the console session is given.
 */

#include <os/syslog.h>
#include "private.h"

oserr_t
DisplayDescribeOutput(
    _In_  struct DisplayService*    service,
    _In_  uint32_t                  output,
    _Out_ struct DisplayOutputInfo* infoOut)
{
    oserr_t status;

    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    status = service->Backend.Ops->DescribeOutput(service->Backend.Device, output, infoOut);
    if (status != OS_EOK) {
        ERROR("display: describing output %u failed: %u", output, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
DisplayOutputQuery(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* sessionRef,
    _In_  uint32_t                        output,
    _Out_ struct DisplayOutputInfo*       infoOut)
{
    struct DisplaySessionSlot* session;
    struct DisplayOutputInfo   info;
    oserr_t                    status;

    status = DisplayFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->State != DisplaySessionStateOpen) {
        return OS_EBUSY;
    }
    status = DisplayDescribeOutput(service, output, &info);
    if (status != OS_EOK) {
        return status;
    }
    *infoOut = info;
    return OS_EOK;
}

/**
 * @brief Reads one mode of an output from the backend after checking the index
 * against the description of the output. Reaches no hardware, so check_state may
 * use it.
 * @return OS_EOK, OS_ENOENT for an index out of range, or the backend error.
 */
static oserr_t
__DescribeMode(
    _In_  struct DisplayService*          service,
    _In_  uint32_t                        output,
    _In_  const struct DisplayOutputInfo* info,
    _In_  uint32_t                        index,
    _Out_ struct DisplayMode*             modeOut)
{
    oserr_t status;

    if (index >= info->ModeCount) {
        return OS_ENOENT;
    }
    status = service->Backend.Ops->DescribeMode(service->Backend.Device, output, index, modeOut);
    if (status != OS_EOK) {
        ERROR("display: describing mode %u of output %u failed: %u", index, output, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
DisplayModeQuery(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* sessionRef,
    _In_  uint32_t                        output,
    _In_  uint32_t                        index,
    _Out_ struct DisplayMode*             modeOut)
{
    struct DisplaySessionSlot* session;
    struct DisplayOutputInfo   info;
    struct DisplayMode         mode;
    oserr_t                    status;

    status = DisplayFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->State != DisplaySessionStateOpen) {
        return OS_EBUSY;
    }
    status = DisplayDescribeOutput(service, output, &info);
    if (status != OS_EOK) {
        return status;
    }
    status = __DescribeMode(service, output, &info, index, &mode);
    if (status != OS_EOK) {
        return status;
    }
    *modeOut = mode;
    return OS_EOK;
}

static bool
__ReferenceIsZero(
    _In_ const struct DisplayObjectRef* reference)
{
    return reference->Slot == 0 && reference->Generation == 0 && reference->Type == 0;
}

/**
 * @brief The checks of check_state and apply_state for a session the caller may
 * use. Uses no backend call that reaches the hardware.
 * @param listOut Receives the list the state stands for. Its sequence and
 *                state are not set.
 * @return OS_EOK or an error as check_state in display.gr.
 */
static oserr_t
__CheckState(
    _In_  struct DisplayService*     service,
    _In_  struct DisplaySessionSlot* session,
    _In_  uint32_t                   output,
    _In_  const struct DisplayState* state,
    _Out_ struct DisplayList*        listOut)
{
    struct DisplayImageSlot* image;
    struct DisplayOutputInfo info;
    struct DisplayMode       mode;
    oserr_t                  status;

    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }

    // Reserved fields must be zero, so a later version can give them a
    // meaning without old clients sending something by accident.
    if (state->Kind == DisplayStateOff) {
        if (state->Mode != 0 || state->ListNumber != 0 || !__ReferenceIsZero(&state->Image)) {
            return OS_EINVALPARAMS;
        }
        listOut->Session = NULL;
        listOut->Image = NULL;
        listOut->ModeIndex = 0;
        listOut->Mode = (struct DisplayMode) { 0 };
        return OS_EOK;
    }
    if (state->Kind != DisplayStateImage) {
        return OS_EINVALPARAMS;
    }

    status = DisplayDescribeOutput(service, output, &info);
    if (status != OS_EOK) {
        return status;
    }

    // An index into a list that is gone can name another mode now, or none. The
    // number is checked for sessions of every version.
    if (state->ListNumber != info.ListNumber) {
        return OS_ENOENT;
    }
    status = __DescribeMode(service, output, &info, state->Mode, &mode);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayFindImage(service, session, &state->Image, &image);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayCheckImageForMode(service, image, &mode);
    if (status != OS_EOK) {
        return status;
    }
    listOut->Session = session;
    listOut->Image = image;
    listOut->ModeIndex = state->Mode;
    listOut->Mode = mode;
    return OS_EOK;
}

oserr_t
DisplayStateCheck(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ uint32_t                        output,
    _In_ const struct DisplayState*      state)
{
    struct DisplaySessionSlot* session;
    struct DisplayList         list;
    oserr_t                    status;

    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    return __CheckState(service, session, output, state, &list);
}

bool
DisplayHasPendingList(
    _In_ const struct DisplayOutputSlot* output)
{
    uint32_t i;

    for (i = 0; i < output->ListCount; i++) {
        if (output->Lists[i].State == DisplayListPending ||
            output->Lists[i].State == DisplayListWaitingRender) {
            return true;
        }
    }
    return false;
}

static void
__FillScanout(
    _In_  const struct DisplayList* list,
    _Out_ struct DisplayScanout*    scanout)
{
    scanout->ModeIndex = list->ModeIndex;
    scanout->Storage = list->Image->Storage.Storage;
    scanout->Description = &list->Image->Description;
}

/**
 * @brief Records a list the backend accepted as the newest of the output.
 * Its image counts one more use until the hardware took a later list.
 * console.c notes a list of the console again after this.
 * The caller made sure there is room, see DISPLAY_OUTPUT_LISTS.
 */
static void
__AddList(
    _In_ struct DisplayOutputSlot* output,
    _In_ const struct DisplayList* list)
{
    struct DisplayList* entry = &output->Lists[output->ListCount];

    *entry = *list;
    entry->State = DisplayListPending;
    entry->RenderPoint = 0;
    entry->Deadline = 0;
    entry->Changes = 0;
    output->LastSequence = list->Sequence;
    output->ListCount++;
    DisplayConsoleOffScreen(output);
    if (entry->Image != NULL) {
        DisplayImageUseBegin(entry->Image);
    }
}

oserr_t
DisplayApplyList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ struct DisplayList*    list)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayScanout     scanout;
    oserr_t                   status;

    if (slot->ListCount == DISPLAY_OUTPUT_LISTS) {
        ERROR("display: output %u has no room for another list", output);
        return OS_EBUSY;
    }

    // The sequence is used only when the backend took the list. A failed
    // list leaves no gap in the numbers.
    list->Sequence = slot->LastSequence + 1;
    if (list->Image != NULL) {
        __FillScanout(list, &scanout);
        status = service->Backend.Ops->Apply(service->Backend.Device, output, &scanout, list->Sequence);
    } else {
        status = service->Backend.Ops->Apply(service->Backend.Device, output, NULL, list->Sequence);
    }
    if (status != OS_EOK) {
        ERROR("display: the backend could not apply list %llu on output %u: %u",
              (unsigned long long)list->Sequence, output, status);
        return status;
    }
    __AddList(slot, list);
    return OS_EOK;
}

oserr_t
DisplayStateApply(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ uint32_t                        output,
    _In_ const struct DisplayState*      state)
{
    struct DisplaySessionSlot* session;
    struct DisplayList         list;
    oserr_t                    status;

    status = DisplayFindImageSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckState(service, session, output, state, &list);
    if (status != OS_EOK) {
        return status;
    }
    if (session->Access == DisplaySessionConsole) {
        return DisplayConsoleApply(service, session, output, &list, state->ListNumber);
    }

    // One list from a client at a time. A second one before the hardware
    // took the first could replace it unseen, as Linux refuses it too.
    if (DisplayHasPendingList(&service->Outputs[output])) {
        return OS_EBUSY;
    }
    status = DisplayApplyList(service, output, &list);
    if (status != OS_EOK && service->Outputs[output].ListCount != 0) {
        return status;
    }

    // From here on this session decides what the output shows, also with a state
    // for OFF. After a failed start the output is off, and the client was
    // promised that it can apply again, so the console does not come in between.
    service->Outputs[output].ControlledBy = session;
    return status;
}

oserr_t
DisplayRepeatPresent(
    _In_ const struct DisplaySessionSlot* session,
    _In_ uint32_t                         output,
    _In_ const struct DisplayObjectRef*   image,
    _In_ uint64_t                         requestId,
    _In_ uint64_t                         renderPoint)
{
    const struct DisplayPresentRecord* last = &session->LastPresent;

    if (requestId != last->RequestId) {
        return OS_ENOENT;
    }
    if (output != last->Output || image->Slot != last->Image.Slot ||
        image->Generation != last->Image.Generation || image->Type != last->Image.Type ||
        renderPoint != last->RenderPoint) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

struct DisplayList*
DisplayNewestList(
    _In_ struct DisplayOutputSlot* output)
{
    if (output->ListCount == 0) {
        return NULL;
    }
    return &output->Lists[output->ListCount - 1];
}

oserr_t
DisplayPresentCheck(
    _In_  struct DisplayService*         service,
    _In_  struct DisplaySessionSlot*     session,
    _In_  uint32_t                       output,
    _In_  const struct DisplayObjectRef* imageRef,
    _Out_ struct DisplayList*            listOut)
{
    struct DisplayImageSlot*  image;
    struct DisplayOutputSlot* slot;
    struct DisplayList*       newest;
    oserr_t                   status;

    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    status = DisplayFindImage(service, session, imageRef, &image);
    if (status != OS_EOK) {
        return status;
    }

    // A present keeps the mode, so the output must show an image already. It must
    // be one of this session: the console, or what another session left, can only
    // be replaced by an apply_state.
    slot = &service->Outputs[output];
    if (DisplayHasPendingList(slot)) {
        return OS_EBUSY;
    }
    newest = DisplayNewestList(slot);
    if (newest == NULL || newest->Image == NULL || newest->Session != session) {
        return OS_EINVALPARAMS;
    }
    status = DisplayCheckImageForMode(service, image, &newest->Mode);
    if (status != OS_EOK) {
        return status;
    }

    listOut->Session = session;
    listOut->Image = image;
    listOut->ModeIndex = newest->ModeIndex;
    listOut->Mode = newest->Mode;
    return OS_EOK;
}

/**
 * @brief Records a present the service took, so a repeat finds it.
 */
static void
__RecordPresent(
    _In_ struct DisplaySessionSlot*     session,
    _In_ uint32_t                       output,
    _In_ const struct DisplayObjectRef* imageRef,
    _In_ uint64_t                       requestId,
    _In_ uint64_t                       renderPoint)
{
    session->LastPresent.RequestId = requestId;
    session->LastPresent.Output = output;
    session->LastPresent.Image = *imageRef;
    session->LastPresent.RenderPoint = renderPoint;
}

oserr_t
DisplayPresentGive(
    _In_ struct DisplayService*         service,
    _In_ uint32_t                       output,
    _In_ struct DisplayList*            list,
    _In_ const struct DisplayObjectRef* imageRef,
    _In_ uint64_t                       requestId,
    _In_ uint64_t                       renderPoint)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayScanout     scanout;
    oserr_t                   status;

    list->Sequence = slot->LastSequence + 1;
    __FillScanout(list, &scanout);
    status = service->Backend.Ops->Present(service->Backend.Device, output, &scanout, list->Sequence);
    if (status != OS_EOK) {
        ERROR("display: the backend could not present list %llu on output %u: %u",
              (unsigned long long)list->Sequence, output, status);
        return status;
    }
    __AddList(slot, list);
    __RecordPresent(list->Session, output, imageRef, requestId, renderPoint);
    return OS_EOK;
}

void
DisplayPresentHold(
    _In_ struct DisplayService*         service,
    _In_ uint32_t                       output,
    _In_ const struct DisplayList*      list,
    _In_ const struct DisplayObjectRef* imageRef,
    _In_ uint64_t                       requestId,
    _In_ uint64_t                       renderPoint,
    _In_ uint32_t                       changes)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayList*       entry = &slot->Lists[slot->ListCount];

    // No sequence and no backend call yet: the list gets both when it is
    // given. The image counts the use now, so release_image cannot free the
    // storage of a present that is still to be shown. DisplayPresentCheck
    // made sure no other client list waits, so there is room.
    *entry = *list;
    entry->State = DisplayListWaitingRender;
    entry->Sequence = 0;
    entry->RenderPoint = renderPoint;
    entry->Deadline = 0;
    entry->Changes = changes;
    slot->ListCount++;
    DisplayImageUseBegin(entry->Image);
    __RecordPresent(entry->Session, output, imageRef, requestId, renderPoint);
}

struct DisplayList*
DisplayHeldList(
    _In_ struct DisplayOutputSlot* output)
{
    struct DisplayList* newest = DisplayNewestList(output);

    if (newest == NULL || newest->State != DisplayListWaitingRender) {
        return NULL;
    }
    return newest;
}

void
DisplayDropHeldList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output)
{
    struct DisplayOutputSlot*  slot = &service->Outputs[output];
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;

    if (DisplayHeldList(slot) == NULL) {
        return;
    }

    // The list leaves the output before the use ends, because the end of the
    // last use may free the image and its render source.
    slot->ListCount--;
    session = slot->Lists[slot->ListCount].Session;
    image = slot->Lists[slot->ListCount].Image;
    DisplayImageUseEnd(service, session, image);
}

oserr_t
DisplayGiveHeldList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayList*       held = DisplayHeldList(slot);
    struct DisplayScanout     scanout;
    uint64_t                  sequence;
    oserr_t                   status;

    if (held == NULL) {
        return OS_EOK;
    }

    // The sequence is taken only now, as DisplayApplyList does, so the numbers of
    // the output keep no gap when the backend refuses the list.
    sequence = slot->LastSequence + 1;
    __FillScanout(held, &scanout);
    status = service->Backend.Ops->Present(service->Backend.Device, output, &scanout, sequence);
    if (status != OS_EOK) {
        ERROR("display: the backend could not present held list %llu of image %u of session %u on output %u: %u",
              (unsigned long long)sequence, (uint32_t)(held->Image - held->Session->Images) + 1,
              (uint32_t)(held->Session - service->Sessions) + 1, output, status);
        DisplayDropHeldList(service, output);
        return status;
    }
    held->State = DisplayListPending;
    held->Sequence = sequence;
    held->RenderPoint = 0;
    held->Deadline = 0;
    held->Changes = 0;
    slot->LastSequence = sequence;
    return OS_EOK;
}

oserr_t
DisplayImagePresent(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ uint32_t                        output,
    _In_ const struct DisplayObjectRef*  imageRef,
    _In_ uint64_t                        requestId)
{
    struct DisplaySessionSlot* session;
    struct DisplayList         list;
    oserr_t                    status;

    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (!requestId) {
        return OS_EINVALPARAMS;
    }

    // A repeat is answered before the other checks: the image may be
    // released by now, and the present was done all the same.
    if (requestId <= session->LastPresent.RequestId) {
        return DisplayRepeatPresent(session, output, imageRef, requestId, 0);
    }
    status = DisplayPresentCheck(service, session, output, imageRef, &list);
    if (status != OS_EOK) {
        return status;
    }
    // The request may be repeated while it waits.
    return DisplayPresentGive(service, output, &list, imageRef, requestId, 0);
}

/**
 * @brief Ends what a session does with one output, see
 * DisplayTurnOffSessionOutputs.
 * @return OS_EOK, or the backend error when the output still shows an image of
 *         the session.
 */
static oserr_t
__TurnOffSessionOutput(
    _In_ struct DisplayService*     service,
    _In_ uint32_t                   output,
    _In_ struct DisplaySessionSlot* session)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayList*       newest = DisplayNewestList(slot);
    struct DisplayList        list = { 0 };
    oserr_t                   status;

    DisplayConsoleControlEnds(slot, session);

    // The session shows nothing here: it never did, it turned the output off, or
    // its last start failed. The console may be shown again now. When that fails,
    // the session has ended all the same.
    // A list the hardware has not taken yet counts as shown: it may be taken at
    // any moment.
    if (newest == NULL || newest->Session != session) {
        status = DisplayConsoleShow(service, output);
        if (status != OS_EOK) {
            WARNING("display: output %u does not show the console again: %u", output, status);
        }
        return OS_EOK;
    }

    // The list of the console takes the place of the list that turns the output
    // off. A backend that takes no list yet would refuse the other one too.
    if (DisplayConsoleIsDue(slot)) {
        status = DisplayConsoleGive(service, output);
        if (status == OS_EOK || status == OS_EBUSY) {
            return status;
        }
        WARNING("display: output %u does not show the console again: %u, it is turned off", output, status);
        if (slot->ListCount == 0) {
            return OS_EOK;
        }
    }
    return DisplayApplyList(service, output, &list);
}

oserr_t
DisplayClearSessionCursors(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    struct DisplayOutputSlot*  slot;
    struct DisplayImageSlot*   oldImage;
    oserr_t                    status;
    uint32_t                   i;

    if (service->Backend.Ops->SetCursor == NULL) {
        return OS_EOK;
    }
    for (i = 0; i < service->Info.OutputCount; i++) {
        slot = &service->Outputs[i];
        if (slot->CursorState != DisplayCursorActive || slot->CursorSession != session) {
            continue;
        }
        status = service->Backend.Ops->SetCursor(service->Backend.Device, i, NULL);
        if (status != OS_EOK) {
            ERROR("display: hiding cursor of session %u on output %u failed: %u",
                  (uint32_t)(session - service->Sessions) + 1, i, status);
            return status;
        }
        oldImage = slot->CursorImage;
        slot->CursorState = DisplayCursorNone;
        slot->CursorSession = NULL;
        slot->CursorImage = NULL;
        if (oldImage != NULL) {
            DisplayImageUseEnd(service, session, oldImage);
        }
    }
    return OS_EOK;
}

static oserr_t
__CheckCursorImage(
    _In_ const struct DisplayImageSlot* image,
    _In_ uint32_t                       hotX,
    _In_ uint32_t                       hotY)
{
    const struct DisplayImageDescription* description = &image->Description;

    if (description->Format != DisplayFormatArgb8888 ||
        description->Layout != DisplayLayoutLinear ||
        description->Width != DISPLAY_CURSOR_WIDTH ||
        description->Height != DISPLAY_CURSOR_HEIGHT ||
        description->Stride != DISPLAY_CURSOR_STRIDE ||
        description->Offset != 0) {
        return OS_EINVALPARAMS;
    }
    if (hotX >= DISPLAY_CURSOR_WIDTH || hotY >= DISPLAY_CURSOR_HEIGHT) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
DisplayCursorSet(
    _In_ struct DisplayService*            service,
    _In_ const struct DisplayCaller*       caller,
    _In_ const struct DisplaySessionRef*   sessionRef,
    _In_ uint32_t                          output,
    _In_ const struct DisplayCursorState*  cursor)
{
    struct DisplaySessionSlot* session;
    struct DisplayOutputSlot*  slot;
    struct DisplayImageSlot*   newImage = NULL;
    struct DisplayImageSlot*   oldImage;
    struct DisplaySessionSlot* oldSession;
    struct DisplayCursor       backendCursor;
    oserr_t                    status;

    if (service->Backend.Ops->SetCursor == NULL) {
        return OS_ENOTSUPPORTED;
    }
    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    slot = &service->Outputs[output];

    if (cursor->Kind == DisplayCursorOff) {
        if (!__ReferenceIsZero(&cursor->Image) ||
            cursor->X != 0 || cursor->Y != 0 ||
            cursor->HotX != 0 || cursor->HotY != 0) {
            return OS_EINVALPARAMS;
        }
        status = service->Backend.Ops->SetCursor(service->Backend.Device, output, NULL);
        if (status != OS_EOK) {
            ERROR("display: hiding cursor on output %u failed: %u", output, status);
            return status;
        }
        oldSession = slot->CursorSession;
        oldImage = slot->CursorImage;
        slot->CursorState = DisplayCursorNone;
        slot->CursorSession = NULL;
        slot->CursorImage = NULL;
        if (oldImage != NULL) {
            DisplayImageUseEnd(service, oldSession, oldImage);
        }
        return OS_EOK;
    }

    if (cursor->Kind != DisplayCursorImage) {
        return OS_EINVALPARAMS;
    }
    status = DisplayFindImage(service, session, &cursor->Image, &newImage);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckCursorImage(newImage, cursor->HotX, cursor->HotY);
    if (status != OS_EOK) {
        return status;
    }

    backendCursor.Storage = newImage->Storage.Storage;
    backendCursor.Description = &newImage->Description;
    backendCursor.X = cursor->X;
    backendCursor.Y = cursor->Y;
    backendCursor.HotX = cursor->HotX;
    backendCursor.HotY = cursor->HotY;
    status = service->Backend.Ops->SetCursor(service->Backend.Device, output, &backendCursor);
    if (status != OS_EOK) {
        ERROR("display: setting cursor on output %u failed: %u", output, status);
        return status;
    }

    // Begin the new use before ending the old use so replacing a cursor with
    // the same image never drops its use count to zero.
    DisplayImageUseBegin(newImage);
    oldSession = slot->CursorSession;
    oldImage = slot->CursorImage;
    slot->CursorState = DisplayCursorActive;
    slot->CursorSession = session;
    slot->CursorImage = newImage;
    if (oldImage != NULL) {
        DisplayImageUseEnd(service, oldSession, oldImage);
    }
    return OS_EOK;
}

oserr_t
DisplayCursorMove(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ uint32_t                        output,
    _In_ int32_t                         x,
    _In_ int32_t                         y)
{
    struct DisplaySessionSlot* session;
    struct DisplayOutputSlot*  slot;
    oserr_t                    status;

    if (service->Backend.Ops->MoveCursor == NULL) {
        return OS_ENOTSUPPORTED;
    }
    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    slot = &service->Outputs[output];
    if (slot->CursorState != DisplayCursorActive || slot->CursorSession != session) {
        return OS_EINVALPARAMS;
    }
    status = service->Backend.Ops->MoveCursor(service->Backend.Device, output, x, y);
    if (status != OS_EOK) {
        ERROR("display: moving cursor on output %u failed: %u", output, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
DisplayTurnOffSessionOutputs(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    struct DisplayList* held;
    oserr_t             status;
    uint32_t            i;

    // Held presents go first, on every output, before any backend call that
    // can fail. A session that stays closing after a failure then has no
    // present left that the worker could still give to the hardware.
    for (i = 0; i < service->Info.OutputCount; i++) {
        held = DisplayHeldList(&service->Outputs[i]);
        if (held != NULL && held->Session == session) {
            DisplayDropHeldList(service, i);
        }
    }

    status = DisplayClearSessionCursors(service, session);
    if (status != OS_EOK) {
        return status;
    }

    for (i = 0; i < service->Info.OutputCount; i++) {
        status = __TurnOffSessionOutput(service, i, session);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * @brief Ends the use of every list before the one at index taken, and moves
 * that list to the front of the output's lists.
 */
static void
__DropOlderLists(
    _In_ struct DisplayService*    service,
    _In_ struct DisplayOutputSlot* output,
    _In_ uint32_t                  taken)
{
    struct DisplayList* list;
    uint32_t            i;

    for (i = 0; i < taken; i++) {
        list = &output->Lists[i];
        if (list->Image != NULL) {
            DisplayImageUseEnd(service, list->Session, list->Image);
        }
    }
    for (i = taken; i < output->ListCount; i++) {
        output->Lists[i - taken] = output->Lists[i];
    }
    output->ListCount -= taken;
}

oserr_t
DisplayServiceListTaken(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ uint64_t               sequence,
    _In_ uint64_t               time)
{
    struct DisplayOutputSlot* slot;
    struct DisplayList*       list;
    struct DisplayObjectRef   reference;
    uint32_t                  taken;

    if (output >= service->Info.OutputCount) {
        ERROR("display: the backend reported a list on output %u, which does not exist", output);
        return OS_ENOENT;
    }

    // Only a list the backend has can be taken. A held present has no
    // sequence yet and is never matched.
    slot = &service->Outputs[output];
    for (taken = 0; taken < slot->ListCount; taken++) {
        if (slot->Lists[taken].Sequence == sequence && slot->Lists[taken].State == DisplayListPending) {
            break;
        }
    }
    if (taken == slot->ListCount) {
        ERROR("display: the backend reported list %llu on output %u, which is not waiting",
              (unsigned long long)sequence, output);
        return OS_ENOENT;
    }

    // The presented event comes before the released events of older images,
    // so a client sees its new image on the screen before it reuses the old.
    list = &slot->Lists[taken];
    list->State = DisplayListActive;
    if (list->Image != NULL && list->Image->State == DisplayImageHeld &&
        list->Session->State == DisplaySessionStateOpen) {
        DisplayImageReference(list->Session, list->Image, &reference);
        service->Events.Presented(list->Session->Caller.Endpoint, output, &reference, sequence, time);
    }
    __DropOlderLists(service, slot, taken);
    return OS_EOK;
}

oserr_t
DisplayServiceOutputStopped(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output)
{
    struct DisplayOutputSlot* slot;

    if (output >= service->Info.OutputCount) {
        ERROR("display: the backend reported output %u as stopped, which does not exist", output);
        return OS_ENOENT;
    }

    // Without a list the output counts as off, as before its first list. The
    // last sequence stays, so the next list gets a number no list had before.
    slot = &service->Outputs[output];
    NOTICE("display: output %u has stopped, %u lists are dropped", output, slot->ListCount);
    __DropOlderLists(service, slot, slot->ListCount);
    DisplayConsoleOffScreen(slot);
    return OS_EOK;
}

oserr_t
DisplayServiceOutputChanged(
    _In_ struct DisplayService*  service,
    _In_ uint32_t                output,
    _In_ enum DisplayOutputState state)
{
    struct DisplaySessionSlot* session;
    uint32_t                   i;

    if (output >= service->Info.OutputCount) {
        ERROR("display: the backend reported a change of output %u, which does not exist", output);
        return OS_ENOENT;
    }
    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State == DisplaySessionStateOpen) {
            service->Events.OutputChanged(session->Caller.Endpoint, output, state);
        }
    }
    return OS_EOK;
}
