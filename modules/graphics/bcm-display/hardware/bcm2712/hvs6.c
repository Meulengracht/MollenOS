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
 * BCM2712 HVS generation 6 (steppings C0 and D0) routines: probe, global
 * init, COB layout, CSC table preload, channel start/stop and 40-bit unscaled
 * linear RGB display list updates.
 */

#include <bcm_display/hardware.h>
#include "registers.h"

struct __Hvs6Offsets {
    uint32_t PriMap0;
    uint32_t PriMap1;
    uint32_t Disp0Ctrl0;
    uint32_t Disp0Ctrl1;
    uint32_t Disp0Lptrs;
    uint32_t Disp0Cob;
    uint32_t Disp0Status;
    uint32_t Disp0Dl;
    uint32_t Stride;
};

static const struct __Hvs6Offsets g_hvs6C0 = {
    .PriMap0 = HVS6C_PRI_MAP0,
    .PriMap1 = HVS6C_PRI_MAP1,
    .Disp0Ctrl0 = HVS6C_DISP0_CTRL0,
    .Disp0Ctrl1 = HVS6C_DISP0_CTRL1,
    .Disp0Lptrs = HVS6C_DISP0_LPTRS,
    .Disp0Cob = HVS6C_DISP0_COB,
    .Disp0Status = HVS6C_DISP0_STATUS,
    .Disp0Dl = HVS6C_DISP0_DL,
    .Stride = HVS6C_STRIDE
};

static const struct __Hvs6Offsets g_hvs6D0 = {
    .PriMap0 = HVS6D_PRI_MAP0,
    .PriMap1 = HVS6D_PRI_MAP1,
    .Disp0Ctrl0 = HVS6D_DISP0_CTRL0,
    .Disp0Ctrl1 = HVS6D_DISP0_CTRL1,
    .Disp0Lptrs = HVS6D_DISP0_LPTRS,
    .Disp0Cob = HVS6D_DISP0_COB,
    .Disp0Status = HVS6D_DISP0_STATUS,
    .Disp0Dl = HVS6D_DISP0_DL,
    .Stride = HVS6D_STRIDE
};

static const uint32_t g_hvs6C0Csc[6][3][5] = {
    { { 0x004A8542, 0x0, 0x0066254A, 0x0, 0xFF908A0D },
      { 0x004A8542, 0xFFE6ED5D, 0xFFCBF856, 0x0, 0x0043C9A3 },
      { 0x004A8542, 0x00811A54, 0x0, 0x0, 0xFF759502 } },
    { { 0x004A8542, 0x0, 0x0072BC44, 0x0, 0xFF83F312 },
      { 0x004A8542, 0xFFF25A22, 0xFFDDE4D0, 0x0, 0x00267064 },
      { 0x004A8542, 0x00873197, 0x0, 0x0, 0xFF6F7DC0 } },
    { { 0x004A8542, 0x0, 0x006B4A17, 0x0, 0xFF8B653F },
      { 0x004A8542, 0xFFF402D9, 0xFFDDE4D0, 0x0, 0x0024C7AE },
      { 0x004A8542, 0x008912CC, 0x0, 0x0, 0xFF6D9C8B } },
    { { 0x00400000, 0x0, 0x0059BA5E, 0x0, 0xFFA645A1 },
      { 0x00400000, 0xFFE9F9AC, 0xFFD24B97, 0x0, 0x0043BABB },
      { 0x00400000, 0x00716872, 0x0, 0x0, 0xFF8E978D } },
    { { 0x00400000, 0x0, 0x0064C985, 0x0, 0xFF9B367A },
      { 0x00400000, 0xFFF402E1, 0xFFE20A40, 0x0, 0x0029F2DE },
      { 0x00400000, 0x0076C226, 0x0, 0x0, 0xFF893DD9 } },
    { { 0x00400000, 0x0, 0x005E3F14, 0x0, 0xFFA1C0EB },
      { 0x00400000, 0xFFF577F6, 0xFFDB580F, 0x0, 0x002F2FFA },
      { 0x00400000, 0x007868DB, 0x0, 0x0, 0xFF879724 } }
};

