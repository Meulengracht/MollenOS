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
 * BCM2712 HDMI0 encoder, VC6 PHY, CSC, timings, HDMI packets and FIFO
 * recenter routines for progressive RGB modes.
 */

#include <bcm_display/hardware.h>
#include <stdio.h>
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

/**
 * Settings of one output lane, one member for each field of its control word
 * (HDMI6_PHY_LANE_* in registers.h), in the order of the bits. The names are
 * those of Linux (struct vc6_phy_lane_settings), so a row can be compared with
 * it field by field.
 */
struct __Vc6LaneTuning {
    uint8_t ExtCurrentCtl;
    uint8_t FfeEnable;
    uint8_t SlewRateCtl;
    uint8_t FfePostTapEn;
    uint8_t LdmosBiasCtl;
    uint8_t ComModeLdmosEn;
    uint8_t EdgeSel;
    uint8_t ExtCurrentSrcHsEn;
    uint8_t TermCtl;
    uint8_t ExtCurrentSrcEn;
    uint8_t IntCurrentSrcEn;
    uint8_t IntCurrentCtl;
    uint8_t IntCurrentSrcHsEn;
    uint8_t MainTapCurrentSelect;
    uint8_t PostTapCurrentSelect;
    uint8_t SlewCtlSlowLoading;
    uint8_t SlewCtlSlowDriving;
    uint8_t FfePreTapEn;
};

/** Lane settings for every clock above the row before, up to MaxHz. */
struct __Vc6LaneRow {
    uint64_t               MaxHz;
    struct __Vc6LaneTuning Data;
    struct __Vc6LaneTuning Clock;
};

// The rows of Linux (vc6_hdmi_phy_settings) up to 297 MHz. A field that is not
// named is 0. Linux gives the three data lanes the same values in each row.
// Only the first row has run on a board, at 148.5 MHz.
static const struct __Vc6LaneRow g_laneRows[] = {
    {
        .MaxHz = 222000000ULL,
        .Data = {
            .ExtCurrentCtl = 8U,
            .LdmosBiasCtl = 1U,
            .ExtCurrentSrcEn = 1U,
            .IntCurrentCtl = 8U,
            .MainTapCurrentSelect = 7U
        },
        .Clock = {
            .ExtCurrentCtl = 8U,
            .LdmosBiasCtl = 1U,
            .ExtCurrentSrcEn = 1U,
            .IntCurrentCtl = 8U,
            .MainTapCurrentSelect = 7U
        }
    },
    {
        .MaxHz = 297000000ULL,
        .Data = {
            .ExtCurrentCtl = 12U,
            .LdmosBiasCtl = 1U,
            .TermCtl = 1U,
            .ExtCurrentSrcEn = 1U,
            .IntCurrentSrcEn = 1U
        },
        .Clock = {
            .ExtCurrentCtl = 12U,
            .LdmosBiasCtl = 1U,
            .TermCtl = 1U,
            .ExtCurrentSrcEn = 1U,
            .IntCurrentSrcEn = 1U,
            .IntCurrentSrcHsEn = 1U
        }
    }
};

// Returns the lane settings for a clock, or NULL when it is above every row.
static const struct __Vc6LaneRow*
__FindLaneRow(
    _In_ uint64_t tmdsHz)
{
    for (uint32_t i = 0; i < sizeof(g_laneRows) / sizeof(g_laneRows[0]); i++) {
        if (tmdsHz <= g_laneRows[i].MaxHz) {
            return &g_laneRows[i];
        }
    }
    return NULL;
}

