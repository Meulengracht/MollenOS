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
 * Register offsets and bitfields for BCM2711 (Raspberry Pi 4):
 * - Hardware Video Scaler (HVS generation 5)
 * - Pixel Valve 2 (HDMI0)
 * - HDMI0 encoder, HD, DVP, CSC, RM and VC5 PHY blocks
 *
 * The offsets of the state dump registers (HVS5_DISPSTAT1, HVS5_DISPSTAT2,
 * the line and frame count fields, PV2_STAT and HDMI5_HOTPLUG) come from
 * Linux rpi-6.12.y drivers/gpu/drm/vc4/vc4_regs.h and vc4_hdmi_regs.h
 * (vc5_hdmi_hdmi0_fields).
 */

#ifndef __BCM2711_DISPLAY_REGISTERS_H__
#define __BCM2711_DISPLAY_REGISTERS_H__

#include <stdint.h>

// ---------------------------------------------------------------------------
// HVS generation 5 (BCM2711, node hvs@7e400000)
// ---------------------------------------------------------------------------
#define HVS5_DISPCTRL                  0x0000U
#define HVS5_DISPCTRL_ENABLE           (1U << 31)
#define HVS5_DISPCTRL_PANIC2_SHIFT     28U
#define HVS5_DISPCTRL_PANIC1_SHIFT     26U
#define HVS5_DISPCTRL_PANIC0_SHIFT     24U
#define HVS5_DISPCTRL_PANIC_MASK       ((3U << 28) | (3U << 26) | (3U << 24))
#define HVS5_DISPCTRL_DSP3_MUX_SHIFT   18U
#define HVS5_DISPCTRL_DSP3_MUX_MASK    (3U << 18)
#define HVS5_DISPCTRL_SLVEIRQ          (1U << 5)
#define HVS5_DISPCTRL_DMAEIRQ          (1U << 4)
#define HVS5_DISPCTRL_DISPEIRQ(ch)     (1U << (1U + (ch)))
#define HVS5_DISPCTRL_SCLEIRQ          (1U << 0)
#define HVS5_DISPCTRL_DSPEISLUR(ch)    (1U << (9U + ((ch) * 4U)))
#define HVS5_DISPCTRL_DSPEIEOLN(ch)    (1U << (8U + ((ch) * 4U)))
#define HVS5_DISPCTRL_DSPEIEOF(ch)     (1U << (7U + ((ch) * 4U)))

#define HVS5_DISPSTAT                  0x0004U
#define HVS5_DISPID                    0x0008U
#define HVS5_DISPECTRL                 0x000CU
#define HVS5_DISPECTRL_DSP2_MUX_SHIFT  31U
#define HVS5_DISPECTRL_DSP2_MUX_MASK   (1U << 31)
#define HVS5_DISPDITHER                0x0014U
#define HVS5_DISPDITHER_DSP5_MUX_SHIFT 30U
#define HVS5_DISPDITHER_DSP5_MUX_MASK  (3U << 30)
#define HVS5_DISPEOLN                  0x0018U
#define HVS5_DISPEOLN_DSP4_MUX_SHIFT   30U
#define HVS5_DISPEOLN_DSP4_MUX_MASK    (3U << 30)

#define HVS5_DISPLIST(ch)              (0x0020U + ((ch) * 4U))
#define HVS5_DISPLACT(ch)              (0x0030U + ((ch) * 4U))

#define HVS5_DISPCTRLX(ch)             (0x0040U + ((ch) * 0x10U))
#define HVS5_DISPCTRLX_ENABLE          (1U << 31)
#define HVS5_DISPCTRLX_RESET           (1U << 30)
#define HVS5_DISPCTRLX_WIDTH_SHIFT     16U
#define HVS5_DISPCTRLX_ONESHOT         (1U << 15)
#define HVS5_DISPCTRLX_HEIGHT_SHIFT    0U

#define HVS5_DISPBKGNDX(ch)            (0x0044U + ((ch) * 0x10U))
#define HVS5_DISPBKGND_BCK2BCK         (1U << 31)
#define HVS5_DISPBKGND_INTERLACE       (1U << 30)
#define HVS5_DISPBKGND_GAMMA           (1U << 29)
#define HVS5_DISPBKGND_FILL            (1U << 24)