static const uint32_t g_hvs6D0Csc[6][3][2] = {
    { { 0x1F002543, 0x00003313 }, { 0x18002543, 0xF377E5FC }, { 0x18002543, 0x408D0000 } },
    { { 0x1F002543, 0x0000395E }, { 0x18002543, 0xF92DEEF2 }, { 0x18002543, 0x43990000 } },
    { { 0x1F002543, 0x000035A0 }, { 0x18002543, 0xFA00EB20 }, { 0x18002543, 0x44800000 } },
    { { 0x00002000, 0x00002CDD }, { 0x18002000, 0xF4FDE926 }, { 0x18002000, 0x38B40000 } },
    { { 0x00002000, 0x00003265 }, { 0x18002000, 0xFA01F105 }, { 0x18002000, 0x3B610000 } },
    { { 0x00002000, 0x00002F30 }, { 0x18002000, 0xFABCEDB7 }, { 0x18002000, 0x3C340000 } }
};

// Logs a failed scaler step and returns status.
static oserr_t
__Failed(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          step,
    _In_ oserr_t              status)
{
    return BcmDisplayStepFailed(hw, "HVS6", step, status);
}

static const struct __Hvs6Offsets*
__Offsets(
    _In_ const struct BcmDisplayHw* hw)
{
    return hw->Stepping == BcmDisplaySteppingHvs6C0 ? &g_hvs6C0 : &g_hvs6D0;
}

oserr_t
Bcm2712HvsProbe(
    _InOut_ struct BcmDisplayHw*           hw,
    _Out_   enum BcmDisplayScalerStepping* steppingOut)
{
    uint32_t version = 0;
    uint32_t cxmSize = 0;
    uint32_t stepping;

    if (hw->Config.Scaler.Length < BCM_DISPLAY_SCALER_DLIST_OFFSET +
        (BCM_DISPLAY_DLIST_SLOT_1 + BCM_DISPLAY_DLIST_WORDS) * sizeof(uint32_t)) {
        return __Failed(hw, "probe (scaler window too short)", OS_EINVALPARAMS);
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS6_VERSION, &version)) {
        return __Failed(hw, "probe", OS_EDEVFAULT);
    }
    stepping = version & HVS6_VERSION_MASK;
    if (stepping == HVS6_VERSION_C0) {
        hw->Stepping = BcmDisplaySteppingHvs6C0;
    } else if (stepping == HVS6_VERSION_D0) {
        hw->Stepping = BcmDisplaySteppingHvs6D0;
    } else {
        BcmDisplayLog(&hw->Config.Platform, "bcm2712: unsupported HVS6 version 0x%08x", version);
        return OS_ENOTSUPPORTED;
    }

    if (!BcmDisplayRegRead(&hw->Config.Scaler, HVS6_CXM_SIZE, &cxmSize)) {
        return __Failed(hw, "probe", OS_EDEVFAULT);
    }
    hw->ListWords = cxmSize;
    *steppingOut = hw->Stepping;
    BcmDisplayLog(&hw->Config.Platform, "bcm2712: HVS6 %s detected (version=0x%08x, dlist=%u words)",
                  hw->Stepping == BcmDisplaySteppingHvs6C0 ? "C0" : "D0", version, cxmSize);
    return OS_EOK;
}

