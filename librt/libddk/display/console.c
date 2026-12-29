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
 * Display console
 * - The console state of each output, which the console session sets with
 *   apply_state, and when its picture is on the screen. The rule is in
 *   DisplayConsoleIsDue: the console is shown while no control session decides
 *   what the output shows.
 * - The list of the console is a list like any other. It belongs to the console
 *   session and shows an image of that session, so presented and released reach
 *   that session as they reach every other one (state.c and image.c).
 * - The rows that the console session changed in its shown image, for a backend
 *   that copies images to the screen.
 */

#include <os/syslog.h>
#include "private.h"

bool
DisplayConsoleIsDue(
    _In_ const struct DisplayOutputSlot* output)
{
    if (output->Console.State != DisplayConsoleWaiting || output->ControlledBy != NULL) {
        return false;
    }

    // A console session that ends has its state until its images are released. The
    // console is not shown again for that short time.
    return output->Console.List.Session->State == DisplaySessionStateOpen;
}

oserr_t
DisplayConsoleGive(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output)
{
    struct DisplayConsole*   console = &service->Outputs[output].Console;
    struct DisplayOutputInfo info;
    struct DisplayList       list;
    oserr_t                  status;

    status = DisplayDescribeOutput(service, output, &info);
    if (status != OS_EOK) {
        console->State = DisplayConsoleFailed;
        return status;
    }

    // The mode index belongs to a list of modes that is gone, and no later list
    // gets its number again. The console session heard of the new list with
    // output_changed and applies a new state.
    if (console->ListNumber != info.ListNumber) {
        NOTICE("display: the console state of output %u is from mode list %u and the output has list %u, it is dropped",
               output, console->ListNumber, info.ListNumber);
        console->State = DisplayConsoleNone;
        return OS_ENOENT;
    }

    // The backend takes one list at a time, so OS_EBUSY only means later.
    list = console->List;
    status = DisplayApplyList(service, output, &list);
    if (status == OS_EBUSY) {
        return status;
    }
    if (status != OS_EOK) {
        console->State = DisplayConsoleFailed;
        return status;
    }
    console->State = DisplayConsoleGiven;
    return OS_EOK;
}

oserr_t
DisplayConsoleShow(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];

    if (!DisplayConsoleIsDue(slot) || DisplayHasPendingList(slot)) {
        return OS_EOK;
    }
    return DisplayConsoleGive(service, output);
}

/**
 * @brief Drops the console state of an output, and turns the output off when it
 * shows the console. An output that a control session decides about is not
 * touched.
 */
static oserr_t
__DropConsole(
    _In_ struct DisplayService*           service,
    _In_ const struct DisplaySessionSlot* session,
    _In_ uint32_t                         output)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayList*       newest = DisplayNewestList(slot);
    struct DisplayList        list = { 0 };
    oserr_t                   status;

    if (newest != NULL && newest->Session == session) {
        if (DisplayHasPendingList(slot)) {
            return OS_EBUSY;
        }
        status = DisplayApplyList(service, output, &list);
        if (status != OS_EOK) {
            return status;
        }
    }
    slot->Console.State = DisplayConsoleNone;
    return OS_EOK;
}

oserr_t
DisplayConsoleApply(
    _In_ struct DisplayService*           service,
    _In_ const struct DisplaySessionSlot* session,
    _In_ uint32_t                         output,
    _In_ const struct DisplayList*        list,
    _In_ uint32_t                         listNumber)
{
    struct DisplayOutputSlot* slot = &service->Outputs[output];
    struct DisplayConsole     previous = slot->Console;
    oserr_t                   status;

    if (list->Image == NULL) {
        return __DropConsole(service, session, output);
    }
    slot->Console.State = DisplayConsoleWaiting;
    slot->Console.ListNumber = listNumber;
    slot->Console.List = *list;
    status = DisplayConsoleShow(service, output);
    if (status == OS_EOK) {
        return OS_EOK;
    }

    // The client gets the error, so its state must not be shown later. After a
    // failed start nothing is on the screen, and the state before is gone with
    // its list. Otherwise that state is what the output still shows.
    slot->Console = previous;
    if (slot->ListCount == 0) {
        slot->Console.State = DisplayConsoleNone;
    }
    return status;
}

void
DisplayConsoleOffScreen(
    _In_ struct DisplayOutputSlot* output)
{
    if (output->Console.State == DisplayConsoleGiven) {
        output->Console.State = DisplayConsoleWaiting;
    }
}

void
DisplayConsoleControlEnds(
    _In_ struct DisplayOutputSlot*        output,
    _In_ const struct DisplaySessionSlot* session)
{
    if (output->ControlledBy != session) {
        return;
    }
    output->ControlledBy = NULL;
    if (output->Console.State == DisplayConsoleFailed) {
        output->Console.State = DisplayConsoleWaiting;
    }
}

void
DisplayConsoleForgetImage(
    _In_ struct DisplayService*         service,
    _In_ const struct DisplayImageSlot* image)
{
    struct DisplayConsole* console;
    uint32_t               i;

    for (i = 0; i < service->Info.OutputCount; i++) {
        console = &service->Outputs[i].Console;
        if (console->State != DisplayConsoleNone && console->List.Image == image) {
            console->State = DisplayConsoleNone;
        }
    }
}

/**
 * @brief Tells whether an output has the image on the screen. The list that the
 * hardware took last is the oldest one of the output. A later list that shows the
 * image is not on the screen yet.
 */
static bool
__IsOnScreen(
    _In_ const struct DisplayOutputSlot* output,
    _In_ const struct DisplayImageSlot*  image)
{
    return output->ListCount != 0 && output->Lists[0].State == DisplayListActive &&
           output->Lists[0].Image == image;
}

oserr_t
DisplayImageUpdateRows(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ const struct DisplayObjectRef*  imageRef,
    _In_ uint32_t                        firstRow,
    _In_ uint32_t                        rowCount)
{
    const struct DisplayBackendOps* ops = service->Backend.Ops;
    struct DisplaySessionSlot*      session;
    struct DisplayImageSlot*        image;
    oserr_t                         status;
    uint32_t                        shownOn = 0;
    uint32_t                        i;

    // The scaler of such a backend reads the image itself, so its screen has the
    // rows already.
    if (ops->UpdateRows == NULL) {
        return OS_EOK;
    }

    status = DisplayFindImageSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->Access != DisplaySessionConsole) {
        return OS_EPERMISSIONS;
    }
    status = DisplayFindImage(service, session, imageRef, &image);
    if (status != OS_EOK) {
        return status;
    }

    // The height is compared by subtraction, which cannot wrap.
    if (rowCount == 0 || rowCount > image->Description.Height ||
        firstRow > image->Description.Height - rowCount) {
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < service->Info.OutputCount; i++) {
        if (__IsOnScreen(&service->Outputs[i], image)) {
            ops->UpdateRows(service->Backend.Device, i, firstRow, rowCount);
            shownOn++;
        }
    }
    return shownOn != 0 ? OS_EOK : OS_ENOENT;
}
