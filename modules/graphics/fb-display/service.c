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
 * - The calls of display-common (display/backend.h) and the step of the worker.
 * - A list waits for the next frame of a clock with FB_DISPLAY_REFRESH_HZ frames each
 *   second, counted from the start of the module. The worker then copies its image to
 *   the framebuffer and reports the list as taken. So a client that draws a new image
 *   after each presented event gets the pace of a monitor.
 * - The picture can tear, as the monitor reads the framebuffer at its own time.
 * - Copies are made by the worker and not by the request that asks for them. A backend
 *   call must not call back into display-common, so a list can only be reported by the
 *   worker, and the copy has to come before the report. The named rows go the same way:
 *   the requests of a burst of drawing only make one range larger, and the worker copies
 *   it once.
 * - The worker holds the module lock while it copies, so no image is freed meanwhile.
 *   Clients can still draw into the shown console image. The rows they change then are
 *   named again.
 * - Nothing is logged for a list or a copy. syslogd draws each line of the log on the
 *   console image, which makes the next copy.
 */

#include <os/syslog.h>
#include <os/shm.h>
#include <os/time.h>

#include "device.h"

oserr_t
FbDisplayReadClock(
    _Out_ uint64_t* nowOut)
{
    OSTimestamp_t time;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        return status;
    }
    *nowOut = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    return OS_EOK;
}

// The time of the next frame. A time at which a frame begins belongs to that frame, so
// the next one is meant then too. Each frame is computed from the start, so the rounding
// of 1/60 second does not add up. 64 bits are enough for 9 years.
static uint64_t
__NextFrame(
    _In_ const struct FbDisplayDevice* device,
    _In_ uint64_t                      now)
{
    uint64_t frame = (now - device->StartedAt) * FB_DISPLAY_REFRESH_HZ / NSEC_PER_SEC;

    return device->StartedAt + (frame + 1U) * NSEC_PER_SEC / FB_DISPLAY_REFRESH_HZ;
}

static oserr_t
__DescribeOutput(
    _In_  void*                     context,
    _In_  uint32_t                  output,
    _Out_ struct DisplayOutputInfo* infoOut)
{
    (void)context;
    if (output != 0U) {
        return OS_ENOENT;
    }
    *infoOut = (struct DisplayOutputInfo) {
        .State = DisplayOutputConnected,
        .ModeCount = 1U,
        .ListNumber = FB_DISPLAY_MODE_LIST
    };
    return OS_EOK;
}

static oserr_t
__DescribeMode(
    _In_  void*               context,
    _In_  uint32_t            output,
    _In_  uint32_t            index,
    _Out_ struct DisplayMode* modeOut)
{
    struct FbDisplayDevice* device = context;

    if (output != 0U || index != 0U) {
        return OS_ENOENT;
    }
    *modeOut = (struct DisplayMode) {
        .Width = device->Framebuffer.Width,
        .Height = device->Framebuffer.Height,
        .RefreshRate = FB_DISPLAY_REFRESH_HZ * 1000U,
        .Flags = DISPLAY_MODE_PREFERRED
    };
    return OS_EOK;
}

static oserr_t
__CreateImage(
    _In_  void*                                 context,
    _In_  const struct DisplayImageDescription* description,
    _In_  uint64_t                              size,
    _In_  uint64_t                              receiver,
    _Out_ struct DisplayImageStorage*           storageOut)
{
    (void)context;
    (void)description;
    return FbDisplayStorageCreate(size, receiver, storageOut);
}

static oserr_t
__DestroyImage(
    _In_ void*                             context,
    _In_ const struct DisplayImageStorage* storage)
{
    (void)context;
    return FbDisplayStorageDestroy(storage->Storage);
}

static oserr_t
__ShareImage(
    _In_  void*                             context,
    _In_  const struct DisplayImageStorage* storage,
    _Out_ GrantToken_t*                     tokenOut)
{
    (void)context;
    return FbDisplayStorageShare(storage->Storage, tokenOut);
}

static oserr_t
__UnshareImage(
    _In_ void*                             context,
    _In_ const struct DisplayImageStorage* storage,
    _In_ const GrantToken_t*               token)
{
    (void)context;
    (void)storage;
    return FbDisplayStorageUnshare(token);
}

