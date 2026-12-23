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
 * BCM2712 Pixel Valve 0 (HDMI0) configuration, enable/disable and VFP_START
 * interrupt control. PV0 uses 1 pixel per clock for progressive modes and a
 * 64-byte FIFO.
 */

#include <bcm_display/hardware.h>
#include "registers.h"

// Logs a failed pixel valve step and returns status.
static oserr_t
__Failed(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          step,
    _In_ oserr_t              status)
{
    return BcmDisplayStepFailed(hw, "PV0", step, status);
}

#define __PV0_FIFO_DRAIN_US 20000U

oserr_t
Bcm2712Pv0IsRunning(
    _In_  struct BcmDisplayHw* hw,
    _Out_ bool*                runningOut)
{
    uint32_t ctrl = 0;
    uint32_t vctrl = 0;

    if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_CONTROL, &ctrl) ||
        !BcmDisplayRegRead(&hw->Config.PixelValve, PV0_VCONTROL, &vctrl)) {
        return __Failed(hw, "state read", OS_EDEVFAULT);
    }
    *runningOut = (ctrl & PV0_CONTROL_EN) != 0 && (vctrl & PV0_VCONTROL_VIDEN) != 0;
    return OS_EOK;
}

oserr_t
Bcm2712Pv0Reset(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t ctrl = 0;

    if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_CONTROL, &ctrl)) {
        return __Failed(hw, "reset", OS_EDEVFAULT);
    }
    ctrl &= ~PV0_CONTROL_EN;
    if (!BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_CONTROL, ctrl)) {
        return __Failed(hw, "reset", OS_EDEVFAULT);
    }
    ctrl |= PV0_CONTROL_FIFO_CLR;
    if (!BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_CONTROL, ctrl)) {
        return __Failed(hw, "reset", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712Pv0StopVideo(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t timeout = BcmDisplayVideoStopTimeoutUs(hw->RefreshMillihertz);
    uint32_t vctrl = 0;
    uint32_t waited = 0;

    if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_VCONTROL, &vctrl)) {
        return __Failed(hw, "video stop", OS_EDEVFAULT);
    }
    vctrl &= ~PV0_VCONTROL_VIDEN;
    if (!BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_VCONTROL, vctrl)) {
        return __Failed(hw, "video stop", OS_EDEVFAULT);
    }

    while (waited < timeout) {
        if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_VCONTROL, &vctrl)) {
            return __Failed(hw, "video stop", OS_EDEVFAULT);
        }
        if ((vctrl & PV0_VCONTROL_VIDEN) == 0) {
            break;
        }
        if (hw->Config.Platform.DelayUs != NULL) {
            hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 100U);
        }
        waited += 100U;
    }
    if ((vctrl & PV0_VCONTROL_VIDEN) != 0) {
        return __Failed(hw, "video stop (video enable bit did not clear)", OS_ETIMEOUT);
    }

    if (hw->Config.Platform.DelayUs != NULL) {
        hw->Config.Platform.DelayUs(hw->Config.Platform.Context, __PV0_FIFO_DRAIN_US);
    }
    return OS_EOK;
}

