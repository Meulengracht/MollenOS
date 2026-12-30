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
 * Power Definitions
 * - Turning the machine off or resetting it, for the power service.
 */

#ifndef __DDK_SYSTEM_POWER_H__
#define __DDK_SYSTEM_POWER_H__

#include <ddk/ddkdefs.h>
#include <os/types/power.h>

_CODE_BEGIN

/**
 * @brief Turns the machine off or resets it.
 *
 * The caller needs the POWER_CONTROL capability (power-control in its
 * manifest). The kernel halts the other cores and asks the platform to act,
 * so nothing is flushed or stopped here. Do that first.
 *
 * @param kind OSSYSTEMPOWER_OFF or OSSYSTEMPOWER_REBOOT.
 * @return Does not return when it works. OS_EINVALPARAMS for another kind,
 *         OS_EPERMISSIONS without the capability. When the platform cannot do
 *         it, the kernel logs that and halts, so the call does not return
 *         then either.
 */
DDKDECL(oserr_t,
SystemPower(
    _In_ enum OSSystemPowerKind kind));

_CODE_END
#endif //!__DDK_SYSTEM_POWER_H__
