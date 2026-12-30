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
 * VirtIO-GPU mode discovery and hotplug
 * - Queries GET_DISPLAY_INFO and optional GET_EDID, builds deduplicated mode
 *   lists with ddk-edid, bumps ListNumber on change and notifies display-common.
 */

#include <ddk/edid/edid.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

#include "device.h"

static bool
__ModeFits(
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    uint64_t rowBytes;

    if (width == 0 || height == 0) {
        return false;
    }
    rowBytes = (uint64_t)width * DISPLAY_BYTES_PER_PIXEL;
    if (rowBytes > VIRTIO_GPU_MAX_IMAGE_BYTES) {
        return false;
    }
    return height <= VIRTIO_GPU_MAX_IMAGE_BYTES / rowBytes;
}

static bool
__HasMode(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count,
    _In_ uint32_t                  width,
    _In_ uint32_t                  height,
    _In_ uint32_t                  refreshRate)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        if (modes[i].Width == width &&
            modes[i].Height == height &&
            modes[i].RefreshRate == refreshRate) {
            return true;
        }
    }
    return false;
}

static void
__AppendMode(
    _InOut_ struct DisplayMode* modes,
    _InOut_ uint32_t*           count,
    _In_    uint32_t            width,
    _In_    uint32_t            height,
    _In_    uint32_t            refreshRate,
    _In_    uint32_t            flags)
{
    if (*count >= VIRTIO_GPU_MAX_MODES || !__ModeFits(width, height)) {
        return;
    }
    if (__HasMode(modes, *count, width, height, refreshRate)) {
        return;
    }
    modes[*count].Width = width;
    modes[*count].Height = height;
    modes[*count].RefreshRate = refreshRate;
    modes[*count].Flags = flags;
    (*count)++;
}

static uint32_t
__NextListNumber(
    _InOut_ struct VirtioGpuDevice* device)
{
    device->NextListNumber++;
    if (device->NextListNumber == 0) {
        device->NextListNumber = 1U;
    }
    return device->NextListNumber;
}

static void
__BuildModesFromEdid(
    _In_    struct VirtioGpuDevice* device,
    _In_    uint32_t                outputIndex,
    _InOut_ struct DisplayMode*     modes,
    _InOut_ uint32_t*               count)
{
    VirtioGpuRespEdid_t* edidResp = NULL;
    EdidMonitor_t*       monitor = NULL;
    uint32_t             blockCount;
    uint32_t             i;
    bool                 hasPreferred;
    oserr_t              status;

    // EdidMonitor_t (~8 KiB) and VirtioGpuRespEdid_t (~1 KiB) are allocated on
    // the heap because module job stacks are 16 KiB.
    monitor = calloc(1, sizeof(*monitor));
    if (monitor == NULL) {
        WARNING("virtio-gpu: no memory for EDID monitor parser");
        return;
    }

    hasPreferred = (*count > 0 && (modes[0].Flags & DISPLAY_MODE_PREFERRED) != 0);
    if ((device->Features & VIRTIO_GPU_F_EDID) != 0) {
        edidResp = calloc(1, sizeof(*edidResp));
        if (edidResp != NULL) {
            status = VirtioGpuCmdGetEdid(device, outputIndex, edidResp);
            if (status == OS_EOK && edidResp->Size >= EDID_BLOCK_BYTES &&
                edidResp->Size <= sizeof(edidResp->Edid)) {
                blockCount = edidResp->Size / EDID_BLOCK_BYTES;
                if (blockCount > EDID_MAX_BLOCKS) {
                    blockCount = EDID_MAX_BLOCKS;
                }
                status = EdidParse(edidResp->Edid, blockCount, monitor);
                if (status != OS_EOK) {
                    WARNING("virtio-gpu: parsing EDID for output %u failed: %u", outputIndex, status);
                    monitor->ModeCount = 0;
                }
            }
            free(edidResp);
        }
    }

    if (monitor->ModeCount == 0 && *count == 0) {
        status = EdidGetFallback(monitor);
        if (status != OS_EOK) {
            WARNING("virtio-gpu: getting fallback modes for output %u failed: %u", outputIndex, status);
            free(monitor);
            return;
        }
    }

    for (i = 0; i < monitor->ModeCount; i++) {
        const EdidMode_t* edidMode = &monitor->Modes[i];
        uint32_t          flags = 0;

        if (!hasPreferred && edidMode->Preferred) {
            flags = DISPLAY_MODE_PREFERRED;
            hasPreferred = true;
        }
        __AppendMode(
            modes,
            count,
            edidMode->Timing.HActive,
            edidMode->Timing.VActive,
            edidMode->Timing.RefreshMillihertz,
            flags
        );
    }

    if (*count > 0 && !hasPreferred) {
        modes[0].Flags |= DISPLAY_MODE_PREFERRED;
    }
    free(monitor);
}

