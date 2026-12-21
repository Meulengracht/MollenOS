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
 * BCM2712 HDMI0 encoder, VC6 PHY, CSC, timings, AVI InfoFrame and FIFO
 * recenter routines for the fixed 1920x1080 @ 60 Hz RGB mode.
 */

#include <bcm_display/hardware.h>
#include <string.h>
#include "registers.h"

#define __HDMI6_ACTIVE_TIMEOUT_MS   1000U
#define __HDMI6_RECENTER_TIMEOUT_US 2000U
#define __HDMI6_PACKET_TIMEOUT_MS   100U

// Logs a failed HDMI0 encoder or PHY step and returns status.
static oserr_t
__Failed(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          step,
    _In_ oserr_t              status)
{
    return BcmDisplayStepFailed(hw, "HDMI0", step, status);
}

// Tier 0 VC6 PHY lane control word (0..222 MHz): ext_current_ctl=8,
// ldmos_bias_ctl=1, ext_current_src_en=1, int_current_ctl=8,
// main_tap_current_select=7.
#define __VC6_LANE_CTL_TIER0 \
    ((8U << 28) | (1U << 23) | (1U << 17) | (8U << 12) | (7U << 8))

static uint64_t
__CalcVcoFreq(
    _In_  uint64_t  tmdsHz,
    _Out_ uint32_t* vcoDivOut)
{
    uint32_t minDiv = 0;
    uint32_t maxDiv;
    uint32_t div = 0;

    while (tmdsHz * (uint64_t)div * 10ULL < HDMI6_VCO_MIN_HZ) {
        div++;
    }
    minDiv = div;
    while (tmdsHz * (uint64_t)(div + 1U) * 10ULL < HDMI6_VCO_MAX_HZ) {
        div++;
    }
    maxDiv = div;
    div = minDiv + (maxDiv - minDiv) / 2U;
    *vcoDivOut = div;
    return tmdsHz * (uint64_t)div * 10ULL;
}

static uint32_t
__CalcRmOffset(
    _In_ uint64_t vcoFreq)
{
    uint64_t offset = (vcoFreq * 2ULL) << 22;

    offset /= HDMI6_OSC_FREQ_HZ;
    offset >>= 2;
    return (uint32_t)(offset & 0x7FFFFFFFU);
}

