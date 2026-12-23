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
 * Register offsets and bitfields for BCM2712 (Raspberry Pi 5 / CM5):
 * - Hardware Video Scaler (HVS generation 6, steppings C0 and D0)
 * - Pixel Valve 0 (HDMI0)
 * - HDMI0 encoder, HD, DVP, CSC, RM and VC6 PHY blocks
 *
 * The offsets of the state dump registers (the frame count and line fields
 * of the channel status, PV0_STAT and HDMI6_RM_CONTROL) and HDMI6_HOTPLUG come
 * from Linux rpi-6.12.y drivers/gpu/drm/vc4/vc4_regs.h and vc4_hdmi_regs.h
 * (vc6_hdmi_hdmi0_fields).
 */

#ifndef __BCM2712_DISPLAY_REGISTERS_H__
#define __BCM2712_DISPLAY_REGISTERS_H__

#include <stdint.h>

// ---------------------------------------------------------------------------
// HVS generation 6 (BCM2712, node hvs@107c580000)
// ---------------------------------------------------------------------------
#define HVS6_VERSION                   0x0000U
#define HVS6_VERSION_MASK              0xFFU
#define HVS6_VERSION_C0                0x53U
#define HVS6_VERSION_D0                0x54U

#define HVS6_CXM_SIZE                  0x0004U
#define HVS6_CONTROL                   0x0020U
#define HVS6_CONTROL_HVS_EN            (1U << 31)
#define HVS6_CONTROL_PF_LINES_SHIFT    18U
#define HVS6_CONTROL_MAX_REQS_SHIFT    4U

// Stepping-dependent register offsets.
#define HVS6C_PRI_MAP0                 0x00B8U
#define HVS6C_PRI_MAP1                 0x00BCU
#define HVS6D_PRI_MAP0                 0x0038U
#define HVS6D_PRI_MAP1                 0x003CU

#define HVS6C_DISP0_CTRL0              0x0030U
#define HVS6C_DISP0_CTRL1              0x0034U
#define HVS6C_DISP0_LPTRS              0x003CU
#define HVS6C_DISP0_COB                0x0040U
#define HVS6C_DISP0_STATUS             0x0044U
#define HVS6C_DISP0_DL                 0x0048U
#define HVS6C_STRIDE                   0x0020U

#define HVS6D_DISP0_CTRL0              0x0100U
#define HVS6D_DISP0_CTRL1              0x0104U
#define HVS6D_DISP0_LPTRS              0x0110U
#define HVS6D_DISP0_COB                0x0114U
#define HVS6D_DISP0_STATUS             0x0118U
#define HVS6D_DISP0_DL                 0x011CU
#define HVS6D_STRIDE                   0x0040U

#define HVS6_DISP_CTRL0_ENB            (1U << 31)
#define HVS6_DISP_CTRL0_RESET          (1U << 30)
#define HVS6_DISP_CTRL0_FWIDTH_SHIFT   16U
#define HVS6_DISP_CTRL0_LINES_SHIFT    0U
#define HVS6_DISP_CTRL1_BGENB          (1U << 8)
#define HVS6_DISP_CTRL1_INTLACE        (1U << 0)
#define HVS6_DISP_LPTRS_HEAD_MASK      0xFFFU
#define HVS6_DISP_DL_LACT_MASK         0xFFFU
#define HVS6_DISP_STATUS_MODE_SHIFT    13U
#define HVS6_DISP_STATUS_MODE_MASK     (3U << 13)
#define HVS6_DISP_STATUS_MODE_DISABLED 0U
#define HVS6_DISP_STATUS_FRCNT_SHIFT   16U
#define HVS6_DISP_STATUS_FRCNT_MASK    (0x3FU << 16)
#define HVS6_DISP_STATUS_YLINE_MASK    0x1FFFU

#define HVS6_COB_LINE_WIDTH            3840U
#define HVS6_COB_NUM_LINES             4U

// C0 CSC register base.
#define HVS6C_CSC_CTRL(i)              (0xA000U + ((i) * 0x3000U))
#define HVS6C_CSC_COEFF_BASE(i)        (0xA008U + ((i) * 0x3000U))
#define HVS6C_CSC_ENABLE               (1U << 15)

