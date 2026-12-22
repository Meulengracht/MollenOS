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
 * bcm-display service glue connecting display-common to the BCM2711/BCM2712
 * hardware backend, the scanout storage allocator, the render source calls
 * of render.c and the session handle calls of session_handle.c.
 */

#include <ddk/utils.h>
#include <os/time.h>

#include "device.h"

static int
__SlotIndexFromWord(
    _In_ uint32_t slotWord)
{
    if (slotWord == BCM_DISPLAY_DLIST_SLOT_0) {
        return 0;
    }
    if (slotWord == BCM_DISPLAY_DLIST_SLOT_1) {
        return 1;
    }
    return -1;
}

// Milliseconds from the last output start to now. The worker reads the clock
// before it takes the module lock, so its time can lie a little before a
// start made while it waited. That case counts as 0 ms.
static uint64_t
__MsSinceOutputStart(
    _In_ const struct BcmDisplayOutputState* outState,
    _In_ uint64_t                            now)
{
    if (now <= outState->OutputStartedAt) {
        return 0;
    }
    return (now - outState->OutputStartedAt) / NSEC_PER_MSEC;
}

// Notes the time of an output start, so the worker can tell when the first
// frame interrupt arrives and how many arrive after it. When the clock
// cannot be read, the next worker run notes its own time instead.
static void
__NoteOutputStart(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayOutputState* outState = &device->Output;
    OSTimestamp_t                 time;
    oserr_t                       status;

    outState->FramesSinceStart = 0;
    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        ERROR("bcm-display: reading the clock at the output start failed: %u, "
              "the first frame is timed from the next worker run", status);
        outState->FrameWatch = BcmDisplayFramesStartNotTimed;
        return;
    }
    outState->OutputStartedAt = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    outState->FrameWatch = BcmDisplayFramesWaiting;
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
    infoOut->State = DisplayOutputConnected;
    infoOut->ModeCount = 1U;
    return OS_EOK;
}

static oserr_t
__DescribeMode(
    _In_  void*               context,
    _In_  uint32_t            output,
    _In_  uint32_t            index,
    _Out_ struct DisplayMode* modeOut)
{
    const struct BcmDisplayTiming* mode = BcmDisplayFixedMode1080p60();

    (void)context;
    if (output != 0U || index != 0U) {
        return OS_ENOENT;
    }
    modeOut->Width = mode->HActive;
    modeOut->Height = mode->VActive;
    modeOut->RefreshRate = mode->RefreshMillihertz;
    modeOut->Flags = 0U;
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
    struct BcmDisplayDevice* device = context;

    (void)description;
    return BcmDisplayStorageCreate(device->Dma, device->Backing, size, receiver, storageOut);
}

static oserr_t
__DestroyImage(
    _In_ void*                             context,
    _In_ const struct DisplayImageStorage* storage)
{
    (void)context;
    if (storage == NULL || storage->Storage == NULL) {
        return OS_EINVALPARAMS;
    }
    return BcmDisplayStorageDestroy((struct BcmDisplayImage*)storage->Storage);
}

static oserr_t
__ShareImage(
    _In_  void*                             context,
    _In_  const struct DisplayImageStorage* storage,
    _Out_ GrantToken_t*                     tokenOut)
{
    (void)context;
    if (storage == NULL || storage->Storage == NULL) {
        return OS_EINVALPARAMS;
    }
    return BcmDisplayStorageShare((struct BcmDisplayImage*)storage->Storage, tokenOut);
}

static oserr_t
__UnshareImage(
    _In_ void*                             context,
    _In_ const struct DisplayImageStorage* storage,
    _In_ const GrantToken_t*               token)
{
    (void)context;
    (void)storage;
    return BcmDisplayStorageUnshare(token);
}

