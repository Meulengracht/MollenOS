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
 * Generic AArch64 power-off and reset (ArchPlatformPower) through PSCI
 * SYSTEM_OFF and SYSTEM_RESET, see <arm64/psci.h>.
 */
#define __MODULE "POWR"

#include <arch/platform.h>
#include <arm64/psci.h>

oserr_t
ArchPlatformPower(
    _In_ enum OSSystemPowerKind kind)
{
    return Arm64PsciSystemPower(kind);
}