// D0 CSC register base.
#define HVS6D_CSC_RED0(i)              (0x0200U + ((i) * 0x40U))
#define HVS6D_CSC_RED1(i)              (0x0204U + ((i) * 0x40U))
#define HVS6D_CSC_RED_CLAMP(i)         (0x0208U + ((i) * 0x40U))
#define HVS6D_CSC_CFG(i)               (0x020CU + ((i) * 0x40U))
#define HVS6D_CSC_GREEN0(i)            (0x0210U + ((i) * 0x40U))
#define HVS6D_CSC_GREEN1(i)            (0x0214U + ((i) * 0x40U))
#define HVS6D_CSC_GREEN_CLAMP(i)       (0x0218U + ((i) * 0x40U))
#define HVS6D_CSC_BLUE0(i)             (0x0220U + ((i) * 0x40U))
#define HVS6D_CSC_BLUE1(i)             (0x0224U + ((i) * 0x40U))
#define HVS6D_CSC_BLUE_CLAMP(i)        (0x0228U + ((i) * 0x40U))

// Display list plane word constants for HVS6.
#define HVS6_CTL0_VALID                (1U << 30)
#define HVS6_CTL0_NEXT_SHIFT           24U
#define HVS6_CTL0_ADDR_LINEAR          (0U << 20)
#define HVS6_CTL0_ALPHA_MASK_SHIFT     18U
#define HVS6D_CTL0_ALPHA_MASK_FIXED    (3U << 18)
#define HVS6_CTL0_UNITY                (1U << 15)
#define HVS6_CTL0_ORDER_SHIFT          13U
#define HVS6_CTL0_ORDER_ARGB           2U
#define HVS6_CTL0_FORMAT_RGBA8888      7U

#define HVS6_CTL2_ALPHA_MODE_FIXED     (1U << 30)
#define HVS6_CTL2_ALPHA_PREMULT        (1U << 29)
#define HVS6_CTL2_ALPHA_SHIFT          4U
#define HVS6_CTL2_ALPHA_OPAQUE         0xFFFU

#define HVS6_DLIST_CONTEXT             0xC0C0C0C0U
#define HVS6_PTR2_PITCH_MASK           0x1FFFFU

// ---------------------------------------------------------------------------
// Pixel Valve 0 (BCM2712, node pixelvalve@7c410000)
// ---------------------------------------------------------------------------
#define PV0_CONTROL                    0x00U
#define PV0_CONTROL_FIFO_HIGH_SHIFT    25U
#define PV0_CONTROL_FORMAT_SHIFT       21U
#define PV0_CONTROL_FORMAT_24          0U
#define PV0_CONTROL_FIFO_LEVEL_SHIFT   15U
#define PV0_CONTROL_CLR_AT_START       (1U << 14)
#define PV0_CONTROL_TRIGGER_UNDERFLOW  (1U << 13)
#define PV0_CONTROL_WAIT_HSTART        (1U << 12)
#define PV0_CONTROL_PIXEL_REP_SHIFT    4U
#define PV0_CONTROL_CLK_SELECT_SHIFT   2U
#define PV0_CONTROL_FIFO_CLR           (1U << 1)
#define PV0_CONTROL_EN                 (1U << 0)

#define PV0_VCONTROL                   0x04U
#define PV0_VCONTROL_ODD_TIMING        (1U << 29)
#define PV0_VCONTROL_CONTINUOUS        (1U << 1)
#define PV0_VCONTROL_VIDEN             (1U << 0)

#define PV0_VSYNCD_EVEN                0x08U
#define PV0_HORZA                      0x0CU
#define PV0_HORZB                      0x10U
#define PV0_VERTA                      0x14U
#define PV0_VERTB                      0x18U
#define PV0_INTEN                      0x24U
#define PV0_INTSTAT                    0x28U
#define PV0_INT_VFP_START              (1U << 7)
#define PV0_STAT                       0x2CU
#define PV0_MUX_CFG                    0x34U
#define PV0_MUX_CFG_RGB_NO_SWAP        (8U << 2)
#define PV0_PIPE_INIT_CTRL             0x94U
#define PV0_PIPE_INIT_WIDTH_SHIFT      8U
#define PV0_PIPE_INIT_IDLE_SHIFT       4U
#define PV0_PIPE_INIT_EN               (1U << 0)

#define PV0_FIFO_DEPTH                 64U
#define PV0_FIFO_LATENCY_PIX           6U
#define PV0_PIXELS_PER_CLOCK           1U

// ---------------------------------------------------------------------------
// HDMI0 (BCM2712, vc6_hdmi_hdmi0_fields)
// ---------------------------------------------------------------------------
#define HDMI6_HD_DVP_CTL               0x000U
#define HDMI6_HD_VID_CTL               0x044U
#define HDMI6_HD_VID_CTL_ENABLE        (1U << 31)
#define HDMI6_HD_VID_CTL_UNDERFLOW_EN  (1U << 30)
#define HDMI6_HD_VID_CTL_FRAME_RST     (1U << 29)
#define HDMI6_HD_VID_CTL_VSYNC_LOW     (1U << 28)
#define HDMI6_HD_VID_CTL_HSYNC_LOW     (1U << 27)
#define HDMI6_HD_VID_CTL_CLRRGB        (1U << 23)
#define HDMI6_HD_VID_CTL_BLANKPIX      (1U << 18)
#define HDMI6_HD_VID_CTL_BLANK_INSERT  (1U << 16)