#define HVS5_DISPSTATX(ch)             (0x0048U + ((ch) * 0x10U))
#define HVS5_DISPSTATX_MODE_SHIFT      30U
#define HVS5_DISPSTATX_MODE_MASK       (3U << 30)
#define HVS5_DISPSTATX_MODE_DISABLED   0U
#define HVS5_DISPSTATX_FULL            (1U << 29)
#define HVS5_DISPSTATX_EMPTY           (1U << 28)
#define HVS5_DISPSTATX_LINE_MASK       0xFFFU

#define HVS5_DISPBASEX(ch)             (0x004CU + ((ch) * 0x10U))

// Frame counters of the three channels. Each counts frames modulo 64.
#define HVS5_DISPSTAT1                 0x0058U
#define HVS5_DISPSTAT1_FRCNT0_SHIFT    20U
#define HVS5_DISPSTAT1_FRCNT1_SHIFT    14U
#define HVS5_DISPSTAT2                 0x0068U
#define HVS5_DISPSTAT2_FRCNT2_SHIFT    14U
#define HVS5_FRCNT_MASK                0x3FU
#define HVS5_LIST_WORDS                0x1000U
#define HVS5_CHANNELS                  3U

// Composite Output Buffer (COB) layout for HVS5: 44416 pixels total.
#define HVS5_COB_SIZE                  44416U
#define HVS5_COB_LINE_WIDTH            4096U
#define HVS5_COB_NUM_LINES             3U

// Display list plane word constants for HVS5.
#define HVS5_CTL0_VALID                (1U << 30)
#define HVS5_CTL0_SIZE_SHIFT           24U
#define HVS5_CTL0_UNITY                (1U << 15)
#define HVS5_CTL0_ORDER_SHIFT          13U
#define HVS5_CTL0_ORDER_ARGB           2U
#define HVS5_CTL0_ALPHA_EXPAND         (1U << 12)
#define HVS5_CTL0_RGB_EXPAND           (1U << 11)
#define HVS5_CTL0_FORMAT_RGBA8888      7U

#define HVS5_CTL2_ALPHA_MODE_SHIFT     30U
#define HVS5_CTL2_ALPHA_MODE_PIPELINE  0U
#define HVS5_CTL2_ALPHA_MODE_FIXED     1U
#define HVS5_CTL2_ALPHA_PREMULT        (1U << 29)
#define HVS5_CTL2_ALPHA_SHIFT          4U
#define HVS5_CTL2_ALPHA_OPAQUE         0xFFFU

#define HVS5_DLIST_CONTEXT             0xC0C0C0C0U
#define HVS5_OUTPUT_PV2                4U

// ---------------------------------------------------------------------------
// Pixel Valve 2 (BCM2711, node pixelvalve@7e20a000)
// ---------------------------------------------------------------------------
#define PV2_CONTROL                    0x00U
#define PV2_CONTROL_FIFO_HIGH_SHIFT    25U
#define PV2_CONTROL_FORMAT_SHIFT       21U
#define PV2_CONTROL_FORMAT_24          0U
#define PV2_CONTROL_FIFO_LEVEL_SHIFT   15U
#define PV2_CONTROL_CLR_AT_START       (1U << 14)
#define PV2_CONTROL_TRIGGER_UNDERFLOW  (1U << 13)
#define PV2_CONTROL_WAIT_HSTART        (1U << 12)
#define PV2_CONTROL_PIXEL_REP_SHIFT    4U
#define PV2_CONTROL_CLK_SELECT_SHIFT   2U
#define PV2_CONTROL_FIFO_CLR           (1U << 1)
#define PV2_CONTROL_EN                 (1U << 0)

#define PV2_VCONTROL                   0x04U
#define PV2_VCONTROL_CONTINUOUS        (1U << 1)
#define PV2_VCONTROL_VIDEN             (1U << 0)

#define PV2_HORZA                      0x0CU
#define PV2_HORZB                      0x10U
#define PV2_VERTA                      0x14U
#define PV2_VERTB                      0x18U
#define PV2_VSYNCD_EVEN                0x08U
#define PV2_INTEN                      0x24U
#define PV2_INTSTAT                    0x28U
#define PV2_INT_VFP_START              (1U << 7)
#define PV2_STAT                       0x2CU
#define PV2_MUX_CFG                    0x34U
#define PV2_MUX_CFG_RGB_NO_SWAP        (8U << 2)

