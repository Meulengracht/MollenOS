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
 * BCM2711 HDMI0 encoder, VC5 PHY, CSC, timings, AVI InfoFrame and FIFO
 * recenter routines for the fixed 1920x1080 @ 60 Hz RGB mode.
 */

#include <bcm_display/hardware.h>
#include <string.h>
#include "registers.h"

#define __HDMI5_ACTIVE_TIMEOUT_MS   1000U
#define __HDMI5_RECENTER_TIMEOUT_US 2000U
#define __HDMI5_PACKET_TIMEOUT_MS   100U

// Logs a failed HDMI0 encoder or PHY step and returns status.
static oserr_t
__Failed(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          step,
    _In_ oserr_t              status)
{
    return BcmDisplayStepFailed(hw, "HDMI0", step, status);
}

struct __Vc5LaneTuning {
    uint8_t Preemphasis;
    uint8_t MainDriver;
    uint8_t ResSel;
    uint8_t TermResSel;
};

static uint64_t
__CalcVcoFreq(
    _In_  uint64_t  tmdsHz,
    _Out_ uint8_t*  vcoSelOut,
    _Out_ uint8_t*  vcoDivOut)
{
    uint64_t vco = tmdsHz;
    uint8_t  div = 0;

    while (vco < 3000000000ULL) {
        div++;
        vco = tmdsHz * (uint64_t)div * 10ULL;
    }
    *vcoSelOut = vco > 4500000000ULL ? 1U : 0U;
    *vcoDivOut = div;
    return vco;
}

static uint32_t
__CalcRmOffset(
    _In_ uint64_t vcoFreq)
{
    uint64_t offset = (vcoFreq * 2ULL) << 22;

    offset /= HDMI5_OSC_FREQ_HZ;
    offset >>= 2;
    return (uint32_t)(offset & 0x7FFFFFFFU);
}

static uint8_t
__CalcVcoGain(
    _In_ uint64_t vcoFreq)
{
    if (vcoFreq < 3350000000ULL) {
        return 0x0FU;
    }
    if (vcoFreq < 3700000000ULL) {
        return 0x0CU;
    }
    if (vcoFreq < 4050000000ULL) {
        return 0x06U;
    }
    if (vcoFreq < 4800000000ULL) {
        return 0x05U;
    }
    if (vcoFreq < 5200000000ULL) {
        return 0x07U;
    }
    return 0x02U;
}

static void
__GetLaneTuning(
    _In_  uint64_t               tmdsHz,
    _Out_ struct __Vc5LaneTuning* dataOut,
    _Out_ struct __Vc5LaneTuning* clkOut)
{
    if (tmdsHz <= 50000000ULL) {
        *dataOut = (struct __Vc5LaneTuning) { 0x0U, 0x0AU, 0x12U, 0x0U };
        *clkOut = (struct __Vc5LaneTuning) { 0x0U, 0x0AU, 0x18U, 0x0U };
    } else if (tmdsHz <= 165000000ULL) {
        *dataOut = (struct __Vc5LaneTuning) { 0x0U, 0x09U, 0x12U, 0x0U };
        *clkOut = (struct __Vc5LaneTuning) { 0x0U, 0x0CU, 0x18U, 0x3U };
    } else {
        *dataOut = (struct __Vc5LaneTuning) { 0x0U, 0x0FU, 0x12U, 0x1U };
        *clkOut = (struct __Vc5LaneTuning) { 0x0U, 0x0CU, 0x18U, 0x3U };
    }
}

