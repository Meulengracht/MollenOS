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
 * Clause 22 transactions through the GEM PHY maintenance register. See mdio.h.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "registers.h"
#include "mdio.h"

// A Clause 22 transaction is 64 bits long. At about 2 MHz that takes about
// 30 us. The wait starts with short steps, so a normal transaction costs tens
// of microseconds. Each step is twice as long as the one before, up to 1 ms,
// so a PHY that never answers does not cost thousands of register reads. The
// wait gives up after 100 ms in total.
#define RP1_GEM_MDIO_FIRST_STEP_US   10U
#define RP1_GEM_MDIO_LONGEST_STEP_US 1000U
#define RP1_GEM_MDIO_TIMEOUT_US      100000U

// MDC dividers in increasing order, with the NCFGR.CLK value of each.
static const struct {
    uint32_t Divisor;
    uint32_t Value;
} g_mdcDividers[] = {
    { 8,   RP1_GEM_MDC_DIV8 },
    { 16,  RP1_GEM_MDC_DIV16 },
    { 32,  RP1_GEM_MDC_DIV32 },
    { 48,  RP1_GEM_MDC_DIV48 },
    { 64,  RP1_GEM_MDC_DIV64 },
    { 96,  RP1_GEM_MDC_DIV96 },
    { 128, RP1_GEM_MDC_DIV128 },
    { 224, RP1_GEM_MDC_DIV224 }
};

oserr_t
Rp1GemMdioClockDivider(
    _In_  uint64_t  pclkHz,
    _Out_ uint32_t* divider)
{
    size_t i;

    if (pclkHz == 0) {
        ERROR("RP1 GEM MDIO: pclk rate is zero");
        return OS_ENOTSUPPORTED;
    }

    // The smallest divisor gives the fastest MDC that is still allowed.
    for (i = 0; i < sizeof(g_mdcDividers) / sizeof(g_mdcDividers[0]); i++) {
        if (pclkHz <= (uint64_t)RP1_GEM_MDC_MAX_RATE_HZ * g_mdcDividers[i].Divisor) {
            *divider = g_mdcDividers[i].Value;
            return OS_EOK;
        }
    }

    ERROR("RP1 GEM MDIO: pclk runs at %llu Hz, too fast for any MDC divider",
        (unsigned long long)pclkHz);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__WaitMdioIdle(
    _In_ Rp1GemMdio_t* mdio)
{
    uint32_t waited = 0;
    uint32_t step = RP1_GEM_MDIO_FIRST_STEP_US;
    uint32_t value;
    oserr_t  status;

    while (1) {
        value = Rp1GemRegisterRead(mdio->Registers, RP1_GEM_NSR);
        if (value & RP1_GEM_NSR_IDLE) {
            return OS_EOK;
        }

        if (waited >= RP1_GEM_MDIO_TIMEOUT_US) {
            WARNING("RP1 GEM MDIO: still busy after %u us, NSR=0x%08x", waited, value);
            return OS_ETIMEOUT;
        }

        // The last step is cut short so the total wait is exactly the timeout.
        if (step > RP1_GEM_MDIO_TIMEOUT_US - waited) {
            step = RP1_GEM_MDIO_TIMEOUT_US - waited;
        }

        status = DDKStallUs(step);
        if (status != OS_EOK) {
            ERROR("RP1 GEM MDIO: waiting %u us failed: %u", step, status);
            return status;
        }

        waited += step;
        step *= 2;
        if (step > RP1_GEM_MDIO_LONGEST_STEP_US) {
            step = RP1_GEM_MDIO_LONGEST_STEP_US;
        }
    }
}

/**
 * Run one transaction: wait for the port to be idle, write the frame to MAN,
 * then wait for it to finish. The GEM reports no MDIO errors. A PHY that does
 * not answer a read leaves the data lines high, so the read returns 0xffff.
 */
static oserr_t
__Transaction(
    _In_ Rp1GemMdio_t* mdio,
    _In_ uint32_t      frame)
{
    oserr_t status;

    status = __WaitMdioIdle(mdio);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1GemRegisterWrite(mdio->Registers, RP1_GEM_MAN, frame);
    if (status != OS_EOK) {
        ERROR("RP1 GEM MDIO: writing frame 0x%08x failed: %u", frame, status);
        return status;
    }
    return __WaitMdioIdle(mdio);
}

static uint32_t
__Frame(
    _In_ uint32_t operation,
    _In_ uint8_t  address,
    _In_ uint8_t  reg)
{
    return RP1_GEM_MAN_CLAUSE22 | operation | RP1_GEM_MAN_CODE |
        ((uint32_t)address << RP1_GEM_MAN_PHY_SHIFT) |
        ((uint32_t)reg << RP1_GEM_MAN_REGISTER_SHIFT);
}

static oserr_t
__Read(
    _In_  void*     context,
    _In_  uint8_t   address,
    _In_  uint8_t   reg,
    _Out_ uint16_t* value)
{
    Rp1GemMdio_t* mdio = context;
    oserr_t       status;

    status = __Transaction(mdio, __Frame(RP1_GEM_MAN_READ, address, reg));
    if (status != OS_EOK) {
        return status;
    }
    *value = (uint16_t)(Rp1GemRegisterRead(mdio->Registers, RP1_GEM_MAN) & RP1_GEM_MAN_DATA_MASK);
    return OS_EOK;
}

static oserr_t
__Write(
    _In_ void*    context,
    _In_ uint8_t  address,
    _In_ uint8_t  reg,
    _In_ uint16_t value)
{
    return __Transaction(context, __Frame(RP1_GEM_MAN_WRITE, address, reg) | value);
}

static oserr_t
__Delay(
    _In_ void*    context,
    _In_ uint32_t microseconds)
{
    // The delay needs nothing from the MDIO context.
    (void)context;
    return DDKStallUs(microseconds);
}

const struct MdioOperations g_rp1GemMdioOperations = {
    .Read = __Read,
    .Write = __Write,
    .DelayUs = __Delay
};
