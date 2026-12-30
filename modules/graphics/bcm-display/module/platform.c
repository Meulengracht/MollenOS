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
 * bcm-display platform bring-up and teardown: node matching, DevicePrepare,
 * register mapping, scaler probe, DMA context setup, interrupt registration,
 * hot plug lines, syslog inhibit, firmware display handover and platform
 * callbacks.
 */

#include <ddk/devices/clock.h>
#include <ddk/devices/display_firmware.h>
#include <ddk/devices/resources.h>
#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <string.h>
#include <sys_log_service_client.h>

#include "device.h"

struct __NodeMatch {
    const char*             Compatible;
    enum BcmDisplaySoC      SoC;
    enum BcmDisplayNodeSlot Slot;
};

static const struct __NodeMatch g_nodeMatches[] = {
    { "brcm,bcm2711-hvs",         BcmDisplaySoCBcm2711, BcmDisplayNodeHvs },
    { "brcm,bcm2711-pixelvalve2", BcmDisplaySoCBcm2711, BcmDisplayNodePixelValve },
    { "brcm,bcm2711-hdmi0",       BcmDisplaySoCBcm2711, BcmDisplayNodeHdmi0 },
    { "brcm,bcm2712-hvs",         BcmDisplaySoCBcm2712, BcmDisplayNodeHvs },
    { "brcm,bcm2712-pixelvalve0", BcmDisplaySoCBcm2712, BcmDisplayNodePixelValve },
    { "brcm,bcm2712-hdmi0",       BcmDisplaySoCBcm2712, BcmDisplayNodeHdmi0 }
};

static uuid_t
__NodeId(
    _In_ const struct BcmDisplayDevice* device,
    _In_ enum BcmDisplayNodeSlot        slot)
{
    return device->Nodes[slot]->Base.Id;
}

oserr_t
BcmDisplayClassifyNode(
    _In_  const PlatformDevice_t*  platform,
    _Out_ enum BcmDisplaySoC*      socOut,
    _Out_ enum BcmDisplayNodeSlot* slotOut)
{
    size_t offset = 0;

    if (platform == NULL || socOut == NULL || slotOut == NULL) {
        return OS_EINVALPARAMS;
    }

    while (offset < platform->CompatibleLength) {
        const char* compatible = platform->Compatibles + offset;

        for (size_t i = 0; i < sizeof(g_nodeMatches) / sizeof(g_nodeMatches[0]); i++) {
            if (strcmp(compatible, g_nodeMatches[i].Compatible) == 0) {
                *socOut = g_nodeMatches[i].SoC;
                *slotOut = g_nodeMatches[i].Slot;
                return OS_EOK;
            }
        }
        offset += strlen(compatible) + 1U;
    }
    return OS_ENOENT;
}

static uint32_t
__RegRead(
    _In_ void*    context,
    _In_ uint32_t offset)
{
    return (uint32_t)DeviceIoRead((DeviceIo_t*)context, (size_t)offset, sizeof(uint32_t));
}

static void
__RegWrite(
    _In_ void*    context,
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    oserr_t status;

    status = DeviceIoWrite((DeviceIo_t*)context, (size_t)offset, (size_t)value, sizeof(uint32_t));
    if (status != OS_EOK) {
        WARNING_ONCE(bcm_display_reg_write,
                     "bcm-display: register write at 0x%x failed: %u", offset, status);
    }
}

static struct BcmDisplayRegSpace
__WrapWindow(
    _In_ DeviceIo_t* io)
{
    return (struct BcmDisplayRegSpace) {
        .Read = __RegRead,
        .Write = __RegWrite,
        .Context = io,
        .Length = io->Access.Memory.Length
    };
}

static oserr_t
__SetMinClockRate(
    _In_  void*                  context,
    _In_  enum BcmDisplayClockId clock,
    _In_  uint64_t               hz,
    _Out_ uint64_t*              actualHzOut)
{
    struct BcmDisplayDevice* device = context;
    uuid_t                   nodeId;
    uint32_t                 clockIndex;

    // Firmware clock indices from the Pi 4 and Pi 5 device trees:
    // HVS index 0 = core (fw clock 4), HDMI0 index 0 = HSM (fw clock 13),
    // HDMI0 index 1 = BVB (fw clock 14).
    if (clock == BcmDisplayClockScalerCore) {
        nodeId = __NodeId(device, BcmDisplayNodeHvs);
        clockIndex = 0U;
    } else if (clock == BcmDisplayClockHdmiHsm) {
        nodeId = __NodeId(device, BcmDisplayNodeHdmi0);
        clockIndex = 0U;
    } else if (clock == BcmDisplayClockHdmiBvb) {
        nodeId = __NodeId(device, BcmDisplayNodeHdmi0);
        clockIndex = 1U;
    } else {
        return OS_EINVALPARAMS;
    }

    return DeviceClockSetMinRate(nodeId, clockIndex, hz, actualHzOut);
}

