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
 * Raspberry Pi power-off and reset (ArchSystemPower). Not supported yet.
 * Stage 5 of docs/system-shutdown-design.md adds the Raspberry Pi 4
 * watchdog reset and PSCI for the Raspberry Pi 5. Until then the power
 * system call logs the failure and halts the cores.
 */
#define __MODULE "POWR"

#include <arch/utils.h>
#include <debug.h>

oserr_t
ArchSystemPower(
        _In_ enum OSSystemPowerKind kind)
{
    if (kind != OSSYSTEMPOWER_OFF && kind != OSSYSTEMPOWER_REBOOT) {
        return OS_EINVALPARAMS;
    }
    ERROR("ArchSystemPower: power-off and reset are not supported on the Raspberry Pi yet");
    return OS_ENOTSUPPORTED;
}
