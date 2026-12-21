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
 * Register window, clock, reset, delay and logging callbacks for bcm-display
 * hardware libraries. Nothing here calls Vali runtime APIs directly, so host
 * tests compile the hardware code unchanged against simulated register banks.
 */

#ifndef __BCM_DISPLAY_REGISTERS_H__
#define __BCM_DISPLAY_REGISTERS_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief One memory-mapped register block with bounds checking.
 * Length is the mapped byte size of the window. Read and Write operate on
 * 32-bit registers at byte offsets that must be 4-byte aligned and inside
 * Length.
 */
struct BcmDisplayRegSpace {
    uint32_t (*Read)(void* context, uint32_t offset);
    void     (*Write)(void* context, uint32_t offset, uint32_t value);
    void*    Context;
    uint64_t Length;
};

static inline bool
BcmDisplayRegRead(
    _In_  const struct BcmDisplayRegSpace* space,
    _In_  uint32_t                         offset,
    _Out_ uint32_t*                        valueOut)
{
    if (space == NULL || space->Read == NULL || valueOut == NULL) {
        return false;
    }
    if ((offset & 3U) != 0 || (uint64_t)offset + sizeof(uint32_t) > space->Length) {
        return false;
    }
    *valueOut = space->Read(space->Context, offset);
    return true;
}

static inline bool
BcmDisplayRegWrite(
    _In_ const struct BcmDisplayRegSpace* space,
    _In_ uint32_t                         offset,
    _In_ uint32_t                         value)
{
    if (space == NULL || space->Write == NULL) {
        return false;
    }
    if ((offset & 3U) != 0 || (uint64_t)offset + sizeof(uint32_t) > space->Length) {
        return false;
    }
    space->Write(space->Context, offset, value);
    return true;
}

/**
 * @brief Named clock targets the display hardware raises with SetMinRate.
 * ScalerCore is firmware clock 4 on both SoCs. HdmiHsm is firmware clock 13.
 * HdmiBvb is firmware clock 14.
 */
enum BcmDisplayClockId {
    BcmDisplayClockScalerCore = 0,
    BcmDisplayClockHdmiHsm,
    BcmDisplayClockHdmiBvb
};

/**
 * @brief Platform callbacks for clocks, resets, delays and logging.
 * SetMinClockRate asks the firmware clock driver to run a clock at least at
 * hz and writes the resulting rate to actualHzOut. ResetHdmi pulses the dvp
 * reset line of HDMI0. Only the BCM2712 backend calls it, as Linux pulses the
 * line on neither SoC (see Bcm2711HdmiReset). DelayUs waits at least microseconds. Log prints one
 * diagnostic line without a trailing newline.
 */
struct BcmDisplayPlatformOps {
    oserr_t (*SetMinClockRate)(
        void*                  context,
        enum BcmDisplayClockId clock,
        uint64_t               hz,
        uint64_t*              actualHzOut);
    oserr_t (*ResetHdmi)(void* context);
    void    (*DelayUs)(void* context, uint32_t microseconds);
    void    (*Log)(void* context, const char* line);
    void*   Context;
};

/** @brief Maps the HDMI0 register blocks used for video output. */
struct BcmDisplayHdmiWindows {
    struct BcmDisplayRegSpace Hdmi;   // DT index 0 ("hdmi")
    struct BcmDisplayRegSpace Dvp;    // DT index 1 ("dvp")
    struct BcmDisplayRegSpace Phy;    // DT index 2 ("phy")
    struct BcmDisplayRegSpace Rm;     // DT index 3 ("rm")
    struct BcmDisplayRegSpace Packet; // DT index 4 ("packet")
    struct BcmDisplayRegSpace Csc;    // DT index 6 ("csc")
    struct BcmDisplayRegSpace Hd;     // DT index 8 ("hd")
};

#endif //!__BCM_DISPLAY_REGISTERS_H__