static oserr_t
__ResetHdmi(
    _In_ void* context)
{
    struct BcmDisplayDevice* device = context;

    return DeviceReset(__NodeId(device, BcmDisplayNodeHdmi0));
}

static void
__DelayUs(
    _In_ void*    context,
    _In_ uint32_t microseconds)
{
    OSTimestamp_t start;
    OSTimestamp_t now;
    uint64_t      targetNs;
    uint64_t      elapsedNs;

    (void)context;
    if (microseconds == 0) {
        return;
    }
    if (microseconds >= 1000U) {
        if (usched_job_sleep_us(microseconds) == 0) {
            return;
        }
        WARNING_ONCE(bcm_display_sleep_fail,
                     "bcm-display: usched_job_sleep_us failed: %i", errno);
    }

    if (OSGetTime(OSTimeSource_MONOTONIC, &start) != OS_EOK) {
        return;
    }
    targetNs = (uint64_t)microseconds * NSEC_PER_USEC;
    for (;;) {
        if (OSGetTime(OSTimeSource_MONOTONIC, &now) != OS_EOK) {
            return;
        }
        elapsedNs = (uint64_t)(now.Seconds - start.Seconds) * NSEC_PER_SEC +
                    (uint64_t)now.Nanoseconds - (uint64_t)start.Nanoseconds;
        if (elapsedNs >= targetNs) {
            return;
        }
    }
}

static void
__LogLine(
    _In_ void*       context,
    _In_ const char* line)
{
    (void)context;
    NOTICE("%s", line);
}

