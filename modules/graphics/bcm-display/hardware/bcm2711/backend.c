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
 * BCM2711 (Raspberry Pi 4) hardware backend entry point wiring HVS5, PV2 and
 * HDMI0 into struct BcmDisplayHwOps.
 */

#include <bcm_display/hardware.h>
#include <stdlib.h>

oserr_t Bcm2711HvsProbe(struct BcmDisplayHw*, enum BcmDisplayScalerStepping*);
oserr_t Bcm2711HvsGetPv2Channel(struct BcmDisplayHw*, uint32_t*);
oserr_t Bcm2711HvsSetPv2Channel(struct BcmDisplayHw*, uint32_t);
oserr_t Bcm2711HvsInit(struct BcmDisplayHw*);
oserr_t Bcm2711HvsStartChannel(struct BcmDisplayHw*, uint32_t, uint32_t, uint32_t);
oserr_t Bcm2711HvsStopChannel(struct BcmDisplayHw*, uint32_t);
oserr_t Bcm2711HvsWritePlaneList(struct BcmDisplayHw*, const struct BcmDisplayPlane*, uint32_t*);
oserr_t Bcm2711HvsInstallList(struct BcmDisplayHw*, uint32_t, uint32_t);
oserr_t Bcm2711HvsReadActiveList(struct BcmDisplayHw*, uint32_t, uint32_t*);
oserr_t Bcm2711HvsDumpChannel(struct BcmDisplayHw*, uint32_t, struct BcmDisplayHwState*);

oserr_t Bcm2711Pv2IsRunning(struct BcmDisplayHw*, bool*);
oserr_t Bcm2711Pv2Reset(struct BcmDisplayHw*);
oserr_t Bcm2711Pv2StopVideo(struct BcmDisplayHw*);
oserr_t Bcm2711Pv2Configure(struct BcmDisplayHw*, const struct BcmDisplayTiming*);
oserr_t Bcm2711Pv2EnableControl(struct BcmDisplayHw*);
oserr_t Bcm2711Pv2EnableVideo(struct BcmDisplayHw*);
void    Bcm2711Pv2SetFrameInterrupt(struct BcmDisplayHw*, bool);
void    Bcm2711Pv2AckFrameInterrupt(struct BcmDisplayHw*);
oserr_t Bcm2711Pv2DumpState(struct BcmDisplayHw*, struct BcmDisplayHwState*);

oserr_t Bcm2711HdmiReset(struct BcmDisplayHw*);
oserr_t Bcm2711HdmiPhyInit(struct BcmDisplayHw*, uint64_t);
oserr_t Bcm2711HdmiConfigureTimings(struct BcmDisplayHw*, const struct BcmDisplayTiming*);
oserr_t Bcm2711HdmiConfigureCscAndFifo(struct BcmDisplayHw*);
oserr_t Bcm2711HdmiEnableVideo(struct BcmDisplayHw*, const struct BcmDisplayOutputMode*);
oserr_t Bcm2711HdmiDisableVideo(struct BcmDisplayHw*);
oserr_t Bcm2711HdmiPowerdown(struct BcmDisplayHw*);
oserr_t Bcm2711HdmiDumpState(struct BcmDisplayHw*, struct BcmDisplayHwState*);
oserr_t Bcm2711HdmiReadHotplug(struct BcmDisplayHw*, struct BcmDisplayHotplug*);

static oserr_t
__RaiseClock(
    _In_ struct BcmDisplayHw*   hw,
    _In_ enum BcmDisplayClockId clock,
    _In_ const char*            name,
    _In_ uint64_t               minimumHz)
{
    uint64_t actualHz = 0;
    oserr_t  status;

    status = hw->Config.Platform.SetMinClockRate(hw->Config.Platform.Context, clock, minimumHz, &actualHz);
    if (status != OS_EOK) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: raising the %s clock to %llu Hz failed (%u)",
                      name, (unsigned long long)minimumHz, status);
        return status;
    }
    BcmDisplayLog(&hw->Config.Platform, "bcm2711: %s clock asked for at least %llu Hz, firmware set %llu Hz",
                  name, (unsigned long long)minimumHz, (unsigned long long)actualHz);
    return OS_EOK;
}

static oserr_t
__RaiseClocks(
    _In_ struct BcmDisplayHw*           hw,
    _In_ const struct BcmDisplayTiming* mode)
{
    oserr_t status;

    if (hw->Config.Platform.SetMinClockRate == NULL) {
        return OS_EOK;
    }

    status = __RaiseClock(hw, BcmDisplayClockScalerCore, "HVS core", BCM_DISPLAY_HVS_CORE_MIN_HZ);
    if (status != OS_EOK) {
        return status;
    }
    status = __RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BcmDisplayHdmiHsmMinRate(mode->PixelClockHz));
    if (status != OS_EOK) {
        return status;
    }
    return __RaiseClock(hw, BcmDisplayClockHdmiBvb, "HDMI BVB", BcmDisplayHdmiBvbMinRate(mode->PixelClockHz));
}

