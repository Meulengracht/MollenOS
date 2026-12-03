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
 * Types of the power system call (SystemPower). Only a process with the
 * POWER_CONTROL capability may make the call. See
 * docs/system-shutdown-design.md for the shutdown sequence around it.
 */

#ifndef __OS_TYPES_POWER_H__
#define __OS_TYPES_POWER_H__

// What SystemPower does once the other cores are stopped. 0 is not a valid
// kind, so a value that was never set is refused with OS_EINVALPARAMS.
enum OSSystemPowerKind {
    // Turn the machine off.
    OSSYSTEMPOWER_OFF    = 1,
    // Reset the machine, so it boots again.
    OSSYSTEMPOWER_REBOOT = 2
};

#endif //!__OS_TYPES_POWER_H__