// Turns off the HDMI0 DVP and stops its pixel clock before the start.
// The HDMI0 reset line of the dvp block is left alone. Linux
// (vc5_hdmi_reset) asks for a reset of that line, but the dvp block driver
// (clk-bcm2711-dvp.c) gives no reset time, so the reset code
// (reset_simple_reset) refuses the request before it touches a register.
// Linux never pulses the line. It only writes HDMI_DVP_CTL and
// HDMI_CLOCK_STOP, and this does the same.
oserr_t
Bcm2711HdmiReset(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t clkStop = 0;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_DVP_CTL, 0U) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Dvp, HDMI5_DVP_CLOCK_STOP, &clkStop) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI5_DVP_CLOCK_STOP, clkStop | HDMI5_DVP_CLOCK_STOP_PIXEL)) {
        return __Failed(hw, "reset", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HdmiPhyDisable(
    _In_ struct BcmDisplayHw* hw)
{
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, 0x0FU) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_POWERDOWN_CTL, HDMI5_PHY_PWRDN_RESET_VAL)) {
        return __Failed(hw, "PHY power down", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HdmiPhyInit(
    _In_ struct BcmDisplayHw* hw,
    _In_ uint64_t             tmdsHz)
{
    struct __Vc5LaneTuning dataLane;
    struct __Vc5LaneTuning clkLane;
    uint8_t                vcoSel = 0;
    uint8_t                vcoDiv = 0;
    uint64_t               vcoFreq;
    uint32_t               reg = 0;
    uint8_t                icp;
    oserr_t                status;

    vcoFreq = __CalcVcoFreq(tmdsHz, &vcoSel, &vcoDiv);
    icp = vcoFreq < 3700000000ULL ? 0x1CU : 0x18U;
    __GetLaneTuning(tmdsHz, &dataLane, &clkLane);

    status = Bcm2711HdmiPhyDisable(hw);
    if (status != OS_EOK) {
        return status;
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_POWERDOWN_CTL, HDMI5_PHY_PWRDN_RNDGEN)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, &reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    reg &= ~(HDMI5_PHY_RST_TX_0 | HDMI5_PHY_RST_TX_1 | HDMI5_PHY_RST_TX_2 | HDMI5_PHY_RST_TX_CK);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Rm, HDMI5_RM_CONTROL, &reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    reg |= HDMI5_RM_CTRL_FREEZE_COUNTERS | HDMI5_RM_CTRL_LOAD_INTEGRATOR | HDMI5_RM_CTRL_FREE_RUN;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Rm, HDMI5_RM_CONTROL, reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CAL_CFG_1, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CAL_CFG_1, reg & ~HDMI5_PHY_CAL1_MIN_MASK) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CAL_CFG_2, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CAL_CFG_2, reg & ~HDMI5_PHY_CAL2_MAX_MASK)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Rm, HDMI5_RM_OFFSET,
                            HDMI5_RM_OFFSET_ONLY | __CalcRmOffset(vcoFreq)) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_CLK_DIV, (uint32_t)vcoDiv << 8) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CAL_CFG_4, (0x0E14U << 16) | 0xE147U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CTL_0,
                            HDMI5_PHY_PLL0_ENA_VCO_CLK |
                            HDMI5_PHY_PLL0_VCO_CONT_EN |
                            HDMI5_PHY_PLL0_MASH11 |
                            ((uint32_t)vcoSel << HDMI5_PHY_PLL0_VCO_SEL_SHIFT))) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CTL_1, &reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    reg |= HDMI5_PHY_PLL1_DBL_EN |
           (3U << HDMI5_PHY_PLL1_POST_RST_SHIFT) |
           (1U << HDMI5_PHY_PLL1_DBL_DELAY_SHIFT) |
           (0x8AU << HDMI5_PHY_PLL1_CPP_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CTL_1, reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Rm, HDMI5_RM_FORMAT, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Rm, HDMI5_RM_FORMAT, reg | (2U << HDMI5_RM_FORMAT_SHIFT_SHIFT)) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CFG, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_PLL_CFG, reg | 1U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_TMDS_CLK_WORD_SEL, tmdsHz >= 340000000ULL ? 3U : 0U)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_CTL_3,
                            (uint32_t)icp | (1U << 8) | (1U << 10) | (3U << 6) | (4U << 17) | (6U << 12))) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_CTL_0,
                            ((uint32_t)dataLane.Preemphasis << 29) | ((uint32_t)dataLane.MainDriver << 24) |
                            ((uint32_t)dataLane.Preemphasis << 21) | ((uint32_t)dataLane.MainDriver << 16) |
                            ((uint32_t)dataLane.Preemphasis << 13) | ((uint32_t)dataLane.MainDriver << 8) |
                            ((uint32_t)clkLane.Preemphasis << 5) | (uint32_t)clkLane.MainDriver)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_CTL_1, &reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    reg |= ((uint32_t)dataLane.ResSel << 15) |
           ((uint32_t)dataLane.ResSel << 10) |
           ((uint32_t)dataLane.ResSel << 5) |
           (uint32_t)clkLane.ResSel;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_CTL_1, reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_CTL_2,
                            ((uint32_t)__CalcVcoGain(vcoFreq) << 16) |
                            ((uint32_t)dataLane.TermResSel << 12) |
                            ((uint32_t)dataLane.TermResSel << 8) |
                            ((uint32_t)dataLane.TermResSel << 4) |
                            (uint32_t)clkLane.TermResSel)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    // BCM2711 HDMI0 lane order: 0, 1, 2, CK.
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_CHANNEL_SWAP,
                            (3U << 12) | (2U << 8) | (1U << 4) | 0U)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }

    // Pulse PLL and divider resets out of reset.
    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, &reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    reg &= ~(HDMI5_PHY_RST_PLL_RESETB | HDMI5_PHY_RST_PLLDIV_RESETB);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    reg |= HDMI5_PHY_RST_PLL_RESETB | HDMI5_PHY_RST_PLLDIV_RESETB;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, reg)) {
        return __Failed(hw, "PHY setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HdmiConfigureTimings(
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

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_SCHEDULER_CONTROL, &sched)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    sched |= HDMI5_SCHED_MANUAL_FORMAT | HDMI5_SCHED_IGNORE_VSYNC_PRED;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_SCHEDULER_CONTROL, sched)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }

    htotal = mode->HActive + mode->HFrontPorch + mode->HSyncWidth + mode->HBackPorch;
    horza = (mode->VSyncPositive ? HDMI5_HORZA_VPOS : 0U) |
            (mode->HSyncPositive ? HDMI5_HORZA_HPOS : 0U) |
            (mode->HFrontPorch << HDMI5_HORZA_HFP_SHIFT) |
            (mode->HActive << HDMI5_HORZA_HAP_SHIFT);
    horzb = (mode->HBackPorch << HDMI5_HORZB_HBP_SHIFT) |
            (mode->HSyncWidth << HDMI5_HORZB_HSP_SHIFT);
    verta = (mode->VSyncWidth << HDMI5_VERTA_VSP_SHIFT) |
            (mode->VFrontPorch << HDMI5_VERTA_VFP_SHIFT) |
            (mode->VActive << HDMI5_VERTA_VAL_SHIFT);
    vertbEven = mode->VBackPorch << HDMI5_VERTB_VBP_SHIFT;
    vertbOdd = ((htotal >> 1) << HDMI5_VERTB_VSPO_SHIFT) | vertbEven;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_HORZA, horza) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_HORZB, horzb) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_VERTA0, verta) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_VERTA1, verta) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_VERTB0, vertbEven) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_VERTB1, vertbOdd)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }

    // 8 bpc deep color pack phase = 2, depth = 0, clear AVMUTE.
    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_DEEP_COLOR_CONFIG_1, &reg)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    reg &= ~(HDMI5_DEEP_COLOR_PHASE_MASK | HDMI5_DEEP_COLOR_DEPTH_MASK);
    reg |= (2U << HDMI5_DEEP_COLOR_PHASE_SHIFT);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_DEEP_COLOR_CONFIG_1, reg)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_GCP_WORD_1, &reg)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    reg &= ~(HDMI5_GCP_BYTE1_MASK | HDMI5_GCP_BYTE0_MASK);
    reg |= HDMI5_GCP_BYTE0_CLEAR_AVMUTE;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_GCP_WORD_1, reg) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_GCP_CONFIG, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_GCP_CONFIG, reg | HDMI5_GCP_CONFIG_ENABLE) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_MISC_CONTROL, &reg) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_MISC_CONTROL, reg & ~HDMI5_MISC_PIXEL_REP_MASK) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI5_DVP_CLOCK_STOP, 0U)) {
        return __Failed(hw, "timing setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HdmiConfigureCscAndFifo(
    _In_ struct BcmDisplayHw* hw)
{
    // Full-range RGB unity 3x4 matrix (signed 2.13 fixed point: 1.0 = 0x2000).
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_12_11, 0x00002000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_14_13, 0x00000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_22_21, 0x20000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_24_23, 0x00000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_32_31, 0x00000000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_34_33, 0x00002000U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI5_DVP_VEC_IF_CFG, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Dvp, HDMI5_DVP_VEC_IF_XBAR, HDMI5_VEC_XBAR_RGB) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_CHANNEL_CTL, 0U) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Csc, HDMI5_CSC_CTL,
                            HDMI5_CSC_CTL_ENABLE | HDMI5_CSC_CTL_MODE_CUSTOM) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, HDMI5_FIFO_CTL_MASTER_SLAVE_N)) {
        return __Failed(hw, "CSC and FIFO setup", OS_EDEVFAULT);
    }
    return OS_EOK;
}

