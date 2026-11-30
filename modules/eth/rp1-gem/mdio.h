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
 * Access to the PHY over MDIO, the two-wire management bus. The GEM runs one
 * Clause 22 transaction at a time through its PHY maintenance register (MAN).
 * This file supplies the read, write and delay operations the common MDIO
 * code calls, and picks the MDC clock divider.
 */

#ifndef __RP1_GEM_MDIO_H__
#define __RP1_GEM_MDIO_H__

#include <ddk/io.h>

#include "../common/mdio.h"

// Highest MDC clock rate the PHY accepts, from the IEEE 802.3 MDIO rules.
#define RP1_GEM_MDC_MAX_RATE_HZ 2500000U

/**
 * @brief Context of the GEM MDIO operations.
 * Registers is the mapped GEM window. The common MDIO code runs one
 * transaction at a time, so no other state is needed.
 */
typedef struct Rp1GemMdio {
    DeviceIo_t* Registers;
} Rp1GemMdio_t;

// Operations for MdioInitialize. Their context is an Rp1GemMdio_t.
extern const struct MdioOperations g_rp1GemMdioOperations;

/**
 * @brief Pick the NCFGR.CLK divider that keeps MDC at or below
 * RP1_GEM_MDC_MAX_RATE_HZ, the same way as the Linux driver (gem_mdc_clk_div).
 * @param pclkHz Rate of the GEM's pclk in Hz.
 * @param divider Receives an RP1_GEM_MDC_DIV* value. Unchanged on failure.
 * @return OS_EOK, or OS_ENOTSUPPORTED when pclk is zero or so fast that even
 *         the largest divider gives a clock above the limit.
 */
__EXTERN oserr_t
Rp1GemMdioClockDivider(
    _In_  uint64_t  pclkHz,
    _Out_ uint32_t* divider);

#endif //!__RP1_GEM_MDIO_H__