#define PV2_FIFO_DEPTH                 256U
#define PV2_FIFO_LATENCY_PIX           6U
#define PV2_PIXELS_PER_CLOCK           2U

// ---------------------------------------------------------------------------
// HDMI0 (BCM2711, vc5_hdmi_hdmi0_fields)
// ---------------------------------------------------------------------------
#define HDMI5_HD_DVP_CTL               0x000U
#define HDMI5_HD_VID_CTL               0x044U
#define HDMI5_HD_VID_CTL_ENABLE        (1U << 31)
#define HDMI5_HD_VID_CTL_UNDERFLOW_EN  (1U << 30)
#define HDMI5_HD_VID_CTL_FRAME_RST     (1U << 29)
#define HDMI5_HD_VID_CTL_VSYNC_LOW     (1U << 28)
#define HDMI5_HD_VID_CTL_HSYNC_LOW     (1U << 27)
#define HDMI5_HD_VID_CTL_CLRRGB        (1U << 23)
#define HDMI5_HD_VID_CTL_BLANKPIX      (1U << 18)
#define HDMI5_HD_VID_CTL_BLANK_INSERT  (1U << 16)

#define HDMI5_FIFO_CTL                 0x074U
#define HDMI5_FIFO_CTL_RECENTER_DONE   (1U << 14)
#define HDMI5_FIFO_CTL_RECENTER        (1U << 6)
#define HDMI5_FIFO_CTL_MASTER_SLAVE_N  (1U << 0)
#define HDMI5_FIFO_VALID_WRITE_MASK    0xEFFFU

#define HDMI5_RAM_PACKET_CONFIG        0x0BCU
#define HDMI5_RAM_PACKET_ENABLE        (1U << 16)
#define HDMI5_RAM_PACKET_STATUS        0x0C4U

#define HDMI5_HOTPLUG                  0x1A8U
#define HDMI5_HOTPLUG_CONNECTED        (1U << 0)

#define HDMI5_SCHEDULER_CONTROL        0x0E0U
#define HDMI5_SCHED_MANUAL_FORMAT      (1U << 15)
#define HDMI5_SCHED_IGNORE_VSYNC_PRED  (1U << 5)
#define HDMI5_SCHED_HDMI_ACTIVE        (1U << 1)
#define HDMI5_SCHED_MODE_HDMI          (1U << 0)

#define HDMI5_HORZA                    0x0E4U
#define HDMI5_HORZA_HFP_SHIFT          16U
#define HDMI5_HORZA_VPOS               (1U << 15)
#define HDMI5_HORZA_HPOS               (1U << 14)
#define HDMI5_HORZA_HAP_SHIFT          0U

#define HDMI5_HORZB                    0x0E8U
#define HDMI5_HORZB_HBP_SHIFT          16U
#define HDMI5_HORZB_HSP_SHIFT          0U

#define HDMI5_VERTA0                   0x0ECU
#define HDMI5_VERTB0                   0x0F0U
#define HDMI5_VERTA1                   0x0F4U
#define HDMI5_VERTB1                   0x0F8U
#define HDMI5_VERTA_VSP_SHIFT          24U
#define HDMI5_VERTA_VFP_SHIFT          16U
#define HDMI5_VERTA_VAL_SHIFT          0U
#define HDMI5_VERTB_VSPO_SHIFT         16U
#define HDMI5_VERTB_VBP_SHIFT          0U

#define HDMI5_MISC_CONTROL             0x100U
#define HDMI5_MISC_PIXEL_REP_MASK      0xFU

#define HDMI5_DEEP_COLOR_CONFIG_1      0x170U
#define HDMI5_DEEP_COLOR_PHASE_SHIFT   8U
#define HDMI5_DEEP_COLOR_PHASE_MASK    (0x7U << 8)
#define HDMI5_DEEP_COLOR_DEPTH_MASK    0xFU

#define HDMI5_GCP_CONFIG               0x178U
#define HDMI5_GCP_CONFIG_ENABLE        (1U << 31)
#define HDMI5_GCP_WORD_1               0x17CU
#define HDMI5_GCP_BYTE1_MASK           (0xFFU << 8)
#define HDMI5_GCP_BYTE0_MASK           0xFFU
#define HDMI5_GCP_BYTE0_CLEAR_AVMUTE   (1U << 4)