oserr_t
Bcm2712HdmiReset(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t clkStop = 0;
    oserr_t  status;

    if (hw->Config.Platform.ResetHdmi != NULL) {
        status = hw->Config.Platform.ResetHdmi(hw->Config.Platform.Context);
        if (status != OS_EOK) {
            return __Failed(hw, "reset (dvp reset line)", status);
        }
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI6_HD_DVP_CTL, 0U) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Dvp, HDMI6_DVP_CLOCK_STOP, &clkStop) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI6_DVP_CLOCK_STOP, clkStop | HDMI6_DVP_CLOCK_STOP_PIXEL)) {
        return __Failed(hw, "reset", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HdmiPhyDisable(
    _In_ struct BcmDisplayHw* hw)
{
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_RESET_CTL, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_POWERUP_CTL, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_POST_KDIV, HDMI6_PHY_POST_KDIV_BYPASS)) {
        return __Failed(hw, "PHY power down", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HdmiPhyInit(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint64_t             tmdsHz)
{
    uint32_t vcoDiv = 0;
    uint64_t vcoFreq;
    uint32_t pllReset = 0;
    oserr_t  status;

    vcoFreq = __CalcVcoFreq(tmdsHz, &vcoDiv);

    status = Bcm2712HdmiPhyDisable(hw);
    if (status != OS_EOK) {
        return status;
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_0, 0x810C6000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_1, 0x00B8C451U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_2, 0x46402E31U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_3, 0x00B8C005U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_4, 0x42410261U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_5, 0xCC021001U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_6, 0xC8301C80U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_7, 0xB0804444U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_MISC_8, 0xF80F8000U)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_REFCLK, HDMI6_PHY_REFCLK_CMOS | 54U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_RESET_CTL, 0x7FU) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Rm, HDMI6_RM_OFFSET,
                            HDMI6_RM_OFFSET_ONLY | __CalcRmOffset(vcoFreq)) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_VCOCLK_DIV,
                            HDMI6_PHY_VCODIV_EN | (vcoDiv & 0x3FFU)) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_CFG, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_POST_KDIV,
                            (2U << HDMI6_PHY_POST_KDIV_CLK0_SHIFT) | 1U)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_0, __VC6_LANE_CTL_TIER0) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_1, __VC6_LANE_CTL_TIER0) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_2, __VC6_LANE_CTL_TIER0) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_CK, __VC6_LANE_CTL_TIER0) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_TMDS_CLK_WORD_SEL,
                            tmdsHz >= 340000000ULL ? 3U : 0U)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_POWERUP_CTL,
                            HDMI6_PHY_POWERUP_BG |
                            HDMI6_PHY_POWERUP_LDO |
                            HDMI6_PHY_POWERUP_BIAS |
                            HDMI6_PHY_POWERUP_TX_CK |
                            HDMI6_PHY_POWERUP_TX_2 |
                            HDMI6_PHY_POWERUP_TX_1 |
                            HDMI6_PHY_POWERUP_TX_0) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_POWERUP_CTL, HDMI6_PHY_PLL_PWRUP)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_RESET_CTL, &pllReset) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_RESET_CTL,
                            pllReset & ~HDMI6_PHY_PLL_RESETB) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_PLL_RESET_CTL,
                            pllReset | HDMI6_PHY_PLL_RESETB)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HdmiConfigureTimings(
    _In_ struct BcmDisplayHw*           hw,
    _In_ const struct BcmDisplayTiming* mode)
{
    uint32_t sched = 0;
    uint32_t horza;
    uint32_t horzb;
    uint32_t htotal;
    uint32_t verta;
    uint32_t vertbEven;
    uint32_t vertbOdd;
    uint32_t reg = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, &sched)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    sched |= HDMI6_SCHED_MANUAL_FORMAT | HDMI6_SCHED_IGNORE_VSYNC_PRED;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, sched)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }

    htotal = mode->HActive + mode->HFrontPorch + mode->HSyncWidth + mode->HBackPorch;
    horza = (mode->VSyncPositive ? HDMI6_HORZA_VPOS : 0U) |
            (mode->HSyncPositive ? HDMI6_HORZA_HPOS : 0U) |
            (mode->HFrontPorch << HDMI6_HORZA_HFP_SHIFT) |
            (mode->HActive << HDMI6_HORZA_HAP_SHIFT);
    horzb = (mode->HBackPorch << HDMI6_HORZB_HBP_SHIFT) |
            (mode->HSyncWidth << HDMI6_HORZB_HSP_SHIFT);
    verta = (mode->VSyncWidth << HDMI6_VERTA_VSP_SHIFT) |
            (mode->VFrontPorch << HDMI6_VERTA_VFP_SHIFT) |
            (mode->VActive << HDMI6_VERTA_VAL_SHIFT);
    vertbEven = mode->VBackPorch << HDMI6_VERTB_VBP_SHIFT;
    vertbOdd = ((htotal >> 1) << HDMI6_VERTB_VSPO_SHIFT) | vertbEven;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_HORZA, horza) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_HORZB, horzb) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_VERTA0, verta) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_VERTA1, verta) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_VERTB0, vertbEven) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_VERTB1, vertbOdd)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_DEEP_COLOR_CONFIG_1, &reg)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    reg &= ~(HDMI6_DEEP_COLOR_PHASE_MASK | HDMI6_DEEP_COLOR_DEPTH_MASK);
    reg |= (2U << HDMI6_DEEP_COLOR_PHASE_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_DEEP_COLOR_CONFIG_1, reg)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_GCP_WORD_1, &reg)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    reg &= ~(HDMI6_GCP_BYTE1_MASK | HDMI6_GCP_BYTE0_MASK);
    reg |= HDMI6_GCP_BYTE0_CLEAR_AVMUTE;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_GCP_WORD_1, reg) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_GCP_CONFIG, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_GCP_CONFIG, reg | HDMI6_GCP_CONFIG_ENABLE) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_MISC_CONTROL, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_MISC_CONTROL, reg & ~HDMI6_MISC_PIXEL_REP_MASK) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI6_DVP_CLOCK_STOP, 0U)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HdmiConfigureCscAndFifo(
    _In_ struct BcmDisplayHw* hw)
{
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_12_11, 0x00002000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_14_13, 0x00000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_22_21, 0x20000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_24_23, 0x00000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_32_31, 0x00000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_34_33, 0x00002000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI6_DVP_VEC_IF_CFG, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI6_DVP_VEC_IF_XBAR, HDMI6_VEC_XBAR_RGB) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_CHANNEL_CTL, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI6_CSC_CTL,
                            HDMI6_CSC_CTL_ENABLE | HDMI6_CSC_CTL_MODE_CUSTOM) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, HDMI6_FIFO_CTL_MASTER_SLAVE_N)) {
        return __Failed(hw, "CSC and FIFO setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

// Waits until the HDMI block sends the packet of the AVI slot (sending is
// true) or has stopped sending it (sending is false). The status word has one
// bit for each packet slot, set while the block sends the packet of that
// slot. reachedOut is false when the bit has not changed after
// __HDMI6_PACKET_TIMEOUT_MS. Linux waits as long (vc4_hdmi_stop_packet and
// vc4_hdmi_write_infoframe).
static oserr_t
__WaitForAviPacket(
    _In_  struct BcmDisplayHw* hw,
    _In_  bool                 sending,
    _Out_ bool*                reachedOut)
{
    uint32_t status = 0;
    uint32_t waited = 0;

    *reachedOut = false;
    while (waited < __HDMI6_PACKET_TIMEOUT_MS) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_STATUS, &status)) {
            return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
        }
        if (((status & (1U << BCM_DISPLAY_AVI_PACKET_ID)) != 0) == sending) {
            *reachedOut = true;
            return OS_EOK;
        }
        if (hw->Config.Platform.DelayUs != NULL) {
            hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
        }
        waited++;
    }
    return OS_EOK;
}