static oserr_t
__SubmitScanout(
    _In_ struct BcmDisplayDevice*     device,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence,
    _In_ bool                         allowEnable)
{
    struct BcmDisplayOutputState* outState = &device->Output;
    struct BcmDisplayImage*       image = scanout->Storage;
    struct BcmDisplayPlane        plane;
    uint32_t                      slotWord = 0;
    bool                          outputStarted = false;
    int                           nextSlotIdx;
    oserr_t                       status;
    oserr_t                       endStatus;

    if (output != 0U || scanout->ModeIndex != 0U) {
        return OS_ENOENT;
    }
    if (image == NULL || scanout->Description == NULL) {
        return OS_EINVALPARAMS;
    }
    if (outState->PendingAction != BcmDisplayPendingNone) {
        return OS_EBUSY;
    }

    nextSlotIdx = (int)(device->Hw->NextSlotIndex & 1U);
    status = BcmDisplayStorageBeginUse(image, &outState->SlotUses[nextSlotIdx]);
    if (status != OS_EOK) {
        ERROR("bcm-display: beginning scanout DMA use failed: %u", status);
        return status;
    }

    plane = (struct BcmDisplayPlane) {
        .Format = scanout->Description->Format,
        .Width = scanout->Description->Width,
        .Height = scanout->Description->Height,
        .Stride = scanout->Description->Stride,
        .DeviceAddress = image->DeviceAddress + scanout->Description->Offset
    };

    if (device->Hw->OutputState == BcmDisplayOutputOff) {
        if (!allowEnable) {
            endStatus = BcmDisplayStorageEndUse(&outState->SlotUses[nextSlotIdx]);
            if (endStatus != OS_EOK) {
                ERROR("bcm-display: ending unused DMA token failed: %u", endStatus);
            }
            return OS_EBUSY;
        }
        status = device->Hw->Ops->EnableOutput(device->Hw, &plane, &slotWord);
        outputStarted = true;
    } else {
        status = device->Hw->Ops->Present(device->Hw, &plane, &slotWord);
    }

    if (status != OS_EOK) {
        ERROR("bcm-display: submitting scanout list failed: %u", status);
        endStatus = BcmDisplayStorageEndUse(&outState->SlotUses[nextSlotIdx]);
        if (endStatus != OS_EOK) {
            ERROR("bcm-display: ending DMA use after submit failure failed: %u", endStatus);
        }
        return status;
    }
    if (outputStarted) {
        __NoteOutputStart(device);
    }

    outState->PendingAction = BcmDisplayPendingScanout;
    outState->PendingSlotIdx = __SlotIndexFromWord(slotWord);
    outState->PendingSlotWord = slotWord;
    outState->PendingSequence = sequence;
    outState->PendingCheck = BcmDisplayPendingNotSeen;
    if (device->WakeWorker != NULL) {
        device->WakeWorker();
    }
    return OS_EOK;
}

static oserr_t
__Apply(
    _In_ void*                        context,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct BcmDisplayDevice*      device = context;
    struct BcmDisplayOutputState* outState = &device->Output;
    oserr_t                       status;
    oserr_t                       endStatus;

    if (output != 0U) {
        return OS_ENOENT;
    }
    if (scanout != NULL) {
        return __SubmitScanout(device, output, scanout, sequence, true);
    }
    if (outState->PendingAction != BcmDisplayPendingNone) {
        return OS_EBUSY;
    }

    status = device->Hw->Ops->DisableOutput(device->Hw);
    if (status != OS_EOK) {
        ERROR("bcm-display: DisableOutput failed: %u", status);
        return status;
    }

    for (int i = 0; i < 2; i++) {
        endStatus = BcmDisplayStorageEndUse(&outState->SlotUses[i]);
        if (endStatus != OS_EOK) {
            ERROR("bcm-display: ending DMA use for slot %d on disable failed: %u", i, endStatus);
        }
    }
    outState->ActiveSlotIdx = -1;
    outState->FrameWatch = BcmDisplayFramesOff;
    outState->PendingAction = BcmDisplayPendingDisable;
    outState->PendingSlotIdx = -1;
    outState->PendingSlotWord = 0U;
    outState->PendingSequence = sequence;
    if (device->WakeWorker != NULL) {
        device->WakeWorker();
    }
    return OS_EOK;
}

static oserr_t
__Present(
    _In_ void*                        context,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct BcmDisplayDevice* device = context;

    if (scanout == NULL) {
        return OS_EINVALPARAMS;
    }
    return __SubmitScanout(device, output, scanout, sequence, false);
}

static const struct DisplayBackendOps g_displayBackendOps = {
    .DescribeOutput = __DescribeOutput,
    .DescribeMode = __DescribeMode,
    .CreateImage = __CreateImage,
    .DestroyImage = __DestroyImage,
    .ShareImage = __ShareImage,
    .UnshareImage = __UnshareImage,
    .Apply = __Apply,
    .Present = __Present
};

