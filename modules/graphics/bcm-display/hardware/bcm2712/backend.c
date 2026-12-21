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
 * BCM2712 (Raspberry Pi 5 / CM5) hardware backend entry point wiring HVS6,
 * PV0 and HDMI0 into struct BcmDisplayHwOps.
 */

#include <bcm_display/hardware.h>
#include <stdlib.h>

oserr_t Bcm2712HvsProbe(struct BcmDisplayHw*, enum BcmDisplayScalerStepping*);
oserr_t Bcm2712HvsInit(struct BcmDisplayHw*);
oserr_t Bcm2712HvsStartChannel(struct BcmDisplayHw*, uint32_t, uint32_t, uint32_t);
oserr_t Bcm2712HvsStopChannel(struct BcmDisplayHw*, uint32_t);
oserr_t Bcm2712HvsWritePlaneList(struct BcmDisplayHw*, const struct BcmDisplayPlane*, uint32_t*);
oserr_t Bcm2712HvsInstallList(struct BcmDisplayHw*, uint32_t, uint32_t);
oserr_t Bcm2712HvsReadActiveList(struct BcmDisplayHw*, uint32_t, uint32_t*);
oserr_t Bcm2712HvsDumpChannel(struct BcmDisplayHw*, uint32_t, struct BcmDisplayHwState*);

oserr_t Bcm2712Pv0IsRunning(struct BcmDisplayHw*, bool*);
oserr_t Bcm2712Pv0Reset(struct BcmDisplayHw*);
oserr_t Bcm2712Pv0StopVideo(struct BcmDisplayHw*);
oserr_t Bcm2712Pv0Configure(struct BcmDisplayHw*, const struct BcmDisplayTiming*);
oserr_t Bcm2712Pv0EnableControl(struct BcmDisplayHw*);
oserr_t Bcm2712Pv0EnableVideo(struct BcmDisplayHw*);
void    Bcm2712Pv0SetFrameInterrupt(struct BcmDisplayHw*, bool);
void    Bcm2712Pv0AckFrameInterrupt(struct BcmDisplayHw*);
oserr_t Bcm2712Pv0DumpState(struct BcmDisplayHw*, struct BcmDisplayHwState*);

