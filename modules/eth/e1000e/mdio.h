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
 * Access to the PHY over MDIO, the management bus between MAC and PHY. The
 * MAC runs one Clause 22 transaction at a time through its MDIC register. This
 * file runs single transactions, and supplies the read, write and delay
 * operations the common MDIO code calls.
 */

#ifndef __E1000E_MDIO_H__
#define __E1000E_MDIO_H__

#include "../common/mdio.h"

DECL_STRUCT(E1000eController);

/**
 * Whether the caller of a transaction is ready for a failure.
 */
enum E1000eMdioErrors {
    // A failure is an error, and is logged.
    E1000E_MDIO_ERRORS_LOGGED,
    // The caller tries whether the PHY answers. A failure is only returned.
    E1000E_MDIO_ERRORS_EXPECTED
};

/**
 * @brief Read one PHY register.
 * @param controller State protected by the adapter lock. The PHY must be reserved
 *                   (E1000eFamily_t.LockPhy).
 * @param address MDIO address of the PHY.
 * @param reg Clause 22 register, zero through 31.
 * @param errors Whether a failure is logged.
 * @param valueOut Receives the value on success.
 * @return OS_EOK, OS_ETIMEOUT if the transaction does not end, OS_EDEVFAULT if it
 *         fails, or a register or wait error.
 */
__EXTERN oserr_t
E1000eMdioRead(
    _In_  E1000eController_t*   controller,
    _In_  uint8_t               address,
    _In_  uint8_t               reg,
    _In_  enum E1000eMdioErrors errors,
    _Out_ uint16_t*             valueOut);

/**
 * @brief Write one PHY register.
 * @param controller State protected by the adapter lock. The PHY must be reserved
 *                   (E1000eFamily_t.LockPhy).
 * @param address MDIO address of the PHY.
 * @param reg Clause 22 register, zero through 31.
 * @param errors Whether a failure is logged.
 * @param value Value to write.
 * @return Same as E1000eMdioRead. A failed write may have reached the PHY.
 */
__EXTERN oserr_t
E1000eMdioWrite(
    _In_ E1000eController_t*   controller,
    _In_ uint8_t               address,
    _In_ uint8_t               reg,
    _In_ enum E1000eMdioErrors errors,
    _In_ uint16_t              value);

// Operations for MdioInitialize. Their context is the E1000eController_t. Each
// read and write reserves the PHY through the family record first.
extern const struct MdioOperations g_e1000eMdioOperations;

#endif //!__E1000E_MDIO_H__