#define HDMI6_FIFO_CTL                 0x07CU
#define HDMI6_FIFO_CTL_RECENTER_DONE   (1U << 14)
#define HDMI6_FIFO_CTL_RECENTER        (1U << 6)
#define HDMI6_FIFO_CTL_MASTER_SLAVE_N  (1U << 0)
#define HDMI6_FIFO_VALID_WRITE_MASK    0xEFFFU

#define HDMI6_RAM_PACKET_CONFIG        0x0C4U
#define HDMI6_RAM_PACKET_ENABLE        (1U << 16)
#define HDMI6_RAM_PACKET_STATUS        0x0CCU

#define HDMI6_HOTPLUG                  0x1C8U
#define HDMI6_HOTPLUG_CONNECTED        (1U << 0)

#define HDMI6_SCHEDULER_CONTROL        0x0E8U
#define HDMI6_SCHED_MANUAL_FORMAT      (1U << 15)
#define HDMI6_SCHED_IGNORE_VSYNC_PRED  (1U << 5)
#define HDMI6_SCHED_HDMI_ACTIVE        (1U << 1)
#define HDMI6_SCHED_MODE_HDMI          (1U << 0)

#define HDMI6_HORZA                    0x0ECU
#define HDMI6_HORZA_HFP_SHIFT          16U
#define HDMI6_HORZA_VPOS               (1U << 15)
#define HDMI6_HORZA_HPOS               (1U << 14)
#define HDMI6_HORZA_HAP_SHIFT          0U

#define HDMI6_HORZB                    0x0F0U
#define HDMI6_HORZB_HBP_SHIFT          16U
#define HDMI6_HORZB_HSP_SHIFT          0U

#define HDMI6_VERTA0                   0x0F4U
#define HDMI6_VERTB0                   0x0F8U
#define HDMI6_VERTA1                   0x100U
#define HDMI6_VERTB1                   0x104U
#define HDMI6_VERTA_VSP_SHIFT          24U
#define HDMI6_VERTA_VFP_SHIFT          16U
#define HDMI6_VERTA_VAL_SHIFT          0U
#define HDMI6_VERTB_VSPO_SHIFT         16U
#define HDMI6_VERTB_VBP_SHIFT          0U

#define HDMI6_MISC_CONTROL             0x114U
#define HDMI6_MISC_PIXEL_REP_MASK      0xFU

#define HDMI6_DEEP_COLOR_CONFIG_1      0x18CU
#define HDMI6_DEEP_COLOR_PHASE_SHIFT   8U
#define HDMI6_DEEP_COLOR_PHASE_MASK    (0x7U << 8)
#define HDMI6_DEEP_COLOR_DEPTH_MASK    0xFU

#define HDMI6_GCP_CONFIG               0x194U
#define HDMI6_GCP_CONFIG_ENABLE        (1U << 31)
#define HDMI6_GCP_WORD_1               0x198U
#define HDMI6_GCP_BYTE1_MASK           (0xFFU << 8)
#define HDMI6_GCP_BYTE0_MASK           0xFFU
#define HDMI6_GCP_BYTE0_CLEAR_AVMUTE   (1U << 4)

#define HDMI6_DVP_CLOCK_STOP           0x0BCU
#define HDMI6_DVP_CLOCK_STOP_PIXEL     (1U << 1)
#define HDMI6_DVP_VEC_IF_CFG           0x0F0U
#define HDMI6_DVP_VEC_IF_XBAR          0x0F4U
#define HDMI6_VEC_XBAR_RGB             0x354021U

#define HDMI6_CSC_CTL                  0x000U
#define HDMI6_CSC_12_11                0x004U
#define HDMI6_CSC_14_13                0x008U
#define HDMI6_CSC_22_21                0x00CU
#define HDMI6_CSC_24_23                0x010U
#define HDMI6_CSC_32_31                0x014U
#define HDMI6_CSC_34_33                0x018U
#define HDMI6_CSC_CHANNEL_CTL          0x02CU
#define HDMI6_CSC_CTL_ENABLE           (1U << 2)
#define HDMI6_CSC_CTL_MODE_CUSTOM      3U

#define HDMI6_RM_CONTROL               0x000U
#define HDMI6_RM_OFFSET                0x018U
#define HDMI6_RM_OFFSET_ONLY           (1U << 31)

