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
 * System interrupt initialization entry point.
 */

#include <arch/interrupts.h>
#include <arch/utils.h>
#include <component/cpu.h>
#include <debug.h>
#include <interrupts/interrupts.h>
#include <interrupts_core/core.h>

oserr_t
SystemInterruptsInitialize(void)
{
    oserr_t oserr;

    TRACE("SystemInterruptsInitialize()");

    // This also builds the interrupt table. It must come first, as
    // InitializeInterruptHandlers reserves software interrupts in that table.
    oserr = InitializeFastInterruptTable();
    if (oserr != OS_EOK) {
        ERROR("SystemInterruptsInitialize: InitializeFastInterruptTable failed: %u", oserr);
        ArchProcessorHalt();
    }
    InitializeInterruptHandlers();

    // Allow the architecture to initialize platform-specific interrupts and
    // register any platform message controller.
    oserr = ArchInterruptInitialize();
    if (oserr != OS_EOK) {
        ERROR("SystemInterruptsInitialize: ArchInterruptInitialize failed: %u", oserr);
        ArchProcessorHalt();
    }
    return oserr;
}