static oserr_t
__MapWindow(
    _In_  const struct DeviceResources* resources,
    _In_  uint32_t                      index,
    _In_  size_t                        minBytes,
    _In_  const char*                   name,
    _Out_ DeviceIo_t*                   ioOut)
{
    DeviceIo_t block;
    oserr_t    status;

    if (index >= resources->Count || index >= DEVICE_MAX_REGISTERS) {
        ERROR("bcm-display: %s block (index %u) missing from %u ranges",
              name, index, resources->Count);
        return OS_ENOENT;
    }

    block = resources->Registers[index];
    if (block.Type != DeviceIoMemoryBased || block.Access.Memory.Length < minBytes) {
        ERROR("bcm-display: %s block invalid (type %u, length %llu, need %zu)",
              name, block.Type, (unsigned long long)block.Access.Memory.Length, minBytes);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoAcquire(&block);
    if (status != OS_EOK) {
        ERROR("bcm-display: mapping %s block failed: %u", name, status);
        return status;
    }
    *ioOut = block;
    return OS_EOK;
}

static void
__ReleaseWindow(
    _InOut_ DeviceIo_t* io,
    _In_    const char* name)
{
    oserr_t status;

    if (io->Type != DeviceIoMemoryBased || io->Access.Memory.VirtualBase == 0) {
        return;
    }
    status = DeviceIoRelease(io);
    if (status != OS_EOK) {
        ERROR("bcm-display: releasing %s block failed: %u", name, status);
    }
}

// Asks syslogd to stop drawing on the boot framebuffer and waits for the
// answer, which comes after a draw in progress has ended (design N7).
static oserr_t
__InhibitSysLog(void)
{
    struct vali_link_message msg;
    uuid_t                   syslogId;
    oserr_t                  result = OS_EOK;
    int                      ipcResult;

    syslogId = OSServiceGetSysLog();
    if (syslogId == UUID_INVALID) {
        ERROR("bcm-display: syslog service not available, cannot inhibit framebuffer drawing");
        return OS_ENOENT;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(syslogId);
    ipcResult = sys_log_inhibit(GetGrachtClient(), &msg.base);
    if (ipcResult != 0) {
        ERROR("bcm-display: sending sys_log_inhibit failed: %i", ipcResult);
        return OS_EPROTOCOL;
    }
    ipcResult = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (ipcResult != 0) {
        ERROR("bcm-display: awaiting sys_log_inhibit failed: %i", ipcResult);
        return OS_EPROTOCOL;
    }
    ipcResult = sys_log_inhibit_result(GetGrachtClient(), &msg.base, &result);
    if (ipcResult != 0) {
        ERROR("bcm-display: reading sys_log_inhibit result failed: %i", ipcResult);
        return OS_EPROTOCOL;
    }
    if (result != OS_EOK) {
        ERROR("bcm-display: sys_log_inhibit returned %u", result);
        return result;
    }
    return OS_EOK;
}

// Lets syslogd draw on the boot framebuffer again. Only valid while the
// firmware still drives the display.
static oserr_t
__UninhibitSysLog(void)
{
    struct vali_link_message msg;
    uuid_t                   syslogId;
    int                      ipcResult;

    syslogId = OSServiceGetSysLog();
    if (syslogId == UUID_INVALID) {
        ERROR("bcm-display: syslog service not available, cannot lift the framebuffer inhibit");
        return OS_ENOENT;
    }
    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(syslogId);
    ipcResult = sys_log_uninhibit(GetGrachtClient(), &msg.base);
    if (ipcResult != 0) {
        ERROR("bcm-display: sending sys_log_uninhibit failed: %i", ipcResult);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static oserr_t
__CreateHardware(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayHwConfig config = {
        .Scaler = __WrapWindow(&device->Io.Scaler),
        .PixelValve = __WrapWindow(&device->Io.PixelValve),
        .Hdmi = {
            .Hdmi = __WrapWindow(&device->Io.Hdmi),
            .Dvp = __WrapWindow(&device->Io.Dvp),
            .Phy = __WrapWindow(&device->Io.Phy),
            .Rm = __WrapWindow(&device->Io.Rm),
            .Packet = __WrapWindow(&device->Io.Packet),
            .Csc = __WrapWindow(&device->Io.Csc),
            .Hd = __WrapWindow(&device->Io.Hd)
        },
        .Platform = {
            .SetMinClockRate = __SetMinClockRate,
            .ResetHdmi = __ResetHdmi,
            .DelayUs = __DelayUs,
            .Log = __LogLine,
            .Context = device
        }
    };

    if (device->SoC == BcmDisplaySoCBcm2711) {
        return BcmDisplayBcm2711Create(&config, &device->Hw);
    }
    return BcmDisplayBcm2712Create(&config, &device->Hw);
}

// Sends DeviceStop to every prepared node, the last prepared first. Each node
// gets it once. PreparedNodeCount drops with every node that stopped, so a
// call after a failure goes on with the node that failed.
static oserr_t
__StopPreparedNodes(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    while (device->PreparedNodeCount > 0) {
        uuid_t nodeId = __NodeId(device, (enum BcmDisplayNodeSlot)(device->PreparedNodeCount - 1U));

        status = DeviceSetStage(nodeId, DeviceStop);
        if (status != OS_EOK) {
            ERROR("bcm-display %u: DeviceStop failed: %u", nodeId, status);
            return status;
        }
        device->PreparedNodeCount--;
    }
    return OS_EOK;
}

// Prepares the scaler, pixel valve and HDMI0 nodes in that order. StartStep
// becomes Prepared with the first prepared node, so the stop also covers a
// failure part way through the list.
static oserr_t
__PrepareAllNodes(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        uuid_t nodeId = __NodeId(device, (enum BcmDisplayNodeSlot)i);

        status = DeviceSetStage(nodeId, DevicePrepare);
        if (status != OS_EOK) {
            ERROR("bcm-display %u: DevicePrepare failed: %u", nodeId, status);
            return status;
        }
        device->PreparedNodeCount++;
        device->StartStep = BcmDisplayStartPrepared;
    }
    return OS_EOK;
}

static void
__ReleasePvAndHdmi(
    _In_ struct BcmDisplayDevice* device)
{
    __ReleaseWindow(&device->Io.Hd, "hd");
    __ReleaseWindow(&device->Io.Csc, "csc");
    __ReleaseWindow(&device->Io.Packet, "packet");
    __ReleaseWindow(&device->Io.Rm, "rm");
    __ReleaseWindow(&device->Io.Phy, "phy");
    __ReleaseWindow(&device->Io.Dvp, "dvp");
    __ReleaseWindow(&device->Io.Hdmi, "hdmi");
    __ReleaseWindow(&device->Io.PixelValve, "pv");
}

static oserr_t
__MapPvAndHdmi(
    _In_ struct BcmDisplayDevice*     device,
    _In_ const struct DeviceResources* pvResources,
    _In_ const struct DeviceResources* hdmiResources)
{
    oserr_t status;

    if (hdmiResources->Count < BCM_DISPLAY_HDMI_MIN_REGS) {
        ERROR("bcm-display: HDMI0 has %u register ranges, need at least %u",
              hdmiResources->Count, BCM_DISPLAY_HDMI_MIN_REGS);
        return OS_ENOENT;
    }

    status = __MapWindow(pvResources, 0U, BCM_DISPLAY_PV_MIN_BYTES, "pv", &device->Io.PixelValve);
    if (status != OS_EOK) {
        return status;
    }

    // Map only video output windows {0,1,2,3,4,6,8}. Indices 5, 7 and 9
    // (Pi 4 intr2 L2 controller) are never mapped here.
    status = __MapWindow(hdmiResources, BCM_DISPLAY_HDMI_REG_HDMI,
                         BCM_DISPLAY_HDMI_MIN_BYTES, "hdmi", &device->Io.Hdmi);
    if (status != OS_EOK) {
        goto fail;
    }
    status = __MapWindow(hdmiResources, BCM_DISPLAY_HDMI_REG_DVP,
                         BCM_DISPLAY_DVP_MIN_BYTES, "dvp", &device->Io.Dvp);
    if (status != OS_EOK) {
        goto fail;
    }
    status = __MapWindow(
        hdmiResources,
        BCM_DISPLAY_HDMI_REG_PHY,
        device->SoC == BcmDisplaySoCBcm2711
            ? BCM_DISPLAY_PHY5_MIN_BYTES
            : BCM_DISPLAY_PHY6_MIN_BYTES,
        "phy",
        &device->Io.Phy
    );
    if (status != OS_EOK) {
        goto fail;
    }
    status = __MapWindow(hdmiResources, BCM_DISPLAY_HDMI_REG_RM,
                         BCM_DISPLAY_RM_MIN_BYTES, "rm", &device->Io.Rm);
    if (status != OS_EOK) {
        goto fail;
    }
    status = __MapWindow(hdmiResources, BCM_DISPLAY_HDMI_REG_PACKET,
                         BCM_DISPLAY_PACKET_MIN_BYTES, "packet", &device->Io.Packet);
    if (status != OS_EOK) {
        goto fail;
    }
    status = __MapWindow(hdmiResources, BCM_DISPLAY_HDMI_REG_CSC,
                         BCM_DISPLAY_CSC_MIN_BYTES, "csc", &device->Io.Csc);
    if (status != OS_EOK) {
        goto fail;
    }
    status = __MapWindow(hdmiResources, BCM_DISPLAY_HDMI_REG_HD,
                         BCM_DISPLAY_HD_MIN_BYTES, "hd", &device->Io.Hd);
    if (status != OS_EOK) {
        goto fail;
    }

    device->StartStep = BcmDisplayStartPvAndHdmiMapped;
    return OS_EOK;

fail:
    __ReleasePvAndHdmi(device);
    return status;
}

static oserr_t
__RunStartSteps(
    _In_ struct BcmDisplayDevice* device)
{
    struct DeviceResources        hvsResources;
    struct DeviceResources        pvResources;
    struct DeviceResources        hdmiResources;
    enum BcmDisplayScalerStepping stepping = BcmDisplaySteppingHvs5;
    uint64_t                      dmaLimit;
    uuid_t                        hvsId = __NodeId(device, BcmDisplayNodeHvs);
    oserr_t                       status;

    status = __PrepareAllNodes(device);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceGetResources(hvsId, &hvsResources);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: reading HVS resources failed: %u", hvsId, status);
        return status;
    }
    status = DeviceGetResources(__NodeId(device, BcmDisplayNodePixelValve), &pvResources);
    if (status != OS_EOK) {
        ERROR("bcm-display: reading PV resources failed: %u", status);
        return status;
    }
    status = DeviceGetResources(__NodeId(device, BcmDisplayNodeHdmi0), &hdmiResources);
    if (status != OS_EOK) {
        ERROR("bcm-display: reading HDMI0 resources failed: %u", status);
        return status;
    }

    // Map and probe only HVS before touching PV, HDMI0 or syslogd.
    status = __MapWindow(&hvsResources, 0U, BCM_DISPLAY_SCALER_MIN_BYTES, "hvs", &device->Io.Scaler);
    if (status != OS_EOK) {
        return status;
    }
    device->StartStep = BcmDisplayStartScalerMapped;

    status = __CreateHardware(device);
    if (status != OS_EOK) {
        ERROR("bcm-display: creating hardware backend failed: %u", status);
        return status;
    }
    status = device->Hw->Ops->ProbeScaler(device->Hw, &stepping);
    if (status != OS_EOK) {
        ERROR("bcm-display: HVS probe failed: %u", status);
        device->Hw->Ops->Destroy(device->Hw);
        device->Hw = NULL;
        return status;
    }
    device->StartStep = BcmDisplayStartScalerProbed;

    status = __MapPvAndHdmi(device, &pvResources, &hdmiResources);
    if (status != OS_EOK) {
        return status;
    }

    // Update the hardware backend with the real mapped PV and HDMI windows.
    device->Hw->Config.PixelValve = __WrapWindow(&device->Io.PixelValve);
    device->Hw->Config.Hdmi.Hdmi = __WrapWindow(&device->Io.Hdmi);
    device->Hw->Config.Hdmi.Dvp = __WrapWindow(&device->Io.Dvp);
    device->Hw->Config.Hdmi.Phy = __WrapWindow(&device->Io.Phy);
    device->Hw->Config.Hdmi.Rm = __WrapWindow(&device->Io.Rm);
    device->Hw->Config.Hdmi.Packet = __WrapWindow(&device->Io.Packet);
    device->Hw->Config.Hdmi.Csc = __WrapWindow(&device->Io.Csc);
    device->Hw->Config.Hdmi.Hd = __WrapWindow(&device->Io.Hd);

    dmaLimit = device->SoC == BcmDisplaySoCBcm2711
        ? BCM_DISPLAY_BCM2711_DMA_LIMIT
        : BCM_DISPLAY_BCM2712_DMA_LIMIT;
    status = DMAOpen(hvsId, dmaLimit, &device->Dma);
    if (device->Dma != NULL) {
        device->StartStep = BcmDisplayStartDmaOpen;
    }
    if (status != OS_EOK) {
        ERROR("bcm-display %u: DMAOpen failed: %u", hvsId, status);
        return status;
    }

    status = BcmDisplayStorageSelectBacking(device->Dma, &device->Backing);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: choosing the scanout memory failed: %u", hvsId, status);
        return status;
    }
    NOTICE("bcm-display %u: scanout backing is %s", hvsId,
           device->Backing == BcmDisplayBackingScattered
               ? "scattered SHM via IOMMU"
               : "contiguous device pool");

    status = DeviceSetStage(hvsId, DeviceStart);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: DeviceStart failed: %u", hvsId, status);
        return status;
    }
    device->StartStep = BcmDisplayStartStarted;

    status = BcmDisplayInterruptRegister(device);
    if (status != OS_EOK) {
        return status;
    }
    device->StartStep = BcmDisplayStartInterruptsReserved;

    // Every step above can fail and wrote no display register, and the
    // firmware still drives the display. From here on that changes. syslogd
    // must stop drawing first, so a failed inhibit ends the bring-up.
    // After an earlier start told the firmware to stop, syslogd is still
    // inhibited and stays so.
    if (device->SysLogState != BcmDisplaySysLogInhibitedForBoot) {
        status = __InhibitSysLog();
        if (status != OS_EOK) {
            ERROR("bcm-display %u: syslogd could not be inhibited (%u), leaving the display to the firmware",
                  hvsId, status);
            return status;
        }
        device->SysLogState = BcmDisplaySysLogInhibited;
    }
    device->StartStep = BcmDisplayStartSysLogInhibited;

    // The firmware may reuse its framebuffer once told to stop, so syslogd
    // stays inhibited for the rest of the boot (design section 9). The design
    // does not say what a failed request means. As Linux does (vc4_drm_bind
    // only warns), the module goes on and takes the display.
    status = DeviceDisplayStopFirmware(hvsId);
    device->SysLogState = BcmDisplaySysLogInhibitedForBoot;
    device->StartStep = BcmDisplayStartFirmwareStopped;
    if (status != OS_EOK) {
        WARNING("bcm-display %u: DeviceDisplayStopFirmware returned %u, continuing", hvsId, status);
    }

    status = BcmDisplayInterruptEnable(device);
    if (status != OS_EOK) {
        return status;
    }
    device->StartStep = BcmDisplayStartInterruptsEnabled;

    // This step cannot fail. Without the lines the detection job polls. They are
    // on before the job reads the hot plug register for the first time, so a
    // cable that moves after that read is noticed.
    BcmDisplayHotplugLinesTake(device);
    device->StartStep = BcmDisplayStartHotplugLines;

    status = device->Hw->Ops->DisableBootPipeline(device->Hw);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: DisableBootPipeline failed: %u", hvsId, status);
        return status;
    }
    status = device->Hw->Ops->InitScaler(device->Hw);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: InitScaler failed: %u", hvsId, status);
        return status;
    }
    device->StartStep = BcmDisplayStartHardwareInit;
    return OS_EOK;
}

