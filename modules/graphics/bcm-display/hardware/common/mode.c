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
 * Fixed 1920x1080 @ 60 Hz display timing, HDMI clock rate calculations and
 * the diagnostic logging helpers of the bcm-display hardware libraries.
 */

#include <bcm_display/hardware.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Standard CEA-861 VIC 16 timing for 1920x1080p @ 60 Hz (2200x1125 total,
// 148.5 MHz pixel clock, positive H and V sync).
static const struct BcmDisplayTiming g_mode1080p60 = {
    .HActive = 1920U,
    .HFrontPorch = 88U,
    .HSyncWidth = 44U,
    .HBackPorch = 148U,
    .VActive = 1080U,
    .VFrontPorch = 4U,
    .VSyncWidth = 5U,
    .VBackPorch = 36U,
    .PixelClockHz = 148500000ULL,
    .RefreshMillihertz = 60000U,
    .Vic = 16U,
    .HSyncPositive = true,
    .VSyncPositive = true
};

const struct BcmDisplayTiming*
BcmDisplayFixedMode1080p60(void)
{
    return &g_mode1080p60;
}

uint64_t
BcmDisplayHdmiHsmMinRate(
    _In_ uint64_t tmdsRateHz)
{
    uint64_t scaled = (tmdsRateHz / 100ULL) * 101ULL;

    return scaled > BCM_DISPLAY_HDMI_HSM_FLOOR_HZ ? scaled : BCM_DISPLAY_HDMI_HSM_FLOOR_HZ;
}

uint64_t
BcmDisplayHdmiBvbMinRate(
    _In_ uint64_t tmdsRateHz)
{
    if (tmdsRateHz > 297000000ULL) {
        return 300000000ULL;
    }
    if (tmdsRateHz > 148500000ULL) {
        return 150000000ULL;
    }
    return 75000000ULL;
}

void
BcmDisplayLog(
    _In_ const struct BcmDisplayPlatformOps* platform,
    _In_ const char*                         format,
    ...)
{
    char    buffer[200];
    va_list args;

    if (platform == NULL || platform->Log == NULL) {
        return;
    }

    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    buffer[sizeof(buffer) - 1U] = '\0';
    platform->Log(platform->Context, buffer);
}

void
BcmDisplayStateAppend(
    _In_ char*       text,
    _In_ size_t      size,
    _In_ const char* format,
    ...)
{
    size_t  used;
    va_list args;

    if (text == NULL || size == 0) {
        return;
    }
    used = strlen(text);
    if (used >= size - 1U) {
        return;
    }

    va_start(args, format);
    vsnprintf(text + used, size - used, format, args);
    va_end(args);
}

oserr_t
BcmDisplayStepFailed(
    _In_ const struct BcmDisplayHw* hw,
    _In_ const char*                block,
    _In_ const char*                step,
    _In_ oserr_t                    status)
{
    BcmDisplayLog(&hw->Config.Platform, "%s: %s %s failed (%u)",
                  hw->SoC == BcmDisplaySoCBcm2711 ? "bcm2711" : "bcm2712",
                  block, step, status);
    return status;
}