oserr_t
Bcm2712HvsInit(
    _In_ struct BcmDisplayHw* hw)
{
    const struct __Hvs6Offsets* offsets = __Offsets(hw);
    uint32_t                    base;
    uint32_t                    top;

    if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS6_CONTROL,
                            HVS6_CONTROL_HVS_EN |
                            (8U << HVS6_CONTROL_PF_LINES_SHIFT) |
                            (15U << HVS6_CONTROL_MAX_REQS_SHIFT))) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Scaler, offsets->PriMap0, 0xFFFFFFFFU) ||
        !BcmDisplayRegWrite(&hw->Config.Scaler, offsets->PriMap1, 0xFFFFFFFFU)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }

    if (hw->Stepping == BcmDisplaySteppingHvs6C0) {
        for (uint32_t i = 0; i < 6U; i++) {
            uint32_t cscBase = HVS6C_CSC_COEFF_BASE(i);

            for (uint32_t r = 0; r < 3U; r++) {
                for (uint32_t c = 0; c < 5U; c++) {
                    if (!BcmDisplayRegWrite(&hw->Config.Scaler, cscBase + (r * 5U + c) * 4U,
                                            g_hvs6C0Csc[i][r][c])) {
                        return __Failed(hw, "setup", OS_EDEVFAULT);
                    }
                }
            }
            if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS6C_CSC_CTRL(i), HVS6C_CSC_ENABLE)) {
                return __Failed(hw, "setup", OS_EDEVFAULT);
            }
        }
    } else {
        for (uint32_t i = 0; i < 6U; i++) {
            if (!BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_RED0(i), g_hvs6D0Csc[i][0][0]) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_RED1(i), g_hvs6D0Csc[i][0][1]) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_RED_CLAMP(i), 0xFFF00000U) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_CFG(i), 1U) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_GREEN0(i), g_hvs6D0Csc[i][1][0]) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_GREEN1(i), g_hvs6D0Csc[i][1][1]) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_GREEN_CLAMP(i), 0xFFF00000U) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_BLUE0(i), g_hvs6D0Csc[i][2][0]) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_BLUE1(i), g_hvs6D0Csc[i][2][1]) ||
                !BcmDisplayRegWrite(&hw->Config.Scaler, HVS6D_CSC_BLUE_CLAMP(i), 0xFFF00000U)) {
                return __Failed(hw, "setup", OS_EDEVFAULT);
            }
        }
    }

    // Composite Output Buffer (COB): ch2 gets 1 line, ch1 and ch0 get 4 lines each.
    base = 0U;
    top = HVS6_COB_LINE_WIDTH;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, offsets->Disp0Cob + 2U * offsets->Stride,
                            (top << 16) | base)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    base = top + 16U;
    top += HVS6_COB_LINE_WIDTH * HVS6_COB_NUM_LINES;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, offsets->Disp0Cob + 1U * offsets->Stride,
                            (top << 16) | base)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    base = top + 16U;
    top += HVS6_COB_LINE_WIDTH * HVS6_COB_NUM_LINES;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, offsets->Disp0Cob,
                            (top << 16) | base)) {
        return __Failed(hw, "setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HvsStartChannel(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel,
    _In_ uint32_t             width,
    _In_ uint32_t             height)
{
    const struct __Hvs6Offsets* offsets = __Offsets(hw);
    uint32_t                    ctrl0Offset = offsets->Disp0Ctrl0 + channel * offsets->Stride;
    uint32_t                    ctrl1Offset = offsets->Disp0Ctrl1 + channel * offsets->Stride;
    uint32_t                    ctrl1 = 0;

    if (!BcmDisplayRegWrite(&hw->Config.Scaler, ctrl0Offset, HVS6_DISP_CTRL0_RESET) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, ctrl1Offset, &ctrl1)) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }
    ctrl1 &= ~HVS6_DISP_CTRL1_INTLACE;
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, ctrl1Offset, ctrl1)) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }

    // HVS6 stores frame width and line count minus one.
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, ctrl0Offset,
                            HVS6_DISP_CTRL0_ENB |
                            ((width - 1U) << HVS6_DISP_CTRL0_FWIDTH_SHIFT) |
                            ((height - 1U) << HVS6_DISP_CTRL0_LINES_SHIFT))) {
        return __Failed(hw, "channel start", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HvsStopChannel(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel)
{
    const struct __Hvs6Offsets* offsets = __Offsets(hw);
    uint32_t                    ctrl0Offset = offsets->Disp0Ctrl0 + channel * offsets->Stride;
    uint32_t                    ctrl0 = 0;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, ctrl0Offset, &ctrl0)) {
        return __Failed(hw, "channel stop", OS_EDEVFAULT);
    }
    if ((ctrl0 & HVS6_DISP_CTRL0_ENB) == 0) {
        return OS_EOK;
    }
    if (!BcmDisplayRegWrite(&hw->Config.Scaler, ctrl0Offset, ctrl0 | HVS6_DISP_CTRL0_RESET) ||
        !BcmDisplayRegWrite(&hw->Config.Scaler, ctrl0Offset, ctrl0 & ~HVS6_DISP_CTRL0_ENB)) {
        return __Failed(hw, "channel stop", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HvsWritePlaneList(
    _In_  struct BcmDisplayHw*          hw,
    _In_  const struct BcmDisplayPlane* plane,
    _Out_ uint32_t*                     slotOut)
{
    uint32_t slot = (hw->NextSlotIndex & 1U) == 0 ? BCM_DISPLAY_DLIST_SLOT_0 : BCM_DISPLAY_DLIST_SLOT_1;
    uint32_t base = BCM_DISPLAY_SCALER_DLIST_OFFSET + slot * sizeof(uint32_t);
    uint32_t words[BCM_DISPLAY_DLIST_WORDS];
    uint32_t alphaMask = 0U;
    uint32_t alphaMode = 0U;

    if (plane->Format == DisplayFormatArgb8888) {
        alphaMode = HVS6_CTL2_ALPHA_PREMULT;
    } else if (plane->Format == DisplayFormatXrgb8888) {
        // Stepping D0 selects fixed opaque alpha in CTL0; C0 selects it in CTL2.
        if (hw->Stepping == BcmDisplaySteppingHvs6D0) {
            alphaMask = HVS6D_CTL0_ALPHA_MASK_FIXED;
        } else {
            alphaMode = HVS6_CTL2_ALPHA_MODE_FIXED;
        }
    } else {
        BcmDisplayLog(&hw->Config.Platform, "bcm2712: image format %u is not supported", (unsigned int)plane->Format);
        return __Failed(hw, "display list write", OS_ENOTSUPPORTED);
    }

    words[0] = HVS6_CTL0_VALID |
               (8U << HVS6_CTL0_NEXT_SHIFT) |
               HVS6_CTL0_ADDR_LINEAR |
               alphaMask |
               HVS6_CTL0_UNITY |
               (HVS6_CTL0_ORDER_ARGB << HVS6_CTL0_ORDER_SHIFT) |
               HVS6_CTL0_FORMAT_RGBA8888;
    words[1] = 0U;
    words[2] = alphaMode | (HVS6_CTL2_ALPHA_OPAQUE << HVS6_CTL2_ALPHA_SHIFT);
    words[3] = ((plane->Height - 1U) << 16) | ((plane->Width - 1U) & 0x1FFFU);
    words[4] = HVS6_DLIST_CONTEXT;
    words[5] = (uint32_t)((plane->DeviceAddress >> 32) & 0xFFU);
    words[6] = (uint32_t)(plane->DeviceAddress & 0xFFFFFFFFU);
    words[7] = plane->Stride & HVS6_PTR2_PITCH_MASK;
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
Bcm2712HvsInstallList(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint32_t             channel,
    _In_ uint32_t             slot)
{
    const struct __Hvs6Offsets* offsets = __Offsets(hw);

    if (!BcmDisplayRegWrite(&hw->Config.Scaler,
                            offsets->Disp0Lptrs + channel * offsets->Stride,
                            slot & HVS6_DISP_LPTRS_HEAD_MASK)) {
        return __Failed(hw, "display list install", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HvsReadActiveList(
    _In_  struct BcmDisplayHw* hw,
    _In_  uint32_t             channel,
    _Out_ uint32_t*            listStartOut)
{
    const struct __Hvs6Offsets* offsets = __Offsets(hw);
    uint32_t                    dl = 0;

    if (!BcmDisplayRegRead(&hw->Config.Scaler,
                           offsets->Disp0Dl + channel * offsets->Stride,
                           &dl)) {
        return OS_EDEVFAULT;
    }
    *listStartOut = dl & HVS6_DISP_DL_LACT_MASK;
    return OS_EOK;
}

// Reads the channel registers of struct BcmDisplayHwState and writes the
// scaler part of its Moving and Feed texts. Moving gets the channel status
// with its line and frame counters. Feed gets the global control word. HVS6
// has no output mux: channel 0 always feeds PV0.
oserr_t
Bcm2712HvsDumpChannel(
    _In_  struct BcmDisplayHw*      hw,
    _In_  uint32_t                  channel,
    _Out_ struct BcmDisplayHwState* stateOut)
{
    const struct __Hvs6Offsets* offsets = __Offsets(hw);
    uint32_t                    channelBase = channel * offsets->Stride;
    uint32_t                    dl = 0;
    uint32_t                    control = 0;

    if (!BcmDisplayRegRead(&hw->Config.Scaler, offsets->Disp0Ctrl0 + channelBase, &stateOut->ScalerChannelControl) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, offsets->Disp0Status + channelBase, &stateOut->ScalerChannelStatus) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, offsets->Disp0Lptrs + channelBase, &stateOut->ScalerListHead) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, offsets->Disp0Dl + channelBase, &dl) ||
        !BcmDisplayRegRead(&hw->Config.Scaler, HVS6_CONTROL, &control)) {
        return __Failed(hw, "state dump", OS_EDEVFAULT);
    }
    stateOut->ScalerActiveList = dl & HVS6_DISP_DL_LACT_MASK;

    BcmDisplayStateAppend(stateOut->Moving, sizeof(stateOut->Moving), "HVS stat 0x%08x line %u frames %u",
                          stateOut->ScalerChannelStatus,
                          stateOut->ScalerChannelStatus & HVS6_DISP_STATUS_YLINE_MASK,
                          (stateOut->ScalerChannelStatus & HVS6_DISP_STATUS_FRCNT_MASK) >>
                              HVS6_DISP_STATUS_FRCNT_SHIFT);
    BcmDisplayStateAppend(stateOut->Feed, sizeof(stateOut->Feed), "HVS control 0x%08x", control);
    return OS_EOK;
}