#define HDMI5_DVP_CLOCK_STOP           0x0BCU
#define HDMI5_DVP_CLOCK_STOP_PIXEL     (1U << 1)
#define HDMI5_DVP_VEC_IF_CFG           0x0ECU
#define HDMI5_DVP_VEC_IF_XBAR          0x0F0U
#define HDMI5_VEC_XBAR_RGB             0x354021U

#define HDMI5_CSC_CTL                  0x000U
#define HDMI5_CSC_12_11                0x004U
#define HDMI5_CSC_14_13                0x008U
#define HDMI5_CSC_22_21                0x00CU
#define HDMI5_CSC_24_23                0x010U
#define HDMI5_CSC_32_31                0x014U
#define HDMI5_CSC_34_33                0x018U
#define HDMI5_CSC_CHANNEL_CTL          0x02CU
#define HDMI5_CSC_CTL_ENABLE           (1U << 2)
#define HDMI5_CSC_CTL_MODE_CUSTOM      3U

#define HDMI5_RM_CONTROL               0x000U
#define HDMI5_RM_OFFSET                0x018U
#define HDMI5_RM_FORMAT                0x01CU
#define HDMI5_RM_CTRL_FREEZE_COUNTERS  (1U << 19)
#define HDMI5_RM_CTRL_LOAD_INTEGRATOR  (1U << 17)
#define HDMI5_RM_CTRL_FREE_RUN         (1U << 4)
#define HDMI5_RM_OFFSET_ONLY           (1U << 31)
#define HDMI5_RM_FORMAT_SHIFT_SHIFT    24U

// VC5 PHY registers (BCM2711)
#define HDMI5_PHY_RESET_CTL            0x000U
#define HDMI5_PHY_POWERDOWN_CTL        0x004U
#define HDMI5_PHY_CTL_0                0x008U
#define HDMI5_PHY_CTL_1                0x00CU
#define HDMI5_PHY_CTL_2                0x010U
#define HDMI5_PHY_CTL_3                0x014U
#define HDMI5_PHY_PLL_CTL_0            0x01CU
#define HDMI5_PHY_PLL_CTL_1            0x020U
#define HDMI5_PHY_CLK_DIV              0x028U
#define HDMI5_PHY_PLL_CFG              0x034U
#define HDMI5_PHY_TMDS_CLK_WORD_SEL    0x044U
#define HDMI5_PHY_CHANNEL_SWAP         0x04CU
#define HDMI5_PHY_PLL_CAL_CFG_1        0x050U
#define HDMI5_PHY_PLL_CAL_CFG_2        0x054U
#define HDMI5_PHY_PLL_CAL_CFG_4        0x05CU

#define HDMI5_PHY_RST_PLL_RESETB       (1U << 5)
#define HDMI5_PHY_RST_PLLDIV_RESETB    (1U << 4)
#define HDMI5_PHY_RST_TX_CK            (1U << 3)
#define HDMI5_PHY_RST_TX_2             (1U << 2)
#define HDMI5_PHY_RST_TX_1             (1U << 1)
#define HDMI5_PHY_RST_TX_0             (1U << 0)
#define HDMI5_PHY_PWRDN_RNDGEN         (1U << 4)
#define HDMI5_PHY_PWRDN_RESET_VAL      (1U << 10)

#define HDMI5_PHY_PLL0_MASH11          (1U << 13)
#define HDMI5_PHY_PLL0_VCO_SEL_SHIFT   9U
#define HDMI5_PHY_PLL0_VCO_CONT_EN     (1U << 6)
#define HDMI5_PHY_PLL0_ENA_VCO_CLK     (1U << 5)

#define HDMI5_PHY_PLL1_CPP_SHIFT       16U
#define HDMI5_PHY_PLL1_DBL_DELAY_SHIFT 14U
#define HDMI5_PHY_PLL1_DBL_EN          (1U << 13)
#define HDMI5_PHY_PLL1_POST_RST_SHIFT  11U

#define HDMI5_PHY_CAL1_MIN_MASK        0x0FFFFFFFU
#define HDMI5_PHY_CAL2_MAX_MASK        0x0FFFFFFFU

#define HDMI5_OSC_FREQ_HZ              54000000ULL

#endif //!__BCM2711_DISPLAY_REGISTERS_H__