// Keeps a list for the worker, which decides when it is shown. The description of the
// image is only valid during the call, so what the copy needs is taken from it.
static oserr_t
__KeepList(
    _In_ struct FbDisplayDevice*      device,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct FbDisplayOutput* state = &device->Output;
    struct FbDisplayImage*  image;

    if (output != 0U) {
        return OS_ENOENT;
    }
    if (state->ListState != FbDisplayListNone) {
        return OS_EBUSY;
    }

    state->Next = (struct FbDisplayPicture) { 0 };
    if (scanout != NULL) {
        image = scanout->Storage;
        state->Next.Pixels = (const uint8_t*)SHMBuffer(&image->Memory) + scanout->Description->Offset;
        state->Next.Stride = scanout->Description->Stride;
    }
    state->Sequence = sequence;
    state->ListState = FbDisplayListGiven;
    device->WakeWorker();
    return OS_EOK;
}

// There is one mode, so a list with a mode is the same as a present. The firmware's
// output cannot be turned off. It shows black in place of that.
static oserr_t
__Apply(
    _In_ void*                        context,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    if (scanout != NULL && scanout->ModeIndex != 0U) {
        return OS_ENOENT;
    }
    return __KeepList(context, output, scanout, sequence);
}

static oserr_t
__Present(
    _In_ void*                        context,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    if (scanout == NULL) {
        return OS_EINVALPARAMS;
    }
    return __KeepList(context, output, scanout, sequence);
}

static void
__UpdateRows(
    _In_ void*    context,
    _In_ uint32_t output,
    _In_ uint32_t firstRow,
    _In_ uint32_t rowCount)
{
    struct FbDisplayDevice* device = context;
    struct FbDisplayOutput* state = &device->Output;
    uint32_t                end = firstRow + rowCount;

    // There is one output, and the caller has checked the rows.
    (void)output;
    if (state->ChangedCount != 0) {
        if (state->ChangedFirst + state->ChangedCount > end) {
            end = state->ChangedFirst + state->ChangedCount;
        }
        if (state->ChangedFirst < firstRow) {
            firstRow = state->ChangedFirst;
        }
    }
    state->ChangedFirst = firstRow;
    state->ChangedCount = end - firstRow;
    device->WakeWorker();
}

static const struct DisplayBackendOps g_backendOps = {
    .DescribeOutput = __DescribeOutput,
    .DescribeMode = __DescribeMode,
    .CreateImage = __CreateImage,
    .DestroyImage = __DestroyImage,
    .ShareImage = __ShareImage,
    .UnshareImage = __UnshareImage,
    .Apply = __Apply,
    .Present = __Present,
    .UpdateRows = __UpdateRows
};

oserr_t
FbDisplayServiceStart(
    _In_ struct FbDisplayDevice* device)
{
    struct DisplayDeviceInfo info = {
        .DeviceId = device->DeviceId,
        .DeviceGeneration = device->StartedAt != 0 ? device->StartedAt : 1ULL,
        .Backend = DisplayBackendFirmware,
        .MaxSessions = DISPLAY_MAX_SESSIONS,
        .OutputCount = 1U,
        .MaxImagesPerSession = DISPLAY_MAX_IMAGES,
        .MaxImageBytes = FB_DISPLAY_MAX_IMAGE_BYTES,

        // The alpha of an ARGB image has no effect. Its colors are premultiplied, and
        // nothing lies behind the image.
        .Formats = DISPLAY_KNOWN_FORMATS,
        .StrideAlignment = FB_DISPLAY_STRIDE_ALIGNMENT
    };
    struct DisplayBackend backend = {
        .Ops = &g_backendOps,
        .RenderSources = NULL,
        .Device = device
    };
    struct DisplaySessionHandleOps handles = FbDisplaySessionHandleCalls(device);
    oserr_t                        status;

    device->Output = (struct FbDisplayOutput) { 0 };
    status = DisplayServiceCreate(
        &info,
        &backend,
        DisplayCapabilityControlCheck(),
        &handles,
        DisplayProtocolEvents(),
        &device->Display
    );
    if (status != OS_EOK) {
        ERROR("fb-display %u: creating the display service failed: %u", device->DeviceId, status);
        return status;
    }
    device->ServiceStep = FbDisplayServiceCreated;

    status = DisplayProtocolAttach(device->Server, device->Display, device->Authenticate, device->ModuleLock);
    if (status != OS_EOK) {
        ERROR("fb-display %u: attaching the display contract failed: %u", device->DeviceId, status);
        return status;
    }
    device->ServiceStep = FbDisplayServiceAttached;
    return OS_EOK;
}

