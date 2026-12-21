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
 * BCM2711 HVS generation 5 routines: probe, global init, COB layout,
 * output muxing, channel start/stop and unscaled RGB display list updates.
 */

#include <bcm_display/hardware.h>
#include "registers.h"

// Logs a failed scaler step and returns status.
static oserr_t
__Failed(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          step,
    _In_ oserr_t              status)
{
    return BcmDisplayStepFailed(hw, "HVS5", step, status);
}

oserr_t
Bcm2711HvsProbe(
    _InOut_ struct BcmDisplayHw*           hw,
    _Out_   enum BcmDisplayScalerStepping* steppingOut)
{
    uint32_t ctrl = 0;
    uint32_t id = 0;

    if (hw->Config.Scaler.Length < BCM_DISPLAY_SCALER_DLIST_OFFSET +
        (BCM_DISPLAY_DLIST_SLOT_1 + BCM_DISPLAY_DLIST_WORDS) * sizeof(uint32_t)) {
        return __Failed(hw, "probe (scaler window too short)", OS_EINVALPARAMS);
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRL, &ctrl) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPID, &id)) {
        return __Failed(hw, "probe", OS_EDEVFAULT);
    }

    if (ctrl == 0 && id == 0) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: no HVS5 answered (ctrl=0, id=0)");
        return OS_ENOENT;
    }

    hw->Stepping = BcmDisplaySteppingHvs5;
    hw->ListWords = HVS5_LIST_WORDS;
    *steppingOut = BcmDisplaySteppingHvs5;
    BcmDisplayLog(&hw->Config.Platform, "bcm2711: HVS5 detected (ctrl=0x%08x, id=0x%08x)", ctrl, id);
    return OS_EOK;
}

oserr_t
Bcm2711HvsGetPv2Channel(
    _In_  struct BcmDisplayHw* hw,
    _Out_ uint32_t*            channelOut)
{
    uint32_t eoln = 0;
    uint32_t mux;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPEOLN, &eoln)) {
        return __Failed(hw, "reading the PV2 channel", OS_EDEVFAULT);
    }
    mux = (eoln & HVS5_DISPEOLN_DSP4_MUX_MASK) >> HVS5_DISPEOLN_DSP4_MUX_SHIFT;
    if (mux >= HVS5_CHANNELS) {
        return OS_ENOENT;
    }
    *channelOut = mux;
    return OS_EOK;
}