static oserr_t
__WriteAviInfoFrame(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint8_t              vic)
{
    uint8_t  buffer[BCM_DISPLAY_HDMI_PACKET_STRIDE];
    uint32_t packetReg = BCM_DISPLAY_HDMI_PACKET_STRIDE * BCM_DISPLAY_AVI_PACKET_ID;
    uint32_t packetEnd = packetReg + BCM_DISPLAY_HDMI_PACKET_STRIDE;
    uint32_t config = 0;
    bool     reached = false;
    oserr_t  status;

    memset(buffer, 0, sizeof(buffer));
    BcmDisplayBuildAviInfoFrame(vic, buffer);

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, HDMI6_RAM_PACKET_ENABLE)) {
        return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
    }

    // The write above switched every packet slot off. The HDMI block may
    // still send the old packet of the AVI slot, and the packet memory must
    // not change while it does. Linux (vc4_hdmi_stop_packet) waits for the
    // slot here and writes no InfoFrame when the wait runs out. This does the
    // same. The picture then comes up without the InfoFrame.
    status = __WaitForAviPacket(hw, false, &reached);
    if (status != OS_EOK) {
        return status;
    }
    if (!reached) {
        BcmDisplayLog(&hw->Config.Platform,
                      "bcm2712: HDMI0 still sends the old AVI packet after %u ms, the InfoFrame is not written",
                      __HDMI6_PACKET_TIMEOUT_MS);
        return OS_EOK;
    }

    for (uint32_t i = 0; i < BCM_DISPLAY_AVI_FRAME_BYTES; i += 7U) {
        uint32_t headerWord = (uint32_t)buffer[i] |
                              ((uint32_t)buffer[i + 1U] << 8) |
                              ((uint32_t)buffer[i + 2U] << 16);
        uint32_t dataWord = (uint32_t)buffer[i + 3U] |
                            ((uint32_t)buffer[i + 4U] << 8) |
                            ((uint32_t)buffer[i + 5U] << 16) |
                            ((uint32_t)buffer[i + 6U] << 24);
        if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Packet, packetReg, headerWord)) {
            return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
        }
        packetReg += 4U;
        if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Packet, packetReg, dataWord)) {
            return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
        }
        packetReg += 4U;
    }
    while (packetReg < packetEnd) {
        if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Packet, packetReg, 0U)) {
            return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
        }
        packetReg += 4U;
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, &config)) {
        return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
    }
    config |= (1U << BCM_DISPLAY_AVI_PACKET_ID);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, config)) {
        return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
    }

    // Linux (vc4_hdmi_write_infoframe) waits here until the status word shows
    // the packet, and only logs when it does not. This does the same.
    status = __WaitForAviPacket(hw, true, &reached);
    if (status != OS_EOK) {
        return status;
    }
    if (!reached) {
        BcmDisplayLog(&hw->Config.Platform,
                      "bcm2712: HDMI0 did not send the AVI packet within %u ms, going on",
                      __HDMI6_PACKET_TIMEOUT_MS);
    }
    return OS_EOK;
}