oserr_t
BcmDisplayServiceStart(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now)
{
    struct DisplayDeviceInfo info = {
        .DeviceId = device->Nodes[BcmDisplayNodeHvs]->Base.Id,
        .DeviceGeneration = now != 0 ? now : 1ULL,
        .Backend = device->SoC == BcmDisplaySoCBcm2711
            ? DisplayBackendBcm2711
            : DisplayBackendBcm2712,
        .MaxSessions = DISPLAY_MAX_SESSIONS,
        .OutputCount = 1U,
        .MaxImagesPerSession = DISPLAY_MAX_IMAGES,
        .MaxImageBytes = BCM_DISPLAY_MAX_IMAGE_BYTES,
        .Formats = DISPLAY_KNOWN_FORMATS,
        .StrideAlignment = BCM_DISPLAY_STRIDE_ALIGNMENT
    };
    struct DisplayBackend backend = {
        .Ops = &g_displayBackendOps,
        .RenderSources = BcmDisplayRenderSourceOps(),
        .Device = device
    };
    struct DisplaySessionHandleOps handles = BcmDisplaySessionHandleCalls(device);
    oserr_t                        status;
    oserr_t                        undoStatus;

    device->Output.ActiveSlotIdx = -1;
    device->Output.PendingSlotIdx = -1;
    device->Output.PendingAction = BcmDisplayPendingNone;
    device->Output.FrameWatch = BcmDisplayFramesOff;

    status = DisplayServiceCreate(
        &info,
        &backend,
        DisplayCapabilityControlCheck(),
        &handles,
        DisplayProtocolEvents(),
        &device->Display
    );
    if (status != OS_EOK) {
        ERROR("bcm-display: DisplayServiceCreate failed: %u", status);
        return status;
    }
    device->ServiceStep = BcmDisplayServiceCreated;

    status = DisplayProtocolAttach(device->Server, device->Display, device->Authenticate);
    if (status != OS_EOK) {
        ERROR("bcm-display: DisplayProtocolAttach failed: %u", status);
        undoStatus = DisplayServiceDestroy(device->Display);
        if (undoStatus != OS_EOK) {
            ERROR("bcm-display: destroying display service after attach failure failed: %u", undoStatus);
        } else {
            device->Display = NULL;
            device->ServiceStep = BcmDisplayServiceNone;
        }
        return status;
    }
    device->ServiceStep = BcmDisplayServiceAttached;
    return OS_EOK;
}

oserr_t
BcmDisplayServiceStop(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    if (device->ServiceStep == BcmDisplayServiceAttached) {
        status = DisplayProtocolDetach(device->Server);
        if (status != OS_EOK) {
            ERROR("bcm-display: DisplayProtocolDetach failed: %u", status);
            return status;
        }
        device->ServiceStep = BcmDisplayServiceCreated;
    }

    if (device->ServiceStep == BcmDisplayServiceCreated) {
        status = DisplayServiceDestroy(device->Display);
        if (status == OS_EBUSY) {
            return status;
        }
        if (status != OS_EOK) {
            ERROR("bcm-display: DisplayServiceDestroy failed: %u", status);
            return status;
        }
        device->Display = NULL;
        device->ServiceStep = BcmDisplayServiceNone;
    }
    return OS_EOK;
}

// Adds the frame interrupts of one worker run to the count of the output
// and logs one line when the first frame interrupt after an output start
// arrives. That line shows that the pixel valve runs.
static void
__CountFrames(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint32_t                 frames,
    _In_ uint64_t                 now)
{
    struct BcmDisplayOutputState* outState = &device->Output;

    if (outState->FrameWatch == BcmDisplayFramesOff) {
        return;
    }
    if (outState->FrameWatch == BcmDisplayFramesStartNotTimed) {
        outState->OutputStartedAt = now;
        outState->FrameWatch = BcmDisplayFramesWaiting;
    }

    outState->FramesSinceStart += frames;
    if (outState->FrameWatch == BcmDisplayFramesWaiting && frames != 0) {
        outState->FrameWatch = BcmDisplayFramesArriving;
        NOTICE("bcm-display: first frame interrupt %llu ms after the output start",
               (unsigned long long)__MsSinceOutputStart(outState, now));
    }
}