oserr_t
Bcm2711HvsSetPv2Channel(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel)
{
    uint32_t eoln = 0;
    uint32_t mux = channel < HVS5_CHANNELS ? channel : 3U;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPEOLN, &eoln)) {
        return __Failed(hw, "setting the PV2 channel", OS_EDEVFAULT);
    }
    eoln &= ~HVS5_DISPEOLN_DSP4_MUX_MASK;
    eoln |= (mux << HVS5_DISPEOLN_DSP4_MUX_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPEOLN, eoln)) {
        return __Failed(hw, "setting the PV2 channel", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HvsInit(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t dispctrl = 0;
    uint32_t reg = 0;
    uint32_t top;
    uint32_t base;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRL, &dispctrl)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    dispctrl |= HVS5_DISPCTRL_ENABLE;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRL, dispctrl)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    // Reset output muxes: DSP2 -> ch2 (0), DSP3/4/5 disconnected (3).
    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPECTRL, &reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    reg &= ~HVS5_DISPECTRL_DSP2_MUX_MASK;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPECTRL, reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRL, &reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    reg = (reg & ~HVS5_DISPCTRL_DSP3_MUX_MASK) | (3U << HVS5_DISPCTRL_DSP3_MUX_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRL, reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPEOLN, &reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    reg = (reg & ~HVS5_DISPEOLN_DSP4_MUX_MASK) | (3U << HVS5_DISPEOLN_DSP4_MUX_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPEOLN, reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPDITHER, &reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    reg = (reg & ~HVS5_DISPDITHER_DSP5_MUX_MASK) | (3U << HVS5_DISPDITHER_DSP5_MUX_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPDITHER, reg)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    // Configure per-channel IRQ mask and AXI panic level 2.
    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRL, &dispctrl)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    dispctrl |= HVS5_DISPCTRL_DISPEIRQ(0) | HVS5_DISPCTRL_DISPEIRQ(1) | HVS5_DISPCTRL_DISPEIRQ(2);
    dispctrl &= ~(HVS5_DISPCTRL_DMAEIRQ | HVS5_DISPCTRL_SLVEIRQ | HVS5_DISPCTRL_SCLEIRQ);
    for (uint32_t ch = 0; ch < HVS5_CHANNELS; ch++) {
        dispctrl &= ~(HVS5_DISPCTRL_DSPEIEOF(ch) | HVS5_DISPCTRL_DSPEIEOLN(ch) | HVS5_DISPCTRL_DSPEISLUR(ch));
    }
    dispctrl &= ~HVS5_DISPCTRL_PANIC_MASK;
    dispctrl |= (2U << HVS5_DISPCTRL_PANIC0_SHIFT) |
                (2U << HVS5_DISPCTRL_PANIC1_SHIFT) |
                (2U << HVS5_DISPCTRL_PANIC2_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRL, dispctrl)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    // Composite Output Buffer (COB): 3 lines of 4096 pixels for ch2 and ch1,
    // remainder for ch0.
    base = 0;
    top = HVS5_COB_LINE_WIDTH * HVS5_COB_NUM_LINES;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPBASEX(2), (top << 16) | base)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    base = top + 16U;
    top = base + HVS5_COB_LINE_WIDTH * HVS5_COB_NUM_LINES;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPBASEX(1), (top << 16) | base)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    base = top + 16U;
    top = HVS5_COB_SIZE;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPBASEX(0), (top << 16) | base)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HvsStartChannel(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel,
    _In_ uint32_t             width,
    _In_ uint32_t             height)
{
    uint32_t dispctrl;
    uint32_t bkgnd = 0;

    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), 0) ||
        !BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), HVS5_DISPCTRLX_RESET) ||
        !BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), 0)) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPBKGNDX(channel), &bkgnd)) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }
    dispctrl = HVS5_DISPCTRLX_ENABLE |
               (width << HVS5_DISPCTRLX_WIDTH_SHIFT) |
               (height << HVS5_DISPCTRLX_HEIGHT_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), dispctrl)) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }

    bkgnd &= ~(HVS5_DISPBKGND_BCK2BCK | HVS5_DISPBKGND_GAMMA | HVS5_DISPBKGND_INTERLACE);
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPBKGNDX(channel), bkgnd)) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HvsStopChannel(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel)
{
    uint32_t ctrl = 0;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), &ctrl)) {
        return __Failed(hw, "channel stop", OS_EDEVFAULT);
    }
    if ((ctrl & HVS5_DISPCTRLX_ENABLE) == 0) {
        return OS_EOK;
    }
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), HVS5_DISPCTRLX_RESET) ||
        !BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), 0)) {
        return __Failed(hw, "channel stop", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HvsWritePlaneList(
    _In_  struct BcmDisplayHw*          hw,
    _In_  const struct BcmDisplayPlane* plane,
    _Out_ uint32_t*                     slotOut)
{
    uint32_t slot = (hw->NextSlotIndex & 1U) == 0 ? BCM_DISPLAY_DLIST_SLOT_0 : BCM_DISPLAY_DLIST_SLOT_1;
    uint32_t base = BCM_DISPLAY_SCALER_DLIST_OFFSET + slot * sizeof(uint32_t);
    uint32_t words[BCM_DISPLAY_DLIST_WORDS];
    uint32_t alphaMode;

    if (plane->DeviceAddress > UINT32_MAX) {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: image address 0x%llx is above 4 GiB",
                      (unsigned long long)plane->DeviceAddress);
        return __Failed(hw, "display list write", OS_EINVALPARAMS);
    }

    if (plane->Format == DisplayFormatArgb8888) {
        alphaMode = (HVS5_CTL2_ALPHA_MODE_PIPELINE << HVS5_CTL2_ALPHA_MODE_SHIFT) | HVS5_CTL2_ALPHA_PREMULT;
    } else if (plane->Format == DisplayFormatXrgb8888) {
        alphaMode = (HVS5_CTL2_ALPHA_MODE_FIXED << HVS5_CTL2_ALPHA_MODE_SHIFT);
    } else {
        BcmDisplayLog(&hw->Config.Platform, "bcm2711: image format %u is not supported", (unsigned int)plane->Format);
        return __Failed(hw, "display list write", OS_ENOTSUPPORTED);
    }

    words[0] = HVS5_CTL0_VALID |
               (8U << HVS5_CTL0_SIZE_SHIFT) |
               HVS5_CTL0_UNITY |
               (HVS5_CTL0_ORDER_ARGB << HVS5_CTL0_ORDER_SHIFT) |
               HVS5_CTL0_ALPHA_EXPAND |
               HVS5_CTL0_RGB_EXPAND |
               HVS5_CTL0_FORMAT_RGBA8888;
    words[1] = 0U;
    words[2] = alphaMode | (HVS5_CTL2_ALPHA_OPAQUE << HVS5_CTL2_ALPHA_SHIFT);
    words[3] = (plane->Height << 16) | (plane->Width & 0x1FFFU);
    words[4] = HVS5_DLIST_CONTEXT;
    words[5] = (uint32_t)plane->DeviceAddress;
    words[6] = HVS5_DLIST_CONTEXT;
    words[7] = plane->Stride & 0xFFFFU;
    words[8] = BCM_DISPLAY_CTL0_END;

    for (uint32_t i = 0; i < BCM_DISPLAY_DLIST_WORDS; i++) {
        if (!BcmDisplayRegWrite(&hw->Config.Scaler, base + i * sizeof(uint32_t), words[i])) {
            return __Failed(hw, "display list write", OS_EDEVFAULT);
        }
    }

    hw->NextSlotIndex ^= 1U;
    *slotOut = slot;
    return OS_EOK;
}

oserr_t
Bcm2711HvsInstallList(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel,
    _In_ uint32_t             slot)
{
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS5_DISPLIST(channel), slot)) {
        return __Failed(hw, "display list install", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HvsReadActiveList(
    _In_  struct BcmDisplayHw* hw,
    _In_  uint32_t             channel,
    _Out_ uint32_t*            listStartOut)
{
    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPLACT(channel), listStartOut)) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

// Reads the channel registers of struct BcmDisplayHwState and writes the
// scaler part of its Moving and Feed texts. Moving gets the channel status
// with its line counter and the frame counters of all three channels. Feed
// gets the global control and status words, DISPEOLN with the channel that
// feeds PV2 (the DSP4 mux), and the background word of the channel.
oserr_t
Bcm2711HvsDumpChannel(
    _In_  struct BcmDisplayHw*      hw,
    _In_  uint32_t                  channel,
    _Out_ struct BcmDisplayHwState* stateOut)
{
    uint32_t dispStat1 = 0;
    uint32_t dispStat2 = 0;
    uint32_t dispCtrl = 0;
    uint32_t dispStat = 0;
    uint32_t dispEoln = 0;
    uint32_t background = 0;
    uint32_t pv2Mux;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRLX(channel), &stateOut->ScalerChannelControl) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPSTATX(channel), &stateOut->ScalerChannelStatus) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPLIST(channel), &stateOut->ScalerListHead) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPLACT(channel), &stateOut->ScalerActiveList) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPSTAT1, &dispStat1) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPSTAT2, &dispStat2) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPCTRL, &dispCtrl) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPSTAT, &dispStat) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPEOLN, &dispEoln) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS5_DISPBKGNDX(channel), &background)) {
        return __Failed(hw, "state dump", OS_EDEVFAULT);
    }

    BcmDisplayStateAppend(stateOut->Moving, sizeof(stateOut->Moving),
                          "HVS stat 0x%08x line %u frames ch0 %u ch1 %u ch2 %u",
                          stateOut->ScalerChannelStatus,
                          stateOut->ScalerChannelStatus & HVS5_DISPSTATX_LINE_MASK,
                          (dispStat1 >> HVS5_DISPSTAT1_FRCNT0_SHIFT) & HVS5_FRCNT_MASK,
                          (dispStat1 >> HVS5_DISPSTAT1_FRCNT1_SHIFT) & HVS5_FRCNT_MASK,
                          (dispStat2 >> HVS5_DISPSTAT2_FRCNT2_SHIFT) & HVS5_FRCNT_MASK);

    BcmDisplayStateAppend(stateOut->Feed, sizeof(stateOut->Feed),
                          "HVS dispctrl 0x%08x dispstat 0x%08x eoln 0x%08x ",
                          dispCtrl, dispStat, dispEoln);
    pv2Mux = (dispEoln & HVS5_DISPEOLN_DSP4_MUX_MASK) >> HVS5_DISPEOLN_DSP4_MUX_SHIFT;
    if (pv2Mux < HVS5_CHANNELS) {
        BcmDisplayStateAppend(stateOut->Feed, sizeof(stateOut->Feed), "(PV2 from channel %u)", pv2Mux);
    } else {
        BcmDisplayStateAppend(stateOut->Feed, sizeof(stateOut->Feed), "(PV2 not connected)");
    }
    BcmDisplayStateAppend(stateOut->Feed, sizeof(stateOut->Feed), " bkgnd 0x%08x", background);
    return OS_EOK;
}
