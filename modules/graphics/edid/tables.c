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
 * The tables of the EDID parser and the functions that search them.
 * - Television modes: the progressive video codes of CTA-861 whose pixel clock
 *   is at most 297 MHz.
 * - HDMI video codes: the four modes of HDMI 1.4, which are also in the table of
 *   television modes.
 * - Monitor modes: the progressive modes of the VESA DMT list whose pixel clock
 *   is at most 297 MHz, and four older modes that only the established timings
 *   name.
 * - Established timings: which monitor mode each bit stands for.
 */

#include "private.h"
#include <stddef.h>

// Columns: code, pixel repeat, shape, and the timing: pixel clock in kHz, then
// active, front porch, sync and back porch, first horizontal and then vertical,
// and whether the horizontal and the vertical sync pulse are positive.
const struct EdidVideoCode g_edidVideoCodes[] = {
    { 1U, 1U, EdidShape4To3, { 25175U, 640U, 16U, 96U, 48U, 480U, 10U, 2U, 33U, false, false } },
    { 2U, 1U, EdidShape4To3, { 27000U, 720U, 16U, 62U, 60U, 480U, 9U, 6U, 30U, false, false } },
    { 3U, 1U, EdidShape16To9, { 27000U, 720U, 16U, 62U, 60U, 480U, 9U, 6U, 30U, false, false } },
    { 4U, 1U, EdidShape16To9, { 74250U, 1280U, 110U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 8U, 2U, EdidShape4To3, { 13500U, 720U, 19U, 62U, 57U, 240U, 4U, 3U, 15U, false, false } },
    { 9U, 2U, EdidShape16To9, { 13500U, 720U, 19U, 62U, 57U, 240U, 4U, 3U, 15U, false, false } },
    { 12U, 1U, EdidShape4To3, { 54000U, 2880U, 76U, 248U, 228U, 240U, 4U, 3U, 15U, false, false } },
    { 13U, 1U, EdidShape16To9, { 54000U, 2880U, 76U, 248U, 228U, 240U, 4U, 3U, 15U, false, false } },
    { 14U, 1U, EdidShape4To3, { 54000U, 1440U, 32U, 124U, 120U, 480U, 9U, 6U, 30U, false, false } },
    { 15U, 1U, EdidShape16To9, { 54000U, 1440U, 32U, 124U, 120U, 480U, 9U, 6U, 30U, false, false } },
    { 16U, 1U, EdidShape16To9, { 148500U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 17U, 1U, EdidShape4To3, { 27000U, 720U, 12U, 64U, 68U, 576U, 5U, 5U, 39U, false, false } },
    { 18U, 1U, EdidShape16To9, { 27000U, 720U, 12U, 64U, 68U, 576U, 5U, 5U, 39U, false, false } },
    { 19U, 1U, EdidShape16To9, { 74250U, 1280U, 440U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 23U, 2U, EdidShape4To3, { 13500U, 720U, 12U, 63U, 69U, 288U, 2U, 3U, 19U, false, false } },
    { 24U, 2U, EdidShape16To9, { 13500U, 720U, 12U, 63U, 69U, 288U, 2U, 3U, 19U, false, false } },
    { 27U, 1U, EdidShape4To3, { 54000U, 2880U, 48U, 252U, 276U, 288U, 2U, 3U, 19U, false, false } },
    { 28U, 1U, EdidShape16To9, { 54000U, 2880U, 48U, 252U, 276U, 288U, 2U, 3U, 19U, false, false } },
    { 29U, 1U, EdidShape4To3, { 54000U, 1440U, 24U, 128U, 136U, 576U, 5U, 5U, 39U, false, false } },
    { 30U, 1U, EdidShape16To9, { 54000U, 1440U, 24U, 128U, 136U, 576U, 5U, 5U, 39U, false, false } },
    { 31U, 1U, EdidShape16To9, { 148500U, 1920U, 528U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 32U, 1U, EdidShape16To9, { 74250U, 1920U, 638U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 33U, 1U, EdidShape16To9, { 74250U, 1920U, 528U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 34U, 1U, EdidShape16To9, { 74250U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 35U, 1U, EdidShape4To3, { 108000U, 2880U, 64U, 248U, 240U, 480U, 9U, 6U, 30U, false, false } },
    { 36U, 1U, EdidShape16To9, { 108000U, 2880U, 64U, 248U, 240U, 480U, 9U, 6U, 30U, false, false } },
    { 37U, 1U, EdidShape4To3, { 108000U, 2880U, 48U, 256U, 272U, 576U, 5U, 5U, 39U, false, false } },
    { 38U, 1U, EdidShape16To9, { 108000U, 2880U, 48U, 256U, 272U, 576U, 5U, 5U, 39U, false, false } },
    { 41U, 1U, EdidShape16To9, { 148500U, 1280U, 440U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 42U, 1U, EdidShape4To3, { 54000U, 720U, 12U, 64U, 68U, 576U, 5U, 5U, 39U, false, false } },
    { 43U, 1U, EdidShape16To9, { 54000U, 720U, 12U, 64U, 68U, 576U, 5U, 5U, 39U, false, false } },
    { 47U, 1U, EdidShape16To9, { 148500U, 1280U, 110U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 48U, 1U, EdidShape4To3, { 54000U, 720U, 16U, 62U, 60U, 480U, 9U, 6U, 30U, false, false } },
    { 49U, 1U, EdidShape16To9, { 54000U, 720U, 16U, 62U, 60U, 480U, 9U, 6U, 30U, false, false } },
    { 52U, 1U, EdidShape4To3, { 108000U, 720U, 12U, 64U, 68U, 576U, 5U, 5U, 39U, false, false } },
    { 53U, 1U, EdidShape16To9, { 108000U, 720U, 12U, 64U, 68U, 576U, 5U, 5U, 39U, false, false } },
    { 56U, 1U, EdidShape4To3, { 108000U, 720U, 16U, 62U, 60U, 480U, 9U, 6U, 30U, false, false } },
    { 57U, 1U, EdidShape16To9, { 108000U, 720U, 16U, 62U, 60U, 480U, 9U, 6U, 30U, false, false } },
    { 60U, 1U, EdidShape16To9, { 59400U, 1280U, 1760U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 61U, 1U, EdidShape16To9, { 74250U, 1280U, 2420U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 62U, 1U, EdidShape16To9, { 74250U, 1280U, 1760U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 63U, 1U, EdidShape16To9, { 297000U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 64U, 1U, EdidShape16To9, { 297000U, 1920U, 528U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 65U, 1U, EdidShape64To27, { 59400U, 1280U, 1760U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 66U, 1U, EdidShape64To27, { 74250U, 1280U, 2420U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 67U, 1U, EdidShape64To27, { 74250U, 1280U, 1760U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 68U, 1U, EdidShape64To27, { 74250U, 1280U, 440U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 69U, 1U, EdidShape64To27, { 74250U, 1280U, 110U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 70U, 1U, EdidShape64To27, { 148500U, 1280U, 440U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 71U, 1U, EdidShape64To27, { 148500U, 1280U, 110U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 72U, 1U, EdidShape64To27, { 74250U, 1920U, 638U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 73U, 1U, EdidShape64To27, { 74250U, 1920U, 528U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 74U, 1U, EdidShape64To27, { 74250U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 75U, 1U, EdidShape64To27, { 148500U, 1920U, 528U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 76U, 1U, EdidShape64To27, { 148500U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 77U, 1U, EdidShape64To27, { 297000U, 1920U, 528U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 78U, 1U, EdidShape64To27, { 297000U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 79U, 1U, EdidShape64To27, { 59400U, 1680U, 1360U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 80U, 1U, EdidShape64To27, { 59400U, 1680U, 1228U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 81U, 1U, EdidShape64To27, { 59400U, 1680U, 700U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 82U, 1U, EdidShape64To27, { 82500U, 1680U, 260U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 83U, 1U, EdidShape64To27, { 99000U, 1680U, 260U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 84U, 1U, EdidShape64To27, { 165000U, 1680U, 60U, 40U, 220U, 720U, 5U, 5U, 95U, true, true } },
    { 85U, 1U, EdidShape64To27, { 198000U, 1680U, 60U, 40U, 220U, 720U, 5U, 5U, 95U, true, true } },
    { 86U, 1U, EdidShape64To27, { 99000U, 2560U, 998U, 44U, 148U, 1080U, 4U, 5U, 11U, true, true } },
    { 87U, 1U, EdidShape64To27, { 90000U, 2560U, 448U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 88U, 1U, EdidShape64To27, { 118800U, 2560U, 768U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 89U, 1U, EdidShape64To27, { 185625U, 2560U, 548U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 90U, 1U, EdidShape64To27, { 198000U, 2560U, 248U, 44U, 148U, 1080U, 4U, 5U, 11U, true, true } },
    { 93U, 1U, EdidShape16To9, { 297000U, 3840U, 1276U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 94U, 1U, EdidShape16To9, { 297000U, 3840U, 1056U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 95U, 1U, EdidShape16To9, { 297000U, 3840U, 176U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 98U, 1U, EdidShape256To135, { 297000U, 4096U, 1020U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 99U, 1U, EdidShape256To135, { 297000U, 4096U, 968U, 88U, 128U, 2160U, 8U, 10U, 72U, true, true } },
    { 100U, 1U, EdidShape256To135, { 297000U, 4096U, 88U, 88U, 128U, 2160U, 8U, 10U, 72U, true, true } },
    { 103U, 1U, EdidShape64To27, { 297000U, 3840U, 1276U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 104U, 1U, EdidShape64To27, { 297000U, 3840U, 1056U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 105U, 1U, EdidShape64To27, { 297000U, 3840U, 176U, 88U, 296U, 2160U, 8U, 10U, 72U, true, true } },
    { 108U, 1U, EdidShape16To9, { 90000U, 1280U, 960U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 109U, 1U, EdidShape64To27, { 90000U, 1280U, 960U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 110U, 1U, EdidShape64To27, { 99000U, 1680U, 810U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 111U, 1U, EdidShape16To9, { 148500U, 1920U, 638U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 112U, 1U, EdidShape64To27, { 148500U, 1920U, 638U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 113U, 1U, EdidShape64To27, { 198000U, 2560U, 998U, 44U, 148U, 1080U, 4U, 5U, 11U, true, true } },
};
const uint32_t g_edidVideoCodeCount = sizeof(g_edidVideoCodes) / sizeof(g_edidVideoCodes[0]);

const uint8_t g_edidHdmiVideoCodes[EDID_HDMI_VIDEO_CODE_COUNT] = {
    95U, // 1: 3840x2160 at 30 Hz
    94U, // 2: 3840x2160 at 25 Hz
    93U, // 3: 3840x2160 at 24 Hz
    98U  // 4: 4096x2160 at 24 Hz
};

// Columns: number, refresh rate, blanking, and the timing as above.
//
// The sync pulses of 0x52 are positive, as VESA has them. The same mode is
// video code 16, whose pulses are positive as well. Linux has negative ones for
// 0x52 (checked 2026-12-22).
const struct EdidMonitorMode g_edidMonitorModes[] = {
    { 0x01U, 85U, EdidBlankingNormal,
      { 31500U, 640U, 32U, 64U, 96U, 350U, 32U, 3U, 60U, true, false } },
    { 0x02U, 85U, EdidBlankingNormal,
      { 31500U, 640U, 32U, 64U, 96U, 400U, 1U, 3U, 41U, false, true } },
    { 0x03U, 85U, EdidBlankingNormal,
      { 35500U, 720U, 36U, 72U, 108U, 400U, 1U, 3U, 42U, false, true } },
    { 0x04U, 60U, EdidBlankingNormal,
      { 25175U, 640U, 16U, 96U, 48U, 480U, 10U, 2U, 33U, false, false } },
    { 0x05U, 72U, EdidBlankingNormal,
      { 31500U, 640U, 24U, 40U, 128U, 480U, 9U, 3U, 28U, false, false } },
    { 0x06U, 75U, EdidBlankingNormal,
      { 31500U, 640U, 16U, 64U, 120U, 480U, 1U, 3U, 16U, false, false } },
    { 0x07U, 85U, EdidBlankingNormal,
      { 36000U, 640U, 56U, 56U, 80U, 480U, 1U, 3U, 25U, false, false } },
    { 0x08U, 56U, EdidBlankingNormal,
      { 36000U, 800U, 24U, 72U, 128U, 600U, 1U, 2U, 22U, true, true } },
    { 0x09U, 60U, EdidBlankingNormal,
      { 40000U, 800U, 40U, 128U, 88U, 600U, 1U, 4U, 23U, true, true } },
    { 0x0AU, 72U, EdidBlankingNormal,
      { 50000U, 800U, 56U, 120U, 64U, 600U, 37U, 6U, 23U, true, true } },
    { 0x0BU, 75U, EdidBlankingNormal,
      { 49500U, 800U, 16U, 80U, 160U, 600U, 1U, 3U, 21U, true, true } },
    { 0x0CU, 85U, EdidBlankingNormal,
      { 56250U, 800U, 32U, 64U, 152U, 600U, 1U, 3U, 27U, true, true } },
    { 0x0DU, 120U, EdidBlankingReduced,
      { 73250U, 800U, 48U, 32U, 80U, 600U, 3U, 4U, 29U, true, false } },
    { 0x0EU, 60U, EdidBlankingNormal,
      { 33750U, 848U, 16U, 112U, 112U, 480U, 6U, 8U, 23U, true, true } },
    { 0x10U, 60U, EdidBlankingNormal,
      { 65000U, 1024U, 24U, 136U, 160U, 768U, 3U, 6U, 29U, false, false } },
    { 0x11U, 70U, EdidBlankingNormal,
      { 75000U, 1024U, 24U, 136U, 144U, 768U, 3U, 6U, 29U, false, false } },
    { 0x12U, 75U, EdidBlankingNormal,
      { 78750U, 1024U, 16U, 96U, 176U, 768U, 1U, 3U, 28U, true, true } },
    { 0x13U, 85U, EdidBlankingNormal,
      { 94500U, 1024U, 48U, 96U, 208U, 768U, 1U, 3U, 36U, true, true } },
    { 0x14U, 120U, EdidBlankingReduced,
      { 115500U, 1024U, 48U, 32U, 80U, 768U, 3U, 4U, 38U, true, false } },
    { 0x15U, 75U, EdidBlankingNormal,
      { 108000U, 1152U, 64U, 128U, 256U, 864U, 1U, 3U, 32U, true, true } },
    { 0x16U, 60U, EdidBlankingReduced,
      { 68250U, 1280U, 48U, 32U, 80U, 768U, 3U, 7U, 12U, true, false } },
    { 0x17U, 60U, EdidBlankingNormal,
      { 79500U, 1280U, 64U, 128U, 192U, 768U, 3U, 7U, 20U, false, true } },
    { 0x18U, 75U, EdidBlankingNormal,
      { 102250U, 1280U, 80U, 128U, 208U, 768U, 3U, 7U, 27U, false, true } },
    { 0x19U, 85U, EdidBlankingNormal,
      { 117500U, 1280U, 80U, 136U, 216U, 768U, 3U, 7U, 31U, false, true } },
    { 0x1AU, 120U, EdidBlankingReduced,
      { 140250U, 1280U, 48U, 32U, 80U, 768U, 3U, 7U, 35U, true, false } },
    { 0x1BU, 60U, EdidBlankingReduced,
      { 71000U, 1280U, 48U, 32U, 80U, 800U, 3U, 6U, 14U, true, false } },
    { 0x1CU, 60U, EdidBlankingNormal,
      { 83500U, 1280U, 72U, 128U, 200U, 800U, 3U, 6U, 22U, false, true } },
    { 0x1DU, 75U, EdidBlankingNormal,
      { 106500U, 1280U, 80U, 128U, 208U, 800U, 3U, 6U, 29U, false, true } },
    { 0x1EU, 85U, EdidBlankingNormal,
      { 122500U, 1280U, 80U, 136U, 216U, 800U, 3U, 6U, 34U, false, true } },
    { 0x1FU, 120U, EdidBlankingReduced,
      { 146250U, 1280U, 48U, 32U, 80U, 800U, 3U, 6U, 38U, true, false } },
    { 0x20U, 60U, EdidBlankingNormal,
      { 108000U, 1280U, 96U, 112U, 312U, 960U, 1U, 3U, 36U, true, true } },
    { 0x21U, 85U, EdidBlankingNormal,
      { 148500U, 1280U, 64U, 160U, 224U, 960U, 1U, 3U, 47U, true, true } },
    { 0x22U, 120U, EdidBlankingReduced,
      { 175500U, 1280U, 48U, 32U, 80U, 960U, 3U, 4U, 50U, true, false } },
    { 0x23U, 60U, EdidBlankingNormal,
      { 108000U, 1280U, 48U, 112U, 248U, 1024U, 1U, 3U, 38U, true, true } },
    { 0x24U, 75U, EdidBlankingNormal,
      { 135000U, 1280U, 16U, 144U, 248U, 1024U, 1U, 3U, 38U, true, true } },
    { 0x25U, 85U, EdidBlankingNormal,
      { 157500U, 1280U, 64U, 160U, 224U, 1024U, 1U, 3U, 44U, true, true } },
    { 0x26U, 120U, EdidBlankingReduced,
      { 187250U, 1280U, 48U, 32U, 80U, 1024U, 3U, 7U, 50U, true, false } },
    { 0x27U, 60U, EdidBlankingNormal,
      { 85500U, 1360U, 64U, 112U, 256U, 768U, 3U, 6U, 18U, true, true } },
    { 0x28U, 120U, EdidBlankingReduced,
      { 148250U, 1360U, 48U, 32U, 80U, 768U, 3U, 5U, 37U, true, false } },
    { 0x29U, 60U, EdidBlankingReduced,
      { 101000U, 1400U, 48U, 32U, 80U, 1050U, 3U, 4U, 23U, true, false } },
    { 0x2AU, 60U, EdidBlankingNormal,
      { 121750U, 1400U, 88U, 144U, 232U, 1050U, 3U, 4U, 32U, false, true } },
    { 0x2BU, 75U, EdidBlankingNormal,
      { 156000U, 1400U, 104U, 144U, 248U, 1050U, 3U, 4U, 42U, false, true } },
    { 0x2CU, 85U, EdidBlankingNormal,
      { 179500U, 1400U, 104U, 152U, 256U, 1050U, 3U, 4U, 48U, false, true } },
    { 0x2DU, 120U, EdidBlankingReduced,
      { 208000U, 1400U, 48U, 32U, 80U, 1050U, 3U, 4U, 55U, true, false } },
    { 0x2EU, 60U, EdidBlankingReduced,
      { 88750U, 1440U, 48U, 32U, 80U, 900U, 3U, 6U, 17U, true, false } },
    { 0x2FU, 60U, EdidBlankingNormal,
      { 106500U, 1440U, 80U, 152U, 232U, 900U, 3U, 6U, 25U, false, true } },
    { 0x30U, 75U, EdidBlankingNormal,
      { 136750U, 1440U, 96U, 152U, 248U, 900U, 3U, 6U, 33U, false, true } },
    { 0x31U, 85U, EdidBlankingNormal,
      { 157000U, 1440U, 104U, 152U, 256U, 900U, 3U, 6U, 39U, false, true } },
    { 0x32U, 120U, EdidBlankingReduced,
      { 182750U, 1440U, 48U, 32U, 80U, 900U, 3U, 6U, 44U, true, false } },
    { 0x33U, 60U, EdidBlankingNormal,
      { 162000U, 1600U, 64U, 192U, 304U, 1200U, 1U, 3U, 46U, true, true } },
    { 0x34U, 65U, EdidBlankingNormal,
      { 175500U, 1600U, 64U, 192U, 304U, 1200U, 1U, 3U, 46U, true, true } },
    { 0x35U, 70U, EdidBlankingNormal,
      { 189000U, 1600U, 64U, 192U, 304U, 1200U, 1U, 3U, 46U, true, true } },
    { 0x36U, 75U, EdidBlankingNormal,
      { 202500U, 1600U, 64U, 192U, 304U, 1200U, 1U, 3U, 46U, true, true } },
    { 0x37U, 85U, EdidBlankingNormal,
      { 229500U, 1600U, 64U, 192U, 304U, 1200U, 1U, 3U, 46U, true, true } },
    { 0x38U, 120U, EdidBlankingReduced,
      { 268250U, 1600U, 48U, 32U, 80U, 1200U, 3U, 4U, 64U, true, false } },
    { 0x39U, 60U, EdidBlankingReduced,
      { 119000U, 1680U, 48U, 32U, 80U, 1050U, 3U, 6U, 21U, true, false } },
    { 0x3AU, 60U, EdidBlankingNormal,
      { 146250U, 1680U, 104U, 176U, 280U, 1050U, 3U, 6U, 30U, false, true } },
    { 0x3BU, 75U, EdidBlankingNormal,
      { 187000U, 1680U, 120U, 176U, 296U, 1050U, 3U, 6U, 40U, false, true } },
    { 0x3CU, 85U, EdidBlankingNormal,
      { 214750U, 1680U, 128U, 176U, 304U, 1050U, 3U, 6U, 46U, false, true } },
    { 0x3DU, 120U, EdidBlankingReduced,
      { 245500U, 1680U, 48U, 32U, 80U, 1050U, 3U, 6U, 53U, true, false } },
    { 0x3EU, 60U, EdidBlankingNormal,
      { 204750U, 1792U, 128U, 200U, 328U, 1344U, 1U, 3U, 46U, false, true } },
    { 0x3FU, 75U, EdidBlankingNormal,
      { 261000U, 1792U, 96U, 216U, 352U, 1344U, 1U, 3U, 69U, false, true } },
    { 0x41U, 60U, EdidBlankingNormal,
      { 218250U, 1856U, 96U, 224U, 352U, 1392U, 1U, 3U, 43U, false, true } },
    { 0x42U, 75U, EdidBlankingNormal,
      { 288000U, 1856U, 128U, 224U, 352U, 1392U, 1U, 3U, 104U, false, true } },
    { 0x44U, 60U, EdidBlankingReduced,
      { 154000U, 1920U, 48U, 32U, 80U, 1200U, 3U, 6U, 26U, true, false } },
    { 0x45U, 60U, EdidBlankingNormal,
      { 193250U, 1920U, 136U, 200U, 336U, 1200U, 3U, 6U, 36U, false, true } },
    { 0x46U, 75U, EdidBlankingNormal,
      { 245250U, 1920U, 136U, 208U, 344U, 1200U, 3U, 6U, 46U, false, true } },
    { 0x47U, 85U, EdidBlankingNormal,
      { 281250U, 1920U, 144U, 208U, 352U, 1200U, 3U, 6U, 53U, false, true } },
    { 0x49U, 60U, EdidBlankingNormal,
      { 234000U, 1920U, 128U, 208U, 344U, 1440U, 1U, 3U, 56U, false, true } },
    { 0x4AU, 75U, EdidBlankingNormal,
      { 297000U, 1920U, 144U, 224U, 352U, 1440U, 1U, 3U, 56U, false, true } },
    { 0x4CU, 60U, EdidBlankingReduced,
      { 268500U, 2560U, 48U, 32U, 80U, 1600U, 3U, 6U, 37U, true, false } },
    { 0x51U, 60U, EdidBlankingNormal,
      { 85500U, 1366U, 70U, 143U, 213U, 768U, 3U, 3U, 24U, true, true } },
    { 0x52U, 60U, EdidBlankingNormal,
      { 148500U, 1920U, 88U, 44U, 148U, 1080U, 4U, 5U, 36U, true, true } },
    { 0x53U, 60U, EdidBlankingReducedOnly,
      { 108000U, 1600U, 24U, 80U, 96U, 900U, 1U, 3U, 96U, true, true } },
    { 0x54U, 60U, EdidBlankingReducedOnly,
      { 162000U, 2048U, 26U, 80U, 96U, 1152U, 1U, 3U, 44U, true, true } },
    { 0x55U, 60U, EdidBlankingNormal,
      { 74250U, 1280U, 110U, 40U, 220U, 720U, 5U, 5U, 20U, true, true } },
    { 0x56U, 60U, EdidBlankingReducedOnly,
      { 72000U, 1366U, 14U, 56U, 64U, 768U, 1U, 3U, 28U, true, true } },
    { EDID_MONITOR_MODE_640X480_67, 67U, EdidBlankingNormal,
      { 30240U, 640U, 64U, 64U, 96U, 480U, 3U, 3U, 39U, false, false } },
    { EDID_MONITOR_MODE_720X400_70, 70U, EdidBlankingNormal,
      { 28320U, 720U, 18U, 108U, 54U, 400U, 12U, 2U, 35U, false, true } },
    { EDID_MONITOR_MODE_720X400_88, 88U, EdidBlankingNormal,
      { 35500U, 720U, 18U, 108U, 54U, 400U, 21U, 2U, 26U, false, false } },
    { EDID_MONITOR_MODE_832X624_75, 75U, EdidBlankingNormal,
      { 57284U, 832U, 32U, 64U, 224U, 624U, 1U, 3U, 39U, false, false } },
};
const uint32_t g_edidMonitorModeCount = sizeof(g_edidMonitorModes) / sizeof(g_edidMonitorModes[0]);

// The interlaced mode 1024x768 at 43 Hz (byte 36, bit 4) has no entry in the
// table above. The bit of byte 37 stands for 1152x870 at 75 Hz of the Apple
// Macintosh II. It gets 1152x864 at 75 Hz of the VESA list, as in Linux.
const uint8_t g_edidEstablished[EDID_ESTABLISHED_COUNT] = {
    // Byte 35 of block 0.
    EDID_MONITOR_MODE_720X400_70, EDID_MONITOR_MODE_720X400_88, 0x04U, EDID_MONITOR_MODE_640X480_67,
    0x05U, 0x06U, 0x08U, 0x09U,
    // Byte 36 of block 0.
    0x0AU, 0x0BU, EDID_MONITOR_MODE_832X624_75, EDID_MONITOR_MODE_NONE,
    0x10U, 0x11U, 0x12U, 0x24U,
    // Byte 37 of block 0.
    0x15U
};

const uint8_t g_edidEstablishedThree[EDID_ESTABLISHED_THREE_COUNT] = {
    0x01U, 0x02U, 0x03U, 0x07U, 0x0EU, 0x0CU, 0x13U, 0x15U,
    0x16U, 0x17U, 0x18U, 0x19U, 0x20U, 0x21U, 0x23U, 0x25U,
    0x27U, 0x2EU, 0x2FU, 0x30U, 0x31U, 0x29U, 0x2AU, 0x2BU,
    0x2CU, 0x39U, 0x3AU, 0x3BU, 0x3CU, 0x33U, 0x34U, 0x35U,
    0x36U, 0x37U, 0x3EU, 0x3FU, 0x41U, 0x42U, 0x44U, 0x45U,
    0x46U, 0x47U, 0x49U, 0x4AU
};

const struct EdidVideoCode*
EdidFindVideoCode(
    _In_ uint8_t code)
{
    for (uint32_t i = 0; i < g_edidVideoCodeCount; i++) {
        if (g_edidVideoCodes[i].Code == code) {
            return &g_edidVideoCodes[i];
        }
    }
    return NULL;
}

const struct EdidMonitorMode*
EdidFindMonitorMode(
    _In_ uint8_t id)
{
    for (uint32_t i = 0; i < g_edidMonitorModeCount; i++) {
        if (g_edidMonitorModes[i].Id == id) {
            return &g_edidMonitorModes[i];
        }
    }
    return NULL;
}

const struct EdidMonitorMode*
EdidFindMonitorModeBySize(
    _In_ uint32_t          width,
    _In_ uint32_t          height,
    _In_ uint32_t          refreshHz,
    _In_ enum EdidBlanking blanking)
{
    for (uint32_t i = 0; i < g_edidMonitorModeCount; i++) {
        const struct EdidMonitorMode* row = &g_edidMonitorModes[i];

        if (row->Timing.HActive == width && row->Timing.VActive == height &&
            row->RefreshHz == refreshHz && row->Blanking == blanking) {
            return row;
        }
    }
    return NULL;
}