// Logs the report of a display list the scaler has not taken within
// BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS. The first line names the list, the list
// word the scaler reads and the registers both SoCs have. The next lines
// give the frame interrupt count and the first reading of the registers that
// move while frames run, then the backend's text about the scaler and pixel
// valve, then about HDMI.
static void
__ReportFirstSample(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now)
{
    struct BcmDisplayOutputState* outState = &device->Output;
    struct BcmDisplayHwState      state;
    unsigned long long            sequence = (unsigned long long)outState->PendingSequence;
    uint32_t                      list = outState->PendingSlotWord;
    uint64_t                      waitedMs;
    oserr_t                       status;

    // A failed reading ends the report, so no second sample follows it.
    outState->PendingCheck = BcmDisplayPendingReported;
    waitedMs = (now - outState->PendingSince) / NSEC_PER_MSEC;

    status = device->Hw->Ops->DumpState(device->Hw, &state);
    if (status != OS_EOK) {
        ERROR("bcm-display: list %u (sequence %llu) not taken after %llu ms, reading the scaler state failed: %u",
              list, sequence, (unsigned long long)waitedMs, status);
        return;
    }
    ERROR("bcm-display: list %u (sequence %llu) not taken after %llu ms: active %u, "
          "HVS ctrl 0x%08x stat 0x%08x head %u, PV ctrl 0x%08x vctrl 0x%08x int 0x%08x, "
          "HDMI sched 0x%08x fifo 0x%08x",
          list, sequence, (unsigned long long)waitedMs, state.ScalerActiveList,
          state.ScalerChannelControl, state.ScalerChannelStatus, state.ScalerListHead,
          state.PvControl, state.PvVControl, state.PvIntStatus,
          state.HdmiScheduler, state.HdmiFifo);
    ERROR("bcm-display: list %u (sequence %llu) sample 1: frame interrupts %llu in %llu ms since the output start, %s",
          list, sequence, (unsigned long long)outState->FramesSinceStart,
          (unsigned long long)__MsSinceOutputStart(outState, now), state.Moving);
    ERROR("bcm-display: list %u (sequence %llu) scaler and pixel valve: %s", list, sequence, state.Feed);
    ERROR("bcm-display: list %u (sequence %llu) HDMI: %s", list, sequence, state.Encoder);

    outState->FirstSampleAt = now;
    outState->PendingCheck = BcmDisplayPendingFirstSampleLogged;
}

// Logs the second reading of the registers that move while frames run, so
// the two readings tell whether the scaler and the pixel valve still move.
static void
__ReportSecondSample(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now)
{
    struct BcmDisplayOutputState* outState = &device->Output;
    struct BcmDisplayHwState      state;
    unsigned long long            sequence = (unsigned long long)outState->PendingSequence;
    uint32_t                      list = outState->PendingSlotWord;
    uint64_t                      afterMs;
    oserr_t                       status;

    outState->PendingCheck = BcmDisplayPendingReported;
    afterMs = (now - outState->FirstSampleAt) / NSEC_PER_MSEC;

    status = device->Hw->Ops->DumpState(device->Hw, &state);
    if (status != OS_EOK) {
        ERROR("bcm-display: list %u (sequence %llu) sample 2 (%llu ms later), "
              "reading the scaler state failed: %u",
              list, sequence, (unsigned long long)afterMs, status);
        return;
    }
    ERROR("bcm-display: list %u (sequence %llu) sample 2 (%llu ms later): "
          "frame interrupts %llu in %llu ms since the output start, %s",
          list, sequence, (unsigned long long)afterMs, (unsigned long long)outState->FramesSinceStart,
          (unsigned long long)__MsSinceOutputStart(outState, now), state.Moving);
}

