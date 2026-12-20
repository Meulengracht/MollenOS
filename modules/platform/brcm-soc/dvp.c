/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The reset lines and clock gates of the HDMI "dvp" blocks
 * ("brcm,brcm2711-dvp") of the BCM2711 (Raspberry Pi 4) and BCM2712
 * (Raspberry Pi 5).
 *
 * The HDMI nodes name the block for their reset and for their audio clock.
 * On the Pi 4 hdmi0 names "resets = <&dvp 0>" and the clock <&dvp 0>, and
 * hdmi1 names reset 1 and clock 1. On the Pi 5 hdmi0 and hdmi1 name resets
 * 1 and 2, and clocks 0 and 1.
 *
 * The hardware (Linux drivers/clk/bcm/clk-bcm2711-dvp.c):
 * - Reset lines 0 to 5 are bits 0 to 5 of the register at 0x04 (SW_INIT).
 *   A set bit holds the device on that line in reset, a clear bit lets it
 *   run.
 * - Clock 0 ("hdmi0-108MHz") is gated by bit 3 and clock 1 ("hdmi1-108MHz")
 *   by bit 4 of the register at 0x08 (MISC_CONFIG). A set bit stops the
 *   clock, a clear bit lets it run.
 * - Both clocks run at the rate of the block's parent clock. In the Pi 4 and
 *   Pi 5 trees that is "clk_108MHz", a fixed clock of 108 MHz that always
 *   runs.
 * - The tree gives the block 0x10 bytes. The driver needs 0x0c of them.
 *
 * Every switch is one read of its register and one write of it back with
 * only its own bit changed, so the other lines and gates in the register
 * stay as they were. Linux does the same and waits nothing before or after
 * such a write, so the driver waits nothing either.
 *
 * deviced counts the users of each reset line (reset-owner.c) and of each
 * clock (clock-owner.c), and sends a request only for the first and the last
 * user. The driver does what each request says and keeps no count.
 *
 * No register access before the first request:
 * Setup maps the register range and reads nothing. The first register access
 * is made by the first reset or clock request from deviced. Reason: on QEMU's
 * raspi4b machine nothing answers at many of these addresses, and a read
 * there ends in an external abort, which ends this driver. On the Pi 5 the
 * dvp node is enabled in the stock tree, so the block is set up on every
 * Pi 5 boot even while no device uses it.
 *
 * Parent clock:
 * The gates are served only when deviced reports a rate for clock 0 of the
 * block's own "clocks" property. On the bundled trees that is the fixed
 * 108 MHz clock, which deviced answers from the tree. When no rate can be
 * read, the block serves its reset lines only, and a device that names one
 * of its clocks keeps waiting.
 */

#include <ddk/devices/clock.h>
#include <ddk/utils.h>

#include "dvp.h"

// Bits of the clock gates, indexed by clock.
static const uint32_t g_gateBits[DVP_CLOCK_COUNT] = {
    DVP_GATE_CLOCK0_BIT,
    DVP_GATE_CLOCK1_BIT
};

void
DvpInitialize(
    _Out_ DvpBlock_t* block,
    _In_  uuid_t      deviceId)
{
    block->DeviceId = deviceId;
    block->Parent = DvpParentUnusable;
    block->ParentRate = 0;
    block->Registers = NULL;
}

oserr_t
DvpAttach(
    _InOut_ DvpBlock_t* block,
    _In_    DeviceIo_t* registers)
{
    if (registers->Type != DeviceIoMemoryBased || registers->Access.Memory.Length < DVP_MINIMUM_LENGTH) {
        ERROR("BRCM-SOC %u: the dvp block needs a memory register window of %u bytes (type %u, length %zu)",
              block->DeviceId, DVP_MINIMUM_LENGTH, registers->Type,
              registers->Type == DeviceIoMemoryBased ? registers->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }

    block->Registers = registers;
    return OS_EOK;
}

void
DvpReadParent(
    _InOut_ DvpBlock_t* block)
{
    uint64_t rate = 0;
    oserr_t  oserr;

    oserr = DeviceClockGetRate(block->DeviceId, 0, &rate);
    if (oserr != OS_EOK) {
        WARNING("BRCM-SOC %u: the rate of the dvp parent clock could not be read (%u), "
                "the clock gates are not served", block->DeviceId, oserr);
        block->Parent = DvpParentUnusable;
        return;
    }

    if (rate == 0) {
        WARNING("BRCM-SOC %u: the dvp parent clock reports 0 Hz, the clock gates are not served",
                block->DeviceId);
        block->Parent = DvpParentUnusable;
        return;
    }

    block->ParentRate = rate;
    block->Parent = DvpParentRunning;
}

// Sets (stop) or clears (run) one bit of a register. The other bits are
// written back as they were read.
static oserr_t
__Switch(
    _In_ DvpBlock_t* block,
    _In_ uint32_t    reg,
    _In_ uint32_t    bit,
    _In_ int         stop)
{
    uint32_t value;
    oserr_t  oserr;

    value = (uint32_t)DeviceIoRead(block->Registers, reg, sizeof(uint32_t));
    if (stop) {
        value |= 1U << bit;
    } else {
        value &= ~(1U << bit);
    }

    oserr = DeviceIoWrite(block->Registers, reg, value, sizeof(uint32_t));
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: writing bit %u of dvp register 0x%x failed: %u", block->DeviceId, bit, reg, oserr);
        return oserr;
    }
    return OS_EOK;
}