oserr_t
Bcm2712Pv0Configure(
    _In_ struct BcmDisplayHw*           hw,
    _In_ const struct BcmDisplayTiming* mode)
{
    uint32_t fifoLevel = PV0_FIFO_DEPTH - 3U * PV0_FIFO_LATENCY_PIX;
    uint32_t horza;
    uint32_t horzb;
    uint32_t verta;
    uint32_t vertb;
    uint32_t ctrl;
    uint32_t pipeInit;
    oserr_t  status;

    status = Bcm2712Pv0Reset(hw);
    if (status != OS_EOK) {
        return status;
    }

    horza = ((mode->HBackPorch / PV0_PIXELS_PER_CLOCK) << 16) |
            (mode->HSyncWidth / PV0_PIXELS_PER_CLOCK);
    horzb = ((mode->HFrontPorch / PV0_PIXELS_PER_CLOCK) << 16) |
            (mode->HActive / PV0_PIXELS_PER_CLOCK);
    verta = (mode->VBackPorch << 16) | mode->VSyncWidth;
    vertb = (mode->VFrontPorch << 16) | mode->VActive;

    pipeInit = (1U << PV0_PIPE_INIT_WIDTH_SHIFT) |
               (1U << PV0_PIPE_INIT_IDLE_SHIFT) |
               PV0_PIPE_INIT_EN;

    ctrl = PV0_CONTROL_FIFO_CLR |
           ((fifoLevel >> 6) << PV0_CONTROL_FIFO_HIGH_SHIFT) |
           ((fifoLevel & 0x3FU) << PV0_CONTROL_FIFO_LEVEL_SHIFT) |
           (PV0_CONTROL_FORMAT_24 << PV0_CONTROL_FORMAT_SHIFT) |
           PV0_CONTROL_CLR_AT_START |
           PV0_CONTROL_TRIGGER_UNDERFLOW |
           PV0_CONTROL_WAIT_HSTART;

    if (!BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_HORZA, horza) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_HORZB, horzb) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_VCONTROL,
                            PV0_VCONTROL_CONTINUOUS | PV0_VCONTROL_ODD_TIMING) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_VSYNCD_EVEN, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_VERTA, verta) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_VERTB, vertb) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_MUX_CFG, PV0_MUX_CFG_RGB_NO_SWAP) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_PIPE_INIT_CTRL, pipeInit) ||
        !BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_CONTROL, ctrl)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712Pv0EnableControl(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t ctrl = 0;

    if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_CONTROL, &ctrl)) {
        return __Failed(hw, "enable", OS_EDEVFAULT);
    }
    ctrl |= PV0_CONTROL_EN;
    if (!BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_CONTROL, ctrl)) {
        return __Failed(hw, "enable", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712Pv0EnableVideo(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t vctrl = 0;

    if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_VCONTROL, &vctrl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    vctrl |= PV0_VCONTROL_VIDEN;
    if (!BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_VCONTROL, vctrl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    return OS_EOK;
}

void
Bcm2712Pv0SetFrameInterrupt(
    _In_ struct BcmDisplayHw* hw,
    _In_ bool                 enabled)
{
    (void)BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_INTSTAT, PV0_INT_VFP_START);
    (void)BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_INTEN, enabled ? PV0_INT_VFP_START : 0U);
}

void
Bcm2712Pv0AckFrameInterrupt(
    _In_ struct BcmDisplayHw* hw)
{
    (void)BcmDisplayRegWrite(&hw->Config.PixelValve, PV0_INTSTAT, PV0_INT_VFP_START);
}

// Reads the pixel valve registers of struct BcmDisplayHwState. Adds PV_STAT
// to the Moving text and the interrupt enable and status words to the Feed
// text. Never writes PV_INTSTAT, so a pending frame interrupt stays pending.
oserr_t
Bcm2712Pv0DumpState(
    _In_  struct BcmDisplayHw*      hw,
    _Out_ struct BcmDisplayHwState* stateOut)
{
    uint32_t intEnable = 0;
    uint32_t pvStatus = 0;

    if (!BcmDisplayRegRead(&hw->Config.PixelValve, PV0_CONTROL, &stateOut->PvControl) ||
        !BcmDisplayRegRead(&hw->Config.PixelValve, PV0_VCONTROL, &stateOut->PvVControl) ||
        !BcmDisplayRegRead(&hw->Config.PixelValve, PV0_INTSTAT, &stateOut->PvIntStatus) ||
        !BcmDisplayRegRead(&hw->Config.PixelValve, PV0_INTEN, &intEnable) ||
        !BcmDisplayRegRead(&hw->Config.PixelValve, PV0_STAT, &pvStatus)) {
        return __Failed(hw, "state dump", OS_EDEVFAULT);
    }
    BcmDisplayStateAppend(stateOut->Moving, sizeof(stateOut->Moving), ", PV stat 0x%08x", pvStatus);
    BcmDisplayStateAppend(stateOut->Feed, sizeof(stateOut->Feed), ", PV inten 0x%08x intstat 0x%08x",
                          intEnable, stateOut->PvIntStatus);
    return OS_EOK;
}