static oserr_t
__DisableBootPipeline(
    _In_ struct BcmDisplayHw* hw)
{
    bool     running = false;
    uint32_t channel = 0;
    oserr_t  status;

    status = Bcm2711Pv2IsRunning(hw, &running);
    if (status != OS_EOK) {
        return status;
    }
    if (!running) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: boot pixel valve is off, nothing to stop");
        return OS_EOK;
    }

    status = Bcm2711HvsGetPv2Channel(hw, &channel);
    if (status != OS_EOK) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: boot PV2 active with no HVS mux channel (%u)", status);
        return OS_EOK;
    }

    BcmDisplayLog(&hw->Config.Platform, "bcm2711: disabling boot pipeline on HVS channel %u", channel);
    status = Bcm2711Pv2StopVideo(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2711HdmiDisableVideo(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2711Pv2Reset(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2711HvsStopChannel(hw, channel);
    if (status != OS_EOK) {
        return status;
    }
    return Bcm2711HdmiPowerdown(hw);
}

// Stops the output, also one that a failed __EnableOutput left half started.
// Every step runs even when an earlier one fails, so the scaler channel stops
// reading the image whenever its registers answer. Each step logs its own
// failure, and the first one is returned.
static oserr_t
__StopOutput(
    _In_ struct BcmDisplayHw* hw)
{
    oserr_t result = OS_EOK;
    oserr_t status;

    Bcm2711Pv2SetFrameInterrupt(hw, false);
    status = Bcm2711Pv2StopVideo(hw);
    if (status != OS_EOK && result == OS_EOK) {
        result = status;
    }
    status = Bcm2711HdmiDisableVideo(hw);
    if (status != OS_EOK && result == OS_EOK) {
        result = status;
    }
    status = Bcm2711Pv2Reset(hw);
    if (status != OS_EOK && result == OS_EOK) {
        result = status;
    }
    status = Bcm2711HvsStopChannel(hw, 0U);
    if (status != OS_EOK && result == OS_EOK) {
        result = status;
    }
    status = Bcm2711HdmiPowerdown(hw);
    if (status != OS_EOK && result == OS_EOK) {
        result = status;
    }

    if (result != OS_EOK) {
        BcmDisplayLog(&hw->Config.Platform,
                      "bcm2711: a step of the output stop failed (%u), the scaler may still read the image",
                      result);
        hw->OutputState = BcmDisplayOutputStopFailed;
        return result;
    }
    hw->OutputState = BcmDisplayOutputOff;
    return OS_EOK;
}

static oserr_t
__EnableOutput(
    _In_  struct BcmDisplayHw*               hw,
    _In_  const struct BcmDisplayOutputMode* mode,
    _In_  const struct BcmDisplayPlane*      plane,
    _Out_ uint32_t*                          slotOut)
{
    const struct BcmDisplayTiming* timing = &mode->Timing;
    uint32_t                       slot = 0;
    oserr_t                        status;
    oserr_t                        stopStatus;

    // From here on a failure must stop the hardware again (see __StopOutput).
    hw->RefreshMillihertz = timing->RefreshMillihertz;

    status = __RaiseClocks(hw, timing);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HdmiReset(hw);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HvsSetPv2Channel(hw, 0U);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HvsWritePlaneList(hw, plane, &slot);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HvsInstallList(hw, 0U, slot);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HvsStartChannel(hw, 0U, timing->HActive, timing->VActive);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HdmiPhyInit(hw, timing->PixelClockHz);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HdmiConfigureTimings(hw, timing);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711Pv2Configure(hw, timing);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711Pv2EnableControl(hw);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711HdmiConfigureCscAndFifo(hw);
    if (status != OS_EOK) {
        goto failed;
    }

    status = Bcm2711Pv2EnableVideo(hw);
    if (status != OS_EOK) {
        goto failed;
    }
    
    status = Bcm2711HdmiEnableVideo(hw, mode);
    if (status != OS_EOK) {
        goto failed;
    }

    Bcm2711Pv2SetFrameInterrupt(hw, true);
    hw->ActiveChannel = 0U;
    hw->OutputState = BcmDisplayOutputOn;
    *slotOut = slot;
    return OS_EOK;

failed:
    BcmDisplayLog(&hw->Config.Platform,
                  "bcm2711: output start failed (%u), stopping the scaler channel, pixel valve and HDMI PHY",
                  status);
    stopStatus = __StopOutput(hw);
    if (stopStatus == OS_EOK) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: output stopped after the failed start");
    }
    return status;
}

static oserr_t
__Present(
    _In_  struct BcmDisplayHw*          hw,
    _In_  const struct BcmDisplayPlane* plane,
    _Out_ uint32_t*                     slotOut)
{
    uint32_t slot = 0;
    oserr_t  status;

    if (hw->OutputState != BcmDisplayOutputOn) {
        return OS_EBUSY;
    }
    status = Bcm2711HvsWritePlaneList(hw, plane, &slot);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2711HvsInstallList(hw, hw->ActiveChannel, slot);
    if (status != OS_EOK) {
        return status;
    }
    *slotOut = slot;
    return OS_EOK;
}

static oserr_t
__DisableOutput(
    _In_ struct BcmDisplayHw* hw)
{
    if (hw->OutputState == BcmDisplayOutputOff) {
        Bcm2711Pv2SetFrameInterrupt(hw, false);
        return OS_EOK;
    }
    return __StopOutput(hw);
}

static oserr_t
__ReadActiveList(
    _In_  struct BcmDisplayHw* hw,
    _Out_ uint32_t*            listStartOut)
{
    return Bcm2711HvsReadActiveList(hw, hw->ActiveChannel, listStartOut);
}

static oserr_t
__DumpState(
    _In_  struct BcmDisplayHw*      hw,
    _Out_ struct BcmDisplayHwState* stateOut)
{
    oserr_t status;

    // The block dumps add their text to these parts in order.
    stateOut->Moving[0] = '\0';
    stateOut->Feed[0] = '\0';
    stateOut->Encoder[0] = '\0';

    status = Bcm2711HvsDumpChannel(hw, hw->ActiveChannel, stateOut);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2711Pv2DumpState(hw, stateOut);
    if (status != OS_EOK) {
        return status;
    }
    return Bcm2711HdmiDumpState(hw, stateOut);
}

// Asks for the HSM clock that a read of the hot plug register needs, until one
// request succeeded.
static oserr_t
__AskForHsmClock(
    _In_ struct BcmDisplayHw* hw)
{
    oserr_t status;

    if (hw->HsmRequest == BcmDisplayHsmAsked) {
        return OS_EOK;
    }
    if (hw->Config.Platform.SetMinClockRate == NULL) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: no way to raise the HDMI HSM clock, hot plug is not read");
        return OS_ENOTSUPPORTED;
    }

    status = __RaiseClock(hw, BcmDisplayClockHdmiHsm, "HDMI HSM", BCM_DISPLAY_HDMI_HSM_FLOOR_HZ);
    if (status != OS_EOK) {
        return status;
    }
    hw->HsmRequest = BcmDisplayHsmAsked;
    return OS_EOK;
}