// Puts the control word of a lane together from its fields.
static uint32_t
__LaneWord(
    _In_ const struct __Vc6LaneTuning* lane)
{
    return ((uint32_t)lane->ExtCurrentCtl << HDMI6_PHY_LANE_EXT_CURRENT_CTL_SHIFT) |
           ((uint32_t)lane->FfeEnable << HDMI6_PHY_LANE_FFE_ENABLE_SHIFT) |
           ((uint32_t)lane->SlewRateCtl << HDMI6_PHY_LANE_SLEW_RATE_CTL_SHIFT) |
           ((uint32_t)lane->FfePostTapEn << HDMI6_PHY_LANE_FFE_POST_TAP_EN_SHIFT) |
           ((uint32_t)lane->LdmosBiasCtl << HDMI6_PHY_LANE_LDMOS_BIAS_CTL_SHIFT) |
           ((uint32_t)lane->ComModeLdmosEn << HDMI6_PHY_LANE_COM_MODE_LDMOS_EN_SHIFT) |
           ((uint32_t)lane->EdgeSel << HDMI6_PHY_LANE_EDGE_SEL_SHIFT) |
           ((uint32_t)lane->ExtCurrentSrcHsEn << HDMI6_PHY_LANE_EXT_CURRENT_SRC_HS_EN_SHIFT) |
           ((uint32_t)lane->TermCtl << HDMI6_PHY_LANE_TERM_CTL_SHIFT) |
           ((uint32_t)lane->ExtCurrentSrcEn << HDMI6_PHY_LANE_EXT_CURRENT_SRC_EN_SHIFT) |
           ((uint32_t)lane->IntCurrentSrcEn << HDMI6_PHY_LANE_INT_CURRENT_SRC_EN_SHIFT) |
           ((uint32_t)lane->IntCurrentCtl << HDMI6_PHY_LANE_INT_CURRENT_CTL_SHIFT) |
           ((uint32_t)lane->IntCurrentSrcHsEn << HDMI6_PHY_LANE_INT_CURRENT_SRC_HS_EN_SHIFT) |
           ((uint32_t)lane->MainTapCurrentSelect << HDMI6_PHY_LANE_MAIN_TAP_CURRENT_SELECT_SHIFT) |
           ((uint32_t)lane->PostTapCurrentSelect << HDMI6_PHY_LANE_POST_TAP_CURRENT_SELECT_SHIFT) |
           ((uint32_t)lane->SlewCtlSlowLoading << HDMI6_PHY_LANE_SLEW_CTL_SLOW_LOADING_SHIFT) |
           ((uint32_t)lane->SlewCtlSlowDriving << HDMI6_PHY_LANE_SLEW_CTL_SLOW_DRIVING_SHIFT) |
           ((uint32_t)lane->FfePreTapEn << HDMI6_PHY_LANE_FFE_PRE_TAP_EN_SHIFT);
}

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
    const struct __Vc6LaneRow* lanes = __FindLaneRow(tmdsHz);
    uint32_t                   vcoDiv = 0;
    uint64_t                   vcoFreq;
    uint32_t                   pllReset = 0;
    oserr_t                    status;

    if (lanes == NULL) {
        return __Failed(hw, "PHY setup (no lane settings for the clock)", OS_ENOTSUPPORTED);
    }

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

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_0, __LaneWord(&lanes->Data)) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_1, __LaneWord(&lanes->Data)) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_2, __LaneWord(&lanes->Data)) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Phy, HDMI6_PHY_CTL_CK, __LaneWord(&lanes->Clock)) ||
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

// Logs a failed packet write with the name of the packet.
static oserr_t
__PacketFailed(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          name)
{
    char step[32];

    snprintf(step, sizeof(step), "%s InfoFrame write", name);
    return __Failed(hw, step, OS_EDEVFAULT);
}

// Waits until the HDMI block sends the packet of a slot (sending is true) or
// has stopped sending it (sending is false). The status word has one bit for
// each packet slot, set while the block sends the packet of that slot.
// reachedOut is false when the bit has not changed after
// __HDMI6_PACKET_TIMEOUT_MS. Linux waits as long (vc4_hdmi_stop_packet and
// vc4_hdmi_write_infoframe).
static oserr_t
__WaitForPacket(
    _In_  struct BcmDisplayHw* hw,
    _In_  const char*          name,
    _In_  uint32_t             slotBit,
    _In_  bool                 sending,
    _Out_ bool*                reachedOut)
{
    uint32_t status = 0;
    uint32_t waited = 0;

    *reachedOut = false;
    while (waited < __HDMI6_PACKET_TIMEOUT_MS) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_STATUS, &status)) {
            return __PacketFailed(hw, name);
        }
        if (((status & slotBit) != 0) == sending) {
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

// Writes one packet into its slot of the packet memory and has the HDMI block
// send it. The slot follows from the first byte of the packet, its type. Only
// the bit of this slot changes, so the packets of the other slots go on.
// bytes holds the packet with zeros up to the size of the slot.
//
// The packet memory must not change while the block still sends the old packet
// of the slot. Linux (vc4_hdmi_write_infoframe) waits for that and writes no
// packet when the wait runs out. This does the same. The picture then comes up
// without the packet.
static oserr_t
__WritePacket(
    _In_ struct BcmDisplayHw* hw,
    _In_ const char*          name,
    _In_ const uint8_t        bytes[BCM_DISPLAY_HDMI_PACKET_STRIDE])
{
    uint32_t slot = bytes[0] - 0x80U;
    uint32_t slotBit = 1U << slot;
    uint32_t offset = slot * BCM_DISPLAY_HDMI_PACKET_STRIDE;
    uint32_t config = 0;
    bool     reached = false;
    oserr_t  status;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, &config) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, config & ~slotBit)) {
        return __PacketFailed(hw, name);
    }
    status = __WaitForPacket(hw, name, slotBit, false, &reached);
    if (status != OS_EOK) {
        return status;
    }
    if (!reached) {
        BcmDisplayLog(
            &hw->Config.Platform,
            "bcm2712: HDMI0 still sends the old %s packet after %u ms, the InfoFrame is not written",
            name, __HDMI6_PACKET_TIMEOUT_MS
        );
        return OS_EOK;
    }

    for (uint32_t word = 0; word < BCM_DISPLAY_HDMI_PACKET_STRIDE / sizeof(uint32_t); word++) {
        if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Packet, offset + word * (uint32_t)sizeof(uint32_t),
                                BcmDisplayPacketWord(bytes, word))) {
            return __PacketFailed(hw, name);
        }
    }

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, &config) ||
        !BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, config | slotBit)) {
        return __PacketFailed(hw, name);
    }

    // Linux waits here until the status word shows the packet, and only logs
    // when it does not. This does the same.
    status = __WaitForPacket(hw, name, slotBit, true, &reached);
    if (status != OS_EOK) {
        return status;
    }
    if (!reached) {
        BcmDisplayLog(
            &hw->Config.Platform,
            "bcm2712: HDMI0 did not send the %s packet within %u ms, going on",
            name, __HDMI6_PACKET_TIMEOUT_MS
        );
    }
    return OS_EOK;
}