static oserr_t
__RecenterFifo(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t drift = 0;
    uint32_t waited = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, &drift)) {
        return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
    }
    drift &= HDMI6_FIFO_VALID_WRITE_MASK;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, drift & ~HDMI6_FIFO_CTL_RECENTER) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, drift | HDMI6_FIFO_CTL_RECENTER)) {
        return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
    }
    if (hw->Config.Platform.DelayUs != NULL) {
        hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
    }
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, drift & ~HDMI6_FIFO_CTL_RECENTER) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, drift | HDMI6_FIFO_CTL_RECENTER)) {
        return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
    }

    while (waited < __HDMI6_RECENTER_TIMEOUT_US) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, &drift)) {
            return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
        }
        if ((drift & HDMI6_FIFO_CTL_RECENTER_DONE) != 0) {
            return OS_EOK;
        }
        if (hw->Config.Platform.DelayUs != NULL) {
            hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 100U);
        }
        waited += 100U;
    }

    // Linux (vc4_hdmi_recenter_fifo) only warns when the done bit stays
    // clear and keeps the output running. The picture may still come up, so
    // this does the same.
    BcmDisplayLog(&hw->Config.Platform,
                  "bcm2712: HDMI0 FIFO recenter did not report done within %u us, going on",
                  __HDMI6_RECENTER_TIMEOUT_US);
    return OS_EOK;
}