static oserr_t
__ReadHotplug(
    _In_  struct BcmDisplayHw*      hw,
    _Out_ struct BcmDisplayHotplug* hotplugOut)
{
    oserr_t status;

    // Without a running HSM clock the read would stop the CPU.
    status = __AskForHsmClock(hw);
    if (status != OS_EOK) {
        return status;
    }
    return Bcm2711HdmiReadHotplug(hw, hotplugOut);
}

static void
__Destroy(
    _In_ struct BcmDisplayHw* hw)
{
    free(hw);
}

static const struct BcmDisplayHwOps g_bcm2711Ops = {
    .ProbeScaler = Bcm2711HvsProbe,
    .DisableBootPipeline = __DisableBootPipeline,
    .InitScaler = Bcm2711HvsInit,
    .EnableOutput = __EnableOutput,
    .Present = __Present,
    .DisableOutput = __DisableOutput,
    .ReadActiveList = __ReadActiveList,
    .DumpState = __DumpState,
    .ReadHotplug = __ReadHotplug,
    .AckFrameInterrupt = Bcm2711Pv2AckFrameInterrupt,
    .Destroy = __Destroy
};

oserr_t
BcmDisplayBcm2711Create(
    _In_  const struct BcmDisplayHwConfig* config,
    _Out_ struct BcmDisplayHw**            hwOut)
{
    struct BcmDisplayHw* hw;

    if (config == NULL || hwOut == NULL) {
        return OS_EINVALPARAMS;
    }
    hw = calloc(1, sizeof(*hw));
    if (hw == NULL) {
        return OS_EOOM;
    }
    hw->Ops = &g_bcm2711Ops;
    hw->SoC = BcmDisplaySoCBcm2711;
    hw->OutputState = BcmDisplayOutputOff;
    hw->Config = *config;
    *hwOut = hw;
    return OS_EOK;
}
