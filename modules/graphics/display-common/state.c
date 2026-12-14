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
 */

#include <os/syslog.h>
#include "private.h"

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
    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    status = service->Backend.Ops->DescribeOutput(service->Backend.Device, output, &info);
    if (status != OS_EOK) {
        ERROR("display: describing output %u failed: %u", output, status);
        return status;
    }
    *infoOut = info;
    return OS_EOK;
}

/**
 * @brief Reads one mode of an output from the backend after checking both
 * indexes. Reaches no hardware, so check_state may use it.
 * @return OS_EOK, OS_ENOENT for an index out of range, or the backend error.
 */
static oserr_t
__DescribeMode(
    _In_  struct DisplayService* service,
    _In_  uint32_t               output,
    _In_  uint32_t               index,
    _Out_ struct DisplayMode*    modeOut)
{
    struct DisplayOutputInfo info;
    oserr_t                  status;

    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    status = service->Backend.Ops->DescribeOutput(service->Backend.Device, output, &info);
    if (status != OS_EOK) {
        ERROR("display: describing output %u failed: %u", output, status);
        return status;
    }
    if (index >= info.ModeCount) {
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
    struct DisplayMode         mode;
    oserr_t                    status;

    status = DisplayFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->State != DisplaySessionStateOpen) {
        return OS_EBUSY;
    }
    status = __DescribeMode(service, output, index, &mode);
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
 * @brief The checks of check_state and apply_state. Uses no backend call that
 * reaches the hardware.
 * @param listOut Receives the list the state stands for. Its sequence and
 *                state are not set.
 * @return OS_EOK or an error as check_state in display.gr.
 */
static oserr_t
__CheckState(
    _In_  struct DisplayService*          service,
    _In_  const struct DisplayCaller*     caller,
    _In_  const struct DisplaySessionRef* sessionRef,
    _In_  uint32_t                        output,
    _In_  const struct DisplayState*      state,
    _Out_ struct DisplayList*             listOut)
{
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;
    struct DisplayMode         mode;
    oserr_t                    status;

    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }

    // Reserved fields must be zero, so a later version can give them a
    // meaning without old clients sending something by accident.
    if (state->Kind == DisplayStateOff) {
        if (state->Mode != 0 || !__ReferenceIsZero(&state->Image)) {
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

    status = __DescribeMode(service, output, state->Mode, &mode);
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
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayState*      state)
{
    struct DisplayList list;

    return __CheckState(service, caller, session, output, state, &list);
}

/**
 * @brief Tells whether an output has a list the hardware has not taken yet.
 */
static bool
__HasPendingList(
    _In_ const struct DisplayOutputSlot* output)
{
    uint32_t i;

    for (i = 0; i < output->ListCount; i++) {
        if (output->Lists[i].State == DisplayListPending) {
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
    output->LastSequence = list->Sequence;
    output->ListCount++;
    if (entry->Image != NULL) {
        DisplayImageUseBegin(entry->Image);
    }
}

/**
 * @brief Gives a list to the hardware through Apply, and records it.
 * @param list The list. Its sequence is set here.
 * @return OS_EOK, OS_EBUSY when the output has no room for another list, or
 *         the backend error. Nothing changes on failure.
 */
static oserr_t
__ApplyList(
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
    _In_ const struct DisplaySessionRef* session,
    _In_ uint32_t                        output,
    _In_ const struct DisplayState*      state)
{
    struct DisplayList list;
    oserr_t            status;

    status = __CheckState(service, caller, session, output, state, &list);
    if (status != OS_EOK) {
        return status;
    }

    // One list from a client at a time. A second one before the hardware
    // took the first could replace it unseen, as Linux refuses it too.
    if (__HasPendingList(&service->Outputs[output])) {
        return OS_EBUSY;
    }
    return __ApplyList(service, output, &list);
}

/**
 * @brief Answers a present whose request ID is not above the last one of
 * the session.
 * @return OS_EOK for a repeat of the last present, OS_EPROTOCOL for a repeat
 *         with other values, or OS_ENOENT for an older ID.
 */
static oserr_t
__RepeatPresent(
    _In_ const struct DisplaySessionSlot* session,
    _In_ uint32_t                         output,
    _In_ const struct DisplayObjectRef*   image,
    _In_ uint64_t                         requestId)
{
    const struct DisplayPresentRecord* last = &session->LastPresent;

    if (requestId != last->RequestId) {
        return OS_ENOENT;
    }
    if (output != last->Output || image->Slot != last->Image.Slot ||
        image->Generation != last->Image.Generation || image->Type != last->Image.Type) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief The newest list of an output, or NULL when it has none.
 */
static struct DisplayList*
__NewestList(
    _In_ struct DisplayOutputSlot* output)
{
    if (output->ListCount == 0) {
        return NULL;
    }
    return &output->Lists[output->ListCount - 1];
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
    struct DisplayImageSlot*   image;
    struct DisplayOutputSlot*  slot;
    struct DisplayList*        newest;
    struct DisplayList         list;
    struct DisplayScanout      scanout;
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
        return __RepeatPresent(session, output, imageRef, requestId);
    }
    if (output >= service->Info.OutputCount) {
        return OS_ENOENT;
    }
    status = DisplayFindImage(service, session, imageRef, &image);
    if (status != OS_EOK) {
        return status;
    }

    // A present keeps the mode, so the output must show an image already.
    slot = &service->Outputs[output];
    if (__HasPendingList(slot)) {
        return OS_EBUSY;
    }
    newest = __NewestList(slot);
    if (newest == NULL || newest->Image == NULL) {
        return OS_EINVALPARAMS;
    }
    status = DisplayCheckImageForMode(service, image, &newest->Mode);
    if (status != OS_EOK) {
        return status;
    }

    list.Session = session;
    list.Image = image;
    list.ModeIndex = newest->ModeIndex;
    list.Mode = newest->Mode;
    list.Sequence = slot->LastSequence + 1;
    __FillScanout(&list, &scanout);
    status = service->Backend.Ops->Present(service->Backend.Device, output, &scanout, list.Sequence);
    if (status != OS_EOK) {
        ERROR("display: the backend could not present list %llu on output %u: %u",
              (unsigned long long)list.Sequence, output, status);
        return status;
    }
    __AddList(slot, &list);
    session->LastPresent.RequestId = requestId;
    session->LastPresent.Output = output;
    session->LastPresent.Image = *imageRef;
    return OS_EOK;
}

oserr_t
DisplayTurnOffSessionOutputs(
    _In_ struct DisplayService*     service,
    _In_ struct DisplaySessionSlot* session)
{
    struct DisplayList* newest;
    struct DisplayList  list = { 0 };
    oserr_t             status;
    uint32_t            i;

    // Only a control session ever gives lists, so only its outputs can show
    // its images. A list the hardware has not taken yet counts too: it may
    // be taken at any moment.
    for (i = 0; i < service->Info.OutputCount; i++) {
        newest = __NewestList(&service->Outputs[i]);
        if (newest == NULL || newest->Session != session) {
            continue;
        }
        status = __ApplyList(service, i, &list);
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