oserr_t
BcmDisplayPlatformStart(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;
    oserr_t undoStatus;

    status = __RunStartSteps(device);
    if (status == OS_EOK) {
        return OS_EOK;
    }
    if (device->StartStep >= BcmDisplayStartFirmwareStopped) {
        ERROR("bcm-display %u: the display was taken from the firmware, but the bring-up failed (%u). "
              "The screen stays dark.", __NodeId(device, BcmDisplayNodeHvs), status);
    }
    undoStatus = BcmDisplayPlatformStop(device);
    if (undoStatus != OS_EOK) {
        ERROR("bcm-display: rollback after start failure returned %u", undoStatus);
    }
    return status;
}

static oserr_t
__UndoStep(
    _In_ struct BcmDisplayDevice* device,
    _In_ enum BcmDisplayStartStep step)
{
    oserr_t status;

    switch (step) {
        case BcmDisplayStartHardwareInit:
            // Stops the scaler channel, the pixel valve and the HDMI PHY,
            // also after an earlier stop failed.
            status = device->Hw->Ops->DisableOutput(device->Hw);
            if (status != OS_EOK) {
                ERROR("bcm-display: DisableOutput during stop failed: %u", status);
                return status;
            }
            BcmDisplayServiceOutputOff(device);
            return OS_EOK;

        case BcmDisplayStartHotplugLines:
            return BcmDisplayHotplugLinesFree(device);

        case BcmDisplayStartInterruptsEnabled:
            // BcmDisplayInterruptDestroy, the undo of InterruptsReserved,
            // turns delivery off as well.
            return OS_EOK;

        case BcmDisplayStartFirmwareStopped:
            // The firmware cannot be asked to drive the display again, and
            // syslogd stays inhibited (BcmDisplaySysLogInhibitedForBoot).
            return OS_EOK;

        case BcmDisplayStartSysLogInhibited:
            if (device->SysLogState != BcmDisplaySysLogInhibited) {
                return OS_EOK;
            }
            // The firmware still drives the display here, so syslogd may draw
            // again. A failure only costs the log on the screen and must not
            // keep the module from stopping, so the stop goes on.
            status = __UninhibitSysLog();
            if (status != OS_EOK) {
                ERROR("bcm-display: syslogd stays inhibited after the failed start: %u", status);
                return OS_EOK;
            }
            device->SysLogState = BcmDisplaySysLogActive;
            return OS_EOK;

        case BcmDisplayStartInterruptsReserved:
            return BcmDisplayInterruptDestroy(device);

        case BcmDisplayStartStarted:
            // DeviceStart has no undo of its own. DeviceStop, the undo of
            // Prepared, ends it.
            return OS_EOK;

        case BcmDisplayStartDmaOpen:
            if (device->Dma == NULL) {
                return OS_EOK;
            }
            status = DMAClose(&device->Dma);
            if (status != OS_EOK) {
                ERROR("bcm-display: DMAClose failed: %u", status);
            }
            return status;

        case BcmDisplayStartPvAndHdmiMapped:
            __ReleasePvAndHdmi(device);
            return OS_EOK;

        case BcmDisplayStartScalerProbed:
            device->Hw->Ops->Destroy(device->Hw);
            device->Hw = NULL;
            return OS_EOK;

        case BcmDisplayStartScalerMapped:
            __ReleaseWindow(&device->Io.Scaler, "hvs");
            return OS_EOK;

        case BcmDisplayStartPrepared:
            // deviced refuses the stop while a DMA context or an interrupt
            // line is held, so those steps are undone first.
            return __StopPreparedNodes(device);

        case BcmDisplayStartNone:
            break;
    }
    return OS_EOK;
}

oserr_t
BcmDisplayPlatformStop(
    _In_ struct BcmDisplayDevice* device)
{
    oserr_t status;

    // Each undone step moves StartStep back by one, so a later call goes on
    // with the step that failed.
    while (device->StartStep != BcmDisplayStartNone) {
        status = __UndoStep(device, device->StartStep);
        if (status != OS_EOK) {
            return status;
        }
        device->StartStep = (enum BcmDisplayStartStep)(device->StartStep - 1);
    }
    return OS_EOK;
}