oserr_t Bcm2712HdmiReset(struct BcmDisplayHw*);
oserr_t Bcm2712HdmiPhyInit(struct BcmDisplayHw*, uint64_t);
oserr_t Bcm2712HdmiConfigureTimings(struct BcmDisplayHw*, const struct BcmDisplayTiming*);
oserr_t Bcm2712HdmiConfigureCscAndFifo(struct BcmDisplayHw*);
oserr_t Bcm2712HdmiEnableVideo(struct BcmDisplayHw*, const struct BcmDisplayTiming*);
oserr_t Bcm2712HdmiDisableVideo(struct BcmDisplayHw*);
oserr_t Bcm2712HdmiPowerdown(struct BcmDisplayHw*);
oserr_t Bcm2712HdmiDumpState(struct BcmDisplayHw*, struct BcmDisplayHwState*);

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
        BcmDisplayLog(&hw->Config.Platform, "bcm2712: raising the %s clock to %llu Hz failed (%u)",
                      name, (unsigned long long)minimumHz, status);
        return status;
    }
    BcmDisplayLog(&hw->Config.Platform, "bcm2712: %s clock asked for at least %llu Hz, firmware set %llu Hz",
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
    bool    running = false;
    oserr_t status;

    status = Bcm2712Pv0IsRunning(hw, &running);
    if (status != OS_EOK) {
        return status;
    }
    if (!running) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2712: boot pixel valve is off, nothing to stop");
        return OS_EOK;
    }

    BcmDisplayLog(&hw->Config.Platform, "bcm2712: disabling boot pipeline on HVS channel 0");
    status = Bcm2712Pv0StopVideo(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712HdmiDisableVideo(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712Pv0Reset(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712HvsStopChannel(hw, 0U);
    if (status != OS_EOK) {
        return status;
    }
    return Bcm2712HdmiPowerdown(hw);
}

// Stops what a failed __EnableOutput may have started. Every step runs even
// when an earlier one fails, so the scaler channel stops reading the image
// whenever its registers answer. Each step logs its own failure.
static oserr_t
__StopFailedStart(
    _In_ struct BcmDisplayHw* hw)
{
    oserr_t result = OS_EOK;
    oserr_t status;

    Bcm2712Pv0SetFrameInterrupt(hw, false);
    status = Bcm2712Pv0StopVideo(hw);
    if (status != OS_EOK) {
        result = status;
    }
    status = Bcm2712HdmiDisableVideo(hw);
    if (status != OS_EOK) {
        result = status;
    }
    status = Bcm2712Pv0Reset(hw);
    if (status != OS_EOK) {
        result = status;
    }
    status = Bcm2712HvsStopChannel(hw, 0U);
    if (status != OS_EOK) {
        result = status;
    }
    status = Bcm2712HdmiPowerdown(hw);
    if (status != OS_EOK) {
        result = status;
    }

    if (result != OS_EOK) {
        BcmDisplayLog(&hw->Config.Platform,
                      "bcm2712: the stop after the failed start failed (%u), the scaler may still read the image",
                      result);
        return result;
    }
    hw->OutputState = BcmDisplayOutputOff;
    return OS_EOK;
}

static oserr_t
__EnableOutput(
    _In_  struct BcmDisplayHw*          hw,
    _In_  const struct BcmDisplayPlane* plane,
    _Out_ uint32_t*                     slotOut)
{
    const struct BcmDisplayTiming* mode = BcmDisplayFixedMode1080p60();
    uint32_t                       slot = 0;
    oserr_t                        status;
    oserr_t                        stopStatus;

    // From here on a failure must stop the hardware again (see __StopFailedStart).
    hw->OutputState = BcmDisplayOutputStarting;

    status = __RaiseClocks(hw, mode);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HdmiReset(hw);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HvsWritePlaneList(hw, plane, &slot);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HvsInstallList(hw, 0U, slot);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HvsStartChannel(hw, 0U, mode->HActive, mode->VActive);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HdmiPhyInit(hw, mode->PixelClockHz);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HdmiConfigureTimings(hw, mode);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712Pv0Configure(hw, mode);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712Pv0EnableControl(hw);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HdmiConfigureCscAndFifo(hw);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712Pv0EnableVideo(hw);
    if (status != OS_EOK) {
        goto failed;
    }
    status = Bcm2712HdmiEnableVideo(hw, mode);
    if (status != OS_EOK) {
        goto failed;
    }

    Bcm2712Pv0SetFrameInterrupt(hw, true);
    hw->ActiveChannel = 0U;
    hw->OutputState = BcmDisplayOutputOn;
    *slotOut = slot;
    return OS_EOK;

failed:
    BcmDisplayLog(&hw->Config.Platform,
                  "bcm2712: output start failed (%u), stopping the scaler channel, pixel valve and HDMI PHY",
                  status);
    stopStatus = __StopFailedStart(hw);
    if (stopStatus == OS_EOK) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2712: output stopped after the failed start");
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
    status = Bcm2712HvsWritePlaneList(hw, plane, &slot);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712HvsInstallList(hw, hw->ActiveChannel, slot);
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
    oserr_t status;

    Bcm2712Pv0SetFrameInterrupt(hw, false);
    if (hw->OutputState == BcmDisplayOutputOff) {
        return OS_EOK;
    }

    status = Bcm2712Pv0StopVideo(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712HdmiDisableVideo(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712Pv0Reset(hw);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712HvsStopChannel(hw, hw->ActiveChannel);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712HdmiPowerdown(hw);
    if (status != OS_EOK) {
        return status;
    }
    hw->OutputState = BcmDisplayOutputOff;
    return OS_EOK;
}

static oserr_t
__ReadActiveList(
    _In_  struct BcmDisplayHw* hw,
    _Out_ uint32_t*            listStartOut)
{
    return Bcm2712HvsReadActiveList(hw, hw->ActiveChannel, listStartOut);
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

    status = Bcm2712HvsDumpChannel(hw, hw->ActiveChannel, stateOut);
    if (status != OS_EOK) {
        return status;
    }
    status = Bcm2712Pv0DumpState(hw, stateOut);
    if (status != OS_EOK) {
        return status;
    }
    return Bcm2712HdmiDumpState(hw, stateOut);
}

static void
__Destroy(
    _In_ struct BcmDisplayHw* hw)
{
    free(hw);
}

static const struct BcmDisplayHwOps g_bcm2712Ops = {
    .ProbeScaler = Bcm2712HvsProbe,
    .DisableBootPipeline = __DisableBootPipeline,
    .InitScaler = Bcm2712HvsInit,
    .EnableOutput = __EnableOutput,
    .Present = __Present,
    .DisableOutput = __DisableOutput,
    .ReadActiveList = __ReadActiveList,
    .DumpState = __DumpState,
    .AckFrameInterrupt = Bcm2712Pv0AckFrameInterrupt,
    .Destroy = __Destroy
};

oserr_t
BcmDisplayBcm2712Create(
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
    hw->Ops = &g_bcm2712Ops;
    hw->SoC = BcmDisplaySoCBcm2712;
    hw->OutputState = BcmDisplayOutputOff;
    hw->Config = *config;
    *hwOut = hw;
    return OS_EOK;
}