// Switches every packet slot off, as the firmware or an earlier mode may have
// left some on, and writes the packets of the mode. A DVI monitor gets none.
// The AVI packet comes first and then the vendor packet, as in Linux. The
// switch off must stay before the first packet: done again for the second one,
// it would stop the first.
static oserr_t
__SendPackets(
    _In_ struct BcmDisplayHw*               hw,
    _In_ const struct BcmDisplayOutputMode* mode)
{
    uint8_t bytes[BCM_DISPLAY_HDMI_PACKET_STRIDE];
    oserr_t status;

    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_RAM_PACKET_CONFIG, HDMI6_RAM_PACKET_ENABLE)) {
        return __Failed(hw, "packet switch off", OS_EDEVFAULT);
    }
    if (mode->Signal != BcmDisplaySignalHdmi) {
        return OS_EOK;
    }

    memset(bytes, 0, sizeof(bytes));
    BcmDisplayBuildAviInfoFrame(&mode->Timing, bytes);
    status = __WritePacket(hw, "AVI", bytes);
    if (status != OS_EOK || !mode->VendorPacket) {
        return status;
    }

    memset(bytes, 0, sizeof(bytes));
    BcmDisplayBuildVendorInfoFrame(&mode->Timing, bytes);
    return __WritePacket(hw, "vendor", bytes);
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

// Switches the HDMI block to HDMI or to DVI and waits until it reports the
// change. The mode bit is cleared for DVI, as the firmware or an earlier mode
// may have left it set. Linux (vc4_hdmi_encoder_post_crtc_enable) only warns
// when the wait runs out and goes on. This does the same.
static oserr_t
__SelectSignal(
    _In_ struct BcmDisplayHw*  hw,
    _In_ enum BcmDisplaySignal signal)
{
    bool     hdmi = signal == BcmDisplaySignalHdmi;
    uint32_t sched = 0;
    uint32_t waited = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, &sched)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }
    if (hdmi) {
        sched |= HDMI6_SCHED_MODE_HDMI;
    } else {
        sched &= ~HDMI6_SCHED_MODE_HDMI;
    }
    if (!BcmDisplayRegWrite(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, sched)) {
        return __Failed(hw, "video start", OS_EDEVFAULT);
    }

    while (waited < __HDMI6_ACTIVE_TIMEOUT_MS) {
        if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_SCHEDULER_CONTROL, &sched)) {
            return __Failed(hw, "video start", OS_EDEVFAULT);
        }
        if (((sched & HDMI6_SCHED_HDMI_ACTIVE) != 0) == hdmi) {
            return OS_EOK;
        }
        if (hw->Config.Platform.DelayUs != NULL) {
            hw->Config.Platform.DelayUs(hw->Config.Platform.Context, 1000U);
        }
        waited++;
    }
    BcmDisplayLog(
        &hw->Config.Platform,
        "bcm2712: HDMI0 scheduler did not report %s within %u ms, going on",
        hdmi ? "active" : "HDMI as off", __HDMI6_ACTIVE_TIMEOUT_MS
    );
    return OS_EOK;
}

oserr_t
Bcm2712HdmiEnableVideo(
    _In_ struct BcmDisplayHw*               hw,
    _In_ const struct BcmDisplayOutputMode* mode)
{
    uint32_t vidctl = 0;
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
    if (!mode->Timing.VSyncPositive) {
        vidctl |= HDMI6_HD_VID_CTL_VSYNC_LOW;
    }
    if (!mode->Timing.HSyncPositive) {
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

    status = __SelectSignal(hw, mode->Signal);
    if (status != OS_EOK) {
        return status;
    }
    status = __SendPackets(hw, mode);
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
// up words and the RM control word. The hot plug word is left out.
// Bcm2712HdmiReadHotplug reads it.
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

// Reads the hot plug word. Linux reads the state the same way
// (vc5_hdmi_hp_detect, which it uses for both SoCs).
oserr_t
Bcm2712HdmiReadHotplug(
    _In_  struct BcmDisplayHw*      hw,
    _Out_ struct BcmDisplayHotplug* hotplugOut)
{
    uint32_t value = 0;

    if (!BcmDisplayRegRead(&hw->Config.Hdmi.Hdmi, HDMI6_HOTPLUG, &value)) {
        return __Failed(hw, "hot plug read", OS_EDEVFAULT);
    }
    hotplugOut->RawValue = value;
    hotplugOut->State = (value & HDMI6_HOTPLUG_CONNECTED) != 0
        ? BcmDisplayMonitorConnected
        : BcmDisplayMonitorAbsent;
    return OS_EOK;
}