// Waits until the HDMI block sends the packet of the AVI slot (sending is
// true) or has stopped sending it (sending is false). The status word has one
// bit for each packet slot, set while the block sends the packet of that
// slot. reachedOut is false when the bit has not changed after
// __HDMI5_PACKET_TIMEOUT_MS. Linux waits as long (vc4_hdmi_stop_packet and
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
    while (waited < __HDMI5_PACKET_TIMEOUT_MS) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_STATUS, &status)) {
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

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_CONFIG, HDMI5_RAM_PACKET_ENABLE)) {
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
        BcmDisplayLog(
            &hw->Config.Platform,
            "bcm2711: HDMI0 still sends the old AVI packet after %u ms, the InfoFrame is not written",
            __HDMI5_PACKET_TIMEOUT_MS
        );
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

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_CONFIG, &config)) {
        return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
    }
    config |= (1U << BCM_DISPLAY_AVI_PACKET_ID);
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_CONFIG, config)) {
        return __Failed(hw, "AVI InfoFrame write", OS_EDEVFAULT);
    }

    // Linux (vc4_hdmi_write_infoframe) waits here until the status word shows
    // the packet, and only logs when it does not. This does the same.
    status = __WaitForAviPacket(hw, true, &reached);
    if (status != OS_EOK) {
        return status;
    }
    if (!reached) {
        BcmDisplayLog(
            &hw->Config.Platform,
            "bcm2711: HDMI0 did not send the AVI packet within %u ms, going on",
            __HDMI5_PACKET_TIMEOUT_MS
        );
    }
    return OS_EOK;
}