oserr_t
Bcm2712HdmiEnableVideo(
    _In_ struct BcmDisplayHw*           hw,
    _In_ const struct BcmDisplayTiming* mode)
{
    uint32_t vidctl = 0;
    uint32_t sched = 0;
    uint32_t waited = 0;
    oserr_t  status;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, &vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    vidctl &= ~(HDMI6_HD_VID_CTL_VSYNC_LOW | HDMI6_HD_VID_CTL_HSYNC_LOW);
    vidctl |= HDMI6_HD_VID_CTL_ENABLE |
              HDMI6_HD_VID_CTL_CLRRGB |
              HDMI6_HD_VID_CTL_UNDERFLOW_EN |
              HDMI6_HD_VID_CTL_FRAME_RST |
              HDMI6_HD_VID_CTL_BLANK_INSERT;
    if (!mode->VSyncPositive) {
        vidctl |= HDMI6_HD_VID_CTL_VSYNC_LOW;
    }
    if (!mode->HSyncPositive) {
        vidctl |= HDMI6_HD_VID_CTL_HSYNC_LOW;
    }
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    // Read the word again before the blank pixel bit is cleared, as Linux
    // does (vc4_hdmi_encoder_post_crtc_enable). The colour clear bit (CLRRGB)
    // and the frame counter reset must be written once only. On BCM2711 a
    // second write of them stops the output (see Bcm2711HdmiEnableVideo).
    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, &vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    vidctl &= ~HDMI6_HD_VID_CTL_BLANKPIX;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, &sched)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    sched |= HDMI6_SCHED_MODE_HDMI;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, sched)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    while (waited < __HDMI6_ACTIVE_TIMEOUT_MS) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, &sched)) {
            return __Failed(hw, "video start", OS_EDEVFAULT);
        }
        if ((sched & HDMI6_SCHED_HDMI_ACTIVE) != 0) {
            break;
        }
        if (hw->Config.Platform.DelayUs != NULL) {
            hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
        }
        waited++;
    }
    if ((sched & HDMI6_SCHED_HDMI_ACTIVE) == 0) {
        // Linux (vc4_hdmi_encoder_post_crtc_enable) only warns here and
        // goes on with the InfoFrame and the FIFO recenter. This does the same.
        BcmDisplayLog(&hw->Config.Platform,
                      "bcm2712: HDMI0 scheduler did not report active within %u ms, going on",
                      __HDMI6_ACTIVE_TIMEOUT_MS);
    }

    status = __WriteAviInfoFrame(hw, mode->Vic);
    if (status != OS_EOK) {
        return status;
    }
    return __RecenterFifo(hw);
}

oserr_t
Bcm2712HdmiDisableVideo(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t vidctl = 0;

    // On BCM2712, clearing HDMI6_HD_VID_CTL_ENABLE hangs the system.
    // Set CLRRGB and BLANKPIX instead and keep the enable bit as found.
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, HDMI6_RAM_PACKET_ENABLE) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, &vidctl) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL,
                            vidctl | HDMI6_HD_VID_CTL_CLRRGB | HDMI6_HD_VID_CTL_BLANKPIX)) {
        return __Failed(hw, "video stop", OS_EDEVFAULT);
    }
    if (hw->Config.Platform.DelayUs != NULL) {
        hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
    }
    return OS_EOK;
}

oserr_t
Bcm2712HdmiPowerdown(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t vidctl = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, &vidctl) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, vidctl | HDMI6_HD_VID_CTL_BLANKPIX)) {
        return __Failed(hw, "power down", OS_EDEVFAULT);
    }
    return Bcm2712HdmiPhyDisable(hw);
}

// Reads the HDMI registers of struct BcmDisplayHwState and writes the
// Encoder text: HD_VID_CTL, the DVP clock stop word, the PHY reset and power
// up words and the RM control word. Hot plug is left out: Linux reads it on
// BCM2712 only through the hot plug GPIO, and this driver has no GPIO access.
oserr_t
Bcm2712HdmiDumpState(
    _In_  struct BcmDisplayHw*      hw,
    _Out_ struct BcmDisplayHwState* stateOut)
{
    uint32_t videoControl = 0;
    uint32_t clockStop = 0;
    uint32_t phyReset = 0;
    uint32_t phyPowerup = 0;
    uint32_t rmControl = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, &stateOut->HdmiScheduler) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_FIFO_CTL, &stateOut->HdmiFifo) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI6_HD_VID_CTL, &videoControl) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Dvp, HDMI6_DVP_CLOCK_STOP, &clockStop) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI6_PHY_RESET_CTL, &phyReset) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI6_PHY_POWERUP_CTL, &phyPowerup) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Rm, HDMI6_RM_CONTROL, &rmControl)) {
        return __Failed(hw, "state dump", OS_EDEVFAULT);
    }
    BcmDisplayStateAppend(stateOut->Encoder, sizeof(stateOut->Encoder),
                          "vid 0x%08x clock stop 0x%08x, PHY reset 0x%08x powerup 0x%08x, RM control 0x%08x",
                          videoControl, clockStop, phyReset, phyPowerup, rmControl);
    return OS_EOK;
}