// Checks a display list the scaler has not taken yet. The time counts from
// the first worker run that saw the list. After BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS
// the worker logs the report with a first register reading, and at least
// BCM_DISPLAY_SECOND_SAMPLE_DELAY_NS later, on a later run, one line with a
// second reading. The pending list itself stays as it is, and the worker
// keeps checking it.
static void
__CheckPendingList(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now)
{
    struct BcmDisplayOutputState* outState = &device->Output;

    switch (outState->PendingCheck) {
        case BcmDisplayPendingNotSeen:
            outState->PendingSince = now;
            outState->PendingCheck = BcmDisplayPendingTiming;
            break;
        case BcmDisplayPendingTiming:
            if (now - outState->PendingSince >= BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS) {
                __ReportFirstSample(device, now);
            }
            break;
        case BcmDisplayPendingFirstSampleLogged:
            if (now - outState->FirstSampleAt >= BCM_DISPLAY_SECOND_SAMPLE_DELAY_NS) {
                __ReportSecondSample(device, now);
            }
            break;
        case BcmDisplayPendingReported:
            break;
    }
}

void
BcmDisplayServiceStep(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now)
{
    struct BcmDisplayOutputState* outState = &device->Output;
    uint32_t                      frames;
    uint32_t                      activeList = 0;
    uint64_t                      sequence;
    int                           retiredSlot;
    oserr_t                       status;

    if (device->Display == NULL || device->Hw == NULL) {
        return;
    }

    frames = BcmDisplayInterruptTake(device);
    __CountFrames(device, frames, now);
    if (outState->PendingAction == BcmDisplayPendingDisable) {
        sequence = outState->PendingSequence;
        outState->PendingAction = BcmDisplayPendingNone;
        status = DisplayServiceListTaken(device->Display, 0U, sequence, now);
        if (status != OS_EOK) {
            ERROR("bcm-display: reporting disable completion failed: %u", status);
        }
    } else if (outState->PendingAction == BcmDisplayPendingScanout) {
        status = device->Hw->Ops->ReadActiveList(device->Hw, &activeList);
        if (status != OS_EOK) {
            WARNING_ONCE(bcm_display_read_active,
                         "bcm-display: ReadActiveList failed: %u", status);
        } else if (activeList == outState->PendingSlotWord) {
            retiredSlot = outState->ActiveSlotIdx;
            if (retiredSlot >= 0 && retiredSlot != outState->PendingSlotIdx) {
                status = BcmDisplayStorageEndUse(&outState->SlotUses[retiredSlot]);
                if (status != OS_EOK) {
                    ERROR("bcm-display: ending retired slot %d DMA use failed: %u", retiredSlot, status);
                }
            }
            outState->ActiveSlotIdx = outState->PendingSlotIdx;
            sequence = outState->PendingSequence;
            outState->PendingAction = BcmDisplayPendingNone;
            outState->PendingSlotIdx = -1;
            outState->PendingSlotWord = 0U;

            status = DisplayServiceListTaken(device->Display, 0U, sequence, now);
            if (status != OS_EOK) {
                ERROR("bcm-display: reporting scanout completion failed: %u", status);
            }
        }
        if (outState->PendingAction == BcmDisplayPendingScanout) {
            __CheckPendingList(device, now);
        }
    }

    // A held present can only be given once the scaler took the list before
    // it, so the check comes after the report above. display-common logs a
    // present the backend refused, and drops it.
    status = DisplayServiceRenderProgress(device->Display, now);
    if (status != OS_EOK) {
        ERROR("bcm-display: giving a held present to the scaler failed: %u", status);
    }

    status = DisplayServiceCollect(device->Display);
    if (status != OS_EOK) {
        WARNING_ONCE(bcm_display_collect,
                     "bcm-display: DisplayServiceCollect reported %u", status);
    }

    // The step may have read a record, given a held present or found a new
    // one, so the render wait job looks at what is held now.
    BcmDisplayRenderWaitStepped(device);
}

bool
BcmDisplayServiceNeedsPoll(
    _In_ struct BcmDisplayDevice* device)
{
    struct DisplayRenderWait wait;

    if (device->Output.PendingAction != BcmDisplayPendingNone) {
        return true;
    }
    if (device->Display == NULL) {
        return false;
    }

    // While the render wait job works, it wakes the worker when a held
    // present's record changes or its deadline passes, so no poll is needed.
    // After a failed futex call the worker polls a held present every
    // BCM_DISPLAY_POLL_PERIOD_NS until its jobs ended or its deadline passed.
    // The deadline is 2 seconds away, so the period always comes first.
    if (!DisplayServiceRenderWaiting(device->Display, &wait)) {
        return false;
    }
    return !BcmDisplayRenderWaitWorks(device);
}