static oserr_t
__RecenterFifo(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t drift = 0;
    uint32_t waited = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, &drift)) {
        return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
    }
    drift &= HDMI5_FIFO_VALID_WRITE_MASK;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, drift & ~HDMI5_FIFO_CTL_RECENTER) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, drift | HDMI5_FIFO_CTL_RECENTER)) {
        return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
    }

    if (hw->Config.Platform.DelayUs != NULL) {
        hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
    }
    
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, drift & ~HDMI5_FIFO_CTL_RECENTER) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, drift | HDMI5_FIFO_CTL_RECENTER)) {
        return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
    }

    while (waited < __HDMI5_RECENTER_TIMEOUT_US) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, &drift)) {
            return __Failed(hw, "FIFO recenter", OS_EDEVFAULT);
        }
        if ((drift & HDMI5_FIFO_CTL_RECENTER_DONE) != 0) {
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
                  "bcm2711: HDMI0 FIFO recenter did not report done within %u us, going on",
                  __HDMI5_RECENTER_TIMEOUT_US);
    return OS_EOK;
}

oserr_t
Bcm2711HdmiEnableVideo(
    _In_ struct BcmDisplayHw*           hw,
    _In_ const struct BcmDisplayTiming* mode)
{
    uint32_t vidctl = 0;
    uint32_t sched = 0;
    uint32_t waited = 0;
    oserr_t  status;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    vidctl &= ~(HDMI5_HD_VID_CTL_VSYNC_LOW | HDMI5_HD_VID_CTL_HSYNC_LOW);
    vidctl |= HDMI5_HD_VID_CTL_ENABLE |
              HDMI5_HD_VID_CTL_CLRRGB |
              HDMI5_HD_VID_CTL_UNDERFLOW_EN |
              HDMI5_HD_VID_CTL_FRAME_RST |
              HDMI5_HD_VID_CTL_BLANK_INSERT;
    if (!mode->VSyncPositive) {
        vidctl |= HDMI5_HD_VID_CTL_VSYNC_LOW;
    }
    if (!mode->HSyncPositive) {
        vidctl |= HDMI5_HD_VID_CTL_HSYNC_LOW;
    }

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    // Read the word again before the blank pixel bit is cleared. The colour
    // clear bit (CLRRGB) and the frame counter reset act once when they are
    // written, and they read back as 0. A second write of them, now with the
    // video enable bit set, stops the HDMI block from taking pixels: the
    // scaler fills its output buffer and no frame is sent (seen on the Pi 4
    // on 2026-12-20). Linux reads the word again here as well
    // (vc4_hdmi_encoder_post_crtc_enable).
    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    vidctl &= ~HDMI5_HD_VID_CTL_BLANKPIX;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, vidctl)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_SCHEDULER_CONTROL, &sched)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    sched |= HDMI5_SCHED_MODE_HDMI;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_SCHEDULER_CONTROL, sched)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    while (waited < __HDMI5_ACTIVE_TIMEOUT_MS) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_SCHEDULER_CONTROL, &sched)) {
            return __Failed(hw, "video start", OS_EDEVFAULT);
        }
        
        if ((sched & HDMI5_SCHED_HDMI_ACTIVE) != 0) {
            break;
        }

        if (hw->Config.Platform.DelayUs != NULL) {
            hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
        }
        waited++;
    }
    if ((sched & HDMI5_SCHED_HDMI_ACTIVE) == 0) {
        // Linux (vc4_hdmi_encoder_post_crtc_enable) only warns here and
        // goes on with the InfoFrame and the FIFO recenter. This does the same.
        BcmDisplayLog(
            &hw->Config.Platform,
            "bcm2711: HDMI0 scheduler did not report active within %u ms, going on",
            __HDMI5_ACTIVE_TIMEOUT_MS
        );
    }

    status = __WriteAviInfoFrame(hw, mode->Vic);
    if (status != OS_EOK) {
        return status;
    }
    return __RecenterFifo(hw);
}