oserr_t
DvpResetSet(
    _In_ DvpBlock_t* block,
    _In_ uint32_t    line,
    _In_ int         asserted)
{
    if (line >= DVP_RESET_COUNT) {
        ERROR("BRCM-SOC %u: the dvp block has no reset line %u, it has lines 0 to %u",
              block->DeviceId, line, DVP_RESET_COUNT - 1);
        return OS_EINVALPARAMS;
    }
    return __Switch(block, DVP_RESET_REGISTER, line, asserted);
}

// Checks that a clock is one the block serves. Logs a refused one.
static oserr_t
__CheckClock(
    _In_ DvpBlock_t* block,
    _In_ uint32_t    clock,
    _In_ const char* request)
{
    if (clock >= DVP_CLOCK_COUNT) {
        ERROR("BRCM-SOC %u: %s for dvp clock %u refused, the block has clocks 0 to %u",
              block->DeviceId, request, clock, DVP_CLOCK_COUNT - 1);
        return OS_EINVALPARAMS;
    }

    if (block->Parent != DvpParentRunning) {
        ERROR("BRCM-SOC %u: %s for dvp clock %u refused, the parent clock has no usable rate",
              block->DeviceId, request, clock);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
DvpClockGetEnabled(
    _In_  DvpBlock_t* block,
    _In_  uint32_t    clock,
    _Out_ int*        enabled)
{
    uint32_t value;
    oserr_t  oserr;

    oserr = __CheckClock(block, clock, "reading the state");
    if (oserr != OS_EOK) {
        return oserr;
    }

    value = (uint32_t)DeviceIoRead(block->Registers, DVP_GATE_REGISTER, sizeof(uint32_t));
    *enabled = (value & (1U << g_gateBits[clock])) == 0;
    return OS_EOK;
}

oserr_t
DvpClockSetEnabled(
    _In_ DvpBlock_t* block,
    _In_ uint32_t    clock,
    _In_ int         enabled)
{
    oserr_t oserr;

    oserr = __CheckClock(block, clock, "switching");
    if (oserr != OS_EOK) {
        return oserr;
    }
    return __Switch(block, DVP_GATE_REGISTER, g_gateBits[clock], !enabled);
}

oserr_t
DvpClockGetRate(
    _In_  DvpBlock_t* block,
    _In_  uint32_t    clock,
    _Out_ uint64_t*   rate)
{
    oserr_t oserr;

    oserr = __CheckClock(block, clock, "reading the rate");
    if (oserr != OS_EOK) {
        return oserr;
    }

    *rate = block->ParentRate;
    return OS_EOK;
}

oserr_t
DvpClockSetMinRate(
    _In_  DvpBlock_t* block,
    _In_  uint32_t    clock,
    _In_  uint64_t    minimum,
    _Out_ uint64_t*   rate)
{
    oserr_t oserr;

    oserr = __CheckClock(block, clock, "raising the rate");
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A minimum of 0 asks for nothing, so it is a broken request.
    if (minimum == 0) {
        ERROR("BRCM-SOC %u: raising the rate of dvp clock %u refused, the minimum rate is 0",
              block->DeviceId, clock);
        return OS_EINVALPARAMS;
    }

    // The rate is fixed. A clock that is fast enough stays as it is, and
    // nothing can make it faster.
    if (block->ParentRate < minimum) {
        WARNING("BRCM-SOC %u: dvp clock %u runs at %llu Hz, %llu Hz is asked and the rate cannot be changed",
                block->DeviceId, clock, (unsigned long long)block->ParentRate, (unsigned long long)minimum);
        return OS_ENOTSUPPORTED;
    }

    *rate = block->ParentRate;
    return OS_EOK;
}