// VC6 PHY registers (BCM2712)
#define HDMI6_PHY_RESET_CTL            0x000U
#define HDMI6_PHY_POWERUP_CTL          0x004U
#define HDMI6_PHY_CTL_0                0x008U
#define HDMI6_PHY_CTL_1                0x00CU
#define HDMI6_PHY_CTL_2                0x010U
#define HDMI6_PHY_CTL_CK               0x014U
#define HDMI6_PHY_PLL_REFCLK           0x01CU
#define HDMI6_PHY_PLL_POST_KDIV        0x028U
#define HDMI6_PHY_PLL_VCOCLK_DIV       0x02CU
#define HDMI6_PHY_PLL_CFG              0x044U
#define HDMI6_PHY_TMDS_CLK_WORD_SEL    0x054U
#define HDMI6_PHY_PLL_MISC_0           0x060U
#define HDMI6_PHY_PLL_MISC_1           0x064U
#define HDMI6_PHY_PLL_MISC_2           0x068U
#define HDMI6_PHY_PLL_MISC_3           0x06CU
#define HDMI6_PHY_PLL_MISC_4           0x070U
#define HDMI6_PHY_PLL_MISC_5           0x074U
#define HDMI6_PHY_PLL_MISC_6           0x078U
#define HDMI6_PHY_PLL_MISC_7           0x07CU
#define HDMI6_PHY_PLL_MISC_8           0x080U
#define HDMI6_PHY_PLL_RESET_CTL        0x190U
#define HDMI6_PHY_PLL_POWERUP_CTL      0x194U

// Fields of the control word of one output lane (CTL_0 to CTL_2 and CTL_CK).
#define HDMI6_PHY_LANE_EXT_CURRENT_CTL_SHIFT            28U
#define HDMI6_PHY_LANE_FFE_ENABLE_SHIFT                 27U
#define HDMI6_PHY_LANE_SLEW_RATE_CTL_SHIFT              26U
#define HDMI6_PHY_LANE_FFE_POST_TAP_EN_SHIFT            25U
#define HDMI6_PHY_LANE_LDMOS_BIAS_CTL_SHIFT             23U
#define HDMI6_PHY_LANE_COM_MODE_LDMOS_EN_SHIFT          22U
#define HDMI6_PHY_LANE_EDGE_SEL_SHIFT                   21U
#define HDMI6_PHY_LANE_EXT_CURRENT_SRC_HS_EN_SHIFT      20U
#define HDMI6_PHY_LANE_TERM_CTL_SHIFT                   18U
#define HDMI6_PHY_LANE_EXT_CURRENT_SRC_EN_SHIFT         17U
#define HDMI6_PHY_LANE_INT_CURRENT_SRC_EN_SHIFT         16U
#define HDMI6_PHY_LANE_INT_CURRENT_CTL_SHIFT            12U
#define HDMI6_PHY_LANE_INT_CURRENT_SRC_HS_EN_SHIFT      11U
#define HDMI6_PHY_LANE_MAIN_TAP_CURRENT_SELECT_SHIFT    8U
#define HDMI6_PHY_LANE_POST_TAP_CURRENT_SELECT_SHIFT    5U
#define HDMI6_PHY_LANE_SLEW_CTL_SLOW_LOADING_SHIFT      3U
#define HDMI6_PHY_LANE_SLEW_CTL_SLOW_DRIVING_SHIFT      1U
#define HDMI6_PHY_LANE_FFE_PRE_TAP_EN_SHIFT             0U

#define HDMI6_PHY_POWERUP_BG           (1U << 8)
#define HDMI6_PHY_POWERUP_LDO          (1U << 7)
#define HDMI6_PHY_POWERUP_BIAS         (1U << 6)
#define HDMI6_PHY_POWERUP_TX_CK        (1U << 3)
#define HDMI6_PHY_POWERUP_TX_2         (1U << 2)
#define HDMI6_PHY_POWERUP_TX_1         (1U << 1)
#define HDMI6_PHY_POWERUP_TX_0         (1U << 0)

#define HDMI6_PHY_REFCLK_CMOS          (1U << 13)
#define HDMI6_PHY_POST_KDIV_BYPASS     (1U << 4)
#define HDMI6_PHY_POST_KDIV_CLK0_SHIFT 2U
#define HDMI6_PHY_VCODIV_EN            (1U << 10)
#define HDMI6_PHY_PLL_RESETB           (1U << 0)
#define HDMI6_PHY_PLL_PWRUP            (1U << 0)

#define HDMI6_VCO_MIN_HZ               8000000000ULL
#define HDMI6_VCO_MAX_HZ               12000000000ULL
#define HDMI6_OSC_FREQ_HZ              54000000ULL

#endif //!__BCM2712_DISPLAY_REGISTERS_H__