oserr_t
Bcm2711HdmiDisableVideo(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t vidctl = 0;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI5_RAM_PACKET_CONFIG, HDMI5_RAM_PACKET_ENABLE) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &vidctl) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, vidctl | HDMI5_HD_VID_CTL_CLRRGB)) {
        return __Failed(hw, "video stop", OS_EDEVFAULT);
    }

    if (hw->Config.Platform.DelayUs != NULL) {
        hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &vidctl)) {
        return __Failed(hw, "video stop", OS_EDEVFAULT);
    }
    vidctl &= ~HDMI5_HD_VID_CTL_ENABLE;
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, vidctl)) {
        return __Failed(hw, "video stop", OS_EDEVFAULT);
    }
    return OS_EOK;
}

oserr_t
Bcm2711HdmiPowerdown(
    _In_ struct BcmDisplayHw* hw)
{
    uint32_t vidctl = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &vidctl) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, vidctl | HDMI5_HD_VID_CTL_BLANKPIX)) {
        return __Failed(hw, "power down", OS_EDEVFAULT);
    }
    return Bcm2711HdmiPhyDisable(hw);
}

// Reads the HDMI registers of struct BcmDisplayHwState and writes the
// Encoder text: HD_VID_CTL, the DVP clock stop word, the PHY reset and power
// down words, the RM control word and the hot plug word. Linux reads hot plug
// the same way on BCM2711 when the device tree names no hot plug GPIO
// (vc5_hdmi_hp_detect).
oserr_t
Bcm2711HdmiDumpState(
    _In_  struct BcmDisplayHw*      hw,
    _Out_ struct BcmDisplayHwState* stateOut)
{
    uint32_t videoControl = 0;
    uint32_t clockStop = 0;
    uint32_t phyReset = 0;
    uint32_t phyPowerdown = 0;
    uint32_t rmControl = 0;
    uint32_t hotplug = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_SCHEDULER_CONTROL, &stateOut->HdmiScheduler) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_FIFO_CTL, &stateOut->HdmiFifo) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hd, HDMI5_HD_VID_CTL, &videoControl) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Dvp, HDMI5_DVP_CLOCK_STOP, &clockStop) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_RESET_CTL, &phyReset) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Phy, HDMI5_PHY_POWERDOWN_CTL, &phyPowerdown) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Rm, HDMI5_RM_CONTROL, &rmControl) ||
        !BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI5_HOTPLUG, &hotplug)) {
        return __Failed(hw, "state dump", OS_EDEVFAULT);
    }

    BcmDisplayStateAppend(
        stateOut->Encoder, sizeof(stateOut->Encoder),
        "vid 0x%08x clock stop 0x%08x, PHY reset 0x%08x powerdown 0x%08x, "
        "RM control 0x%08x, hotplug 0x%08x (%s)",
        videoControl, clockStop, phyReset, phyPowerdown, rmControl, hotplug,
        (hotplug & HDMI5_HOTPLUG_CONNECTED) != 0 ? "connected" : "not connected"
    );
    return OS_EOK;
}