oserr_t
FbDisplayServiceStop(
    _In_ struct FbDisplayDevice* device)
{
    oserr_t status;

    if (device->ServiceStep == FbDisplayServiceAttached) {
        status = DisplayProtocolDetach(device->Server);
        if (status != OS_EOK) {
            ERROR("fb-display %u: detaching the display contract failed: %u", device->DeviceId, status);
            return status;
        }
        device->ServiceStep = FbDisplayServiceCreated;
    }

    if (device->ServiceStep == FbDisplayServiceCreated) {
        status = DisplayServiceDestroy(device->Display);
        if (status == OS_EBUSY) {
            return status;
        }
        if (status != OS_EOK) {
            ERROR("fb-display %u: destroying the display service failed: %u", device->DeviceId, status);
            return status;
        }
        device->Display = NULL;
        device->ServiceStep = FbDisplayServiceNone;
    }
    return OS_EOK;
}

/**
 * @brief Copies the image of the waiting list to the framebuffer, then reports the list.
 * @param now The time of the step.
 * @return The time after the copy. The picture is on the screen from then on.
 */
static uint64_t
__ShowList(
    _In_ struct FbDisplayDevice* device,
    _In_ uint64_t                now)
{
    struct FbDisplayOutput* state = &device->Output;
    uint64_t                shownAt;
    oserr_t                 status;

    FbDisplayFramebufferWrite(&device->Framebuffer, &state->Next, 0U, device->Framebuffer.Height);

    // The rows that waited belong to the picture before this one.
    state->Shown = state->Next;
    state->ChangedCount = 0;
    state->ListState = FbDisplayListNone;

    status = FbDisplayReadClock(&shownAt);
    if (status != OS_EOK) {
        WARNING_ONCE(fb_display_shown_clock,
                     "fb-display: reading the clock after a copy failed: %u, the time before it is used", status);
        shownAt = now;
    }

    // The report can free the image that was on the screen before.
    status = DisplayServiceListTaken(device->Display, 0U, state->Sequence, shownAt);
    if (status != OS_EOK) {
        ERROR("fb-display %u: reporting list %llu failed: %u",
              device->DeviceId, (unsigned long long)state->Sequence, status);
    }
    return shownAt;
}

void
FbDisplayServiceStep(
    _In_ struct FbDisplayDevice* device,
    _In_ uint64_t                now)
{
    struct FbDisplayOutput* state = &device->Output;
    oserr_t                 status;

    if (device->Display == NULL) {
        return;
    }

    if (state->ListState == FbDisplayListTimed && now >= state->ShowAt) {
        now = __ShowList(device, now);
    }

    // A list that has just been shown needs no rows. Otherwise they are copied at once,
    // also while a list waits, as the console is on the screen until then.
    if (state->ChangedCount != 0) {
        FbDisplayFramebufferWrite(&device->Framebuffer, &state->Shown, state->ChangedFirst, state->ChangedCount);
        state->ChangedCount = 0;
    }

    // A session that waited for the list can end now, and the console can come back. Both
    // can give the next list.
    status = DisplayServiceCollect(device->Display);
    if (status != OS_EOK) {
        WARNING_ONCE(fb_display_collect, "fb-display: work that waited for a list failed: %u", status);
    }

    if (state->ListState == FbDisplayListGiven) {
        state->ShowAt = __NextFrame(device, now);
        state->ListState = FbDisplayListTimed;
    }
}

bool
FbDisplayServiceHasDeadline(
    _In_  const struct FbDisplayDevice* device,
    _Out_ uint64_t*                     untilOut)
{
    if (device->Output.ListState != FbDisplayListTimed) {
        return false;
    }
    *untilOut = device->Output.ShowAt;
    return true;
}
