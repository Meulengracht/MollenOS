/**
 * Copyright, Philip Meulengracht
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
 */

#include <debug.h>
#include "platform.h"
#include "private.h"
#include "its-unit.h"

// The ACPI code fills this in once all the required tables have been checked.
// Only the UART fields are set earlier, when the SPCR console is set up. RPi
// builds use devicetree/platform.c instead, which defines its own copy.
struct Arm64Platform g_arm64Platform;

oserr_t
Arm64PlatformInterruptInitialize(
    _In_ uint32_t interruptCount)
{
    oserr_t status;

    (void)interruptCount;

    // Runs on the boot CPU right after the GICv3 backend has turned LPIs on,
    // which is what the ITS units need. The units are optional: a unit that
    // cannot be brought up is left out, and the boot goes on without it.
    status = Arm64ItsInitialize();
    if (status != OS_EOK) {
        WARNING("Arm64PlatformInterruptInitialize: no GICv3 ITS can be used: %u", status);
    }
    return OS_EOK;
}
