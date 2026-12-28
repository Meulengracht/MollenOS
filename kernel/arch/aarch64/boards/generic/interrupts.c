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

#include <arm64/board.h>
#include <arm64/gic-its.h>
#include <debug.h>

oserr_t
Arm64BoardInterruptInitialize(
    _In_ uint32_t gicId,
    _In_ uint32_t interruptCount)
{
    oserr_t status;

    (void)gicId;
    (void)interruptCount;

    // Runs on the boot CPU right after the GICv3 backend has turned LPIs on,
    // which is what the ITS units need. The units are optional: a unit that
    // cannot be brought up is left out, and the boot goes on without it.
    status = Arm64ItsInitialize();
    if (status != OS_EOK) {
        WARNING("Arm64BoardInterruptInitialize: no GICv3 ITS can be used: %u", status);
    }

#if defined(__OSCONFIG_ACPI_SUPPORT)
    // Only user space asks for the controller or the doorbell page of a PCI
    // function, through a system call. Neither it nor the other CPUs have
    // started yet, and the units are up. Without the registration PCI
    // functions get no message interrupts, which is no reason to stop the boot.
    status = Arm64ItsPciInitialize();
    if (status != OS_EOK) {
        WARNING("Arm64BoardInterruptInitialize: PCI functions get no ITS controllers: %u", status);
    }
#endif
    return OS_EOK;
}