static bool
__SameModeList(
    _In_ const struct DisplayMode* left,
    _In_ uint32_t                  leftCount,
    _In_ const struct DisplayMode* right,
    _In_ uint32_t                  rightCount)
{
    if (leftCount != rightCount) {
        return false;
    }
    return memcmp(left, right, (size_t)leftCount * sizeof(*left)) == 0;
}

oserr_t
VirtioGpuRefreshOutputs(
    _InOut_ struct VirtioGpuDevice* device,
    _In_    bool                    notifyClients)
{
    VirtioGpuRespDisplayInfo_t* info = NULL;
    struct DisplayMode          newModes[VIRTIO_GPU_MAX_MODES];
    struct VirtioGpuOutput*     output;
    enum DisplayOutputState     newState;
    uint32_t                    newCount;
    uint32_t                    i;
    bool                        modesChanged;
    bool                        stateChanged;
    oserr_t                     status;

    info = calloc(1, sizeof(*info));
    if (info == NULL) {
        ERROR("virtio-gpu: no memory for display info response");
        return OS_EOOM;
    }

    status = VirtioGpuCmdGetDisplayInfo(device, info);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: GET_DISPLAY_INFO failed: %u", status);
        free(info);
        return status;
    }

    for (i = 0; i < device->OutputCount; i++) {
        output = &device->Outputs[i];
        memset(newModes, 0, sizeof(newModes));
        newCount = 0;

        if (info->Pmodes[i].Enabled != 0 &&
            __ModeFits(info->Pmodes[i].Rect.Width, info->Pmodes[i].Rect.Height)) {
            newState = DisplayOutputConnected;
            __AppendMode(
                newModes,
                &newCount,
                info->Pmodes[i].Rect.Width,
                info->Pmodes[i].Rect.Height,
                VIRTIO_GPU_DEFAULT_REFRESH_MHZ,
                DISPLAY_MODE_PREFERRED
            );
            __BuildModesFromEdid(device, i, newModes, &newCount);
        } else {
            newState = DisplayOutputDisconnected;
            // Keep a valid fallback list so existing mode queries still succeed
            // if a monitor is unplugged before the client re-reads.
            __BuildModesFromEdid(device, i, newModes, &newCount);
        }

        stateChanged = (output->State != newState);
        modesChanged = (output->ListNumber == 0 ||
                        !__SameModeList(output->Modes, output->ModeCount, newModes, newCount));
        if (modesChanged) {
            memcpy(output->Modes, newModes, (size_t)newCount * sizeof(*newModes));
            output->ModeCount = newCount;
            output->ListNumber = __NextListNumber(device);
        }
        output->State = newState;

        if (notifyClients && device->Display != NULL && (stateChanged || modesChanged)) {
            status = DisplayServiceOutputChanged(device->Display, i, output->State);
            if (status != OS_EOK) {
                ERROR("virtio-gpu: reporting output %u change failed: %u", i, status);
            }
        }
    }

    free(info);
    return OS_EOK;
}
