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
 * The power system call (SystemPower). Turns the machine off or resets it.
 * It is the last step of a shutdown (docs/system-shutdown-design.md). The
 * caller has already flushed and stopped everything that needs it. The kernel
 * stops the other cores, turns address translation off on the IOMMU units that
 * need it, and asks the platform hook to act.
 */

#define __MODULE "SCIF"

#include <arch/platform.h>
#include <arch/cpu.h>
#include <capabilities.h>
#include <component/cpu.h>
#include <debug.h>
#include <dma/iommu.h>
#include <log.h>
#include <memoryspace.h>
#include <threading.h>

// How long the call waits for the other cores to halt before it goes on.
#define __HALT_WAIT_MS 100

static const char*
__KindName(
    _In_ enum OSSystemPowerKind kind)
{
    return kind == OSSYSTEMPOWER_OFF ? "power-off" : "reboot";
}

oserr_t
ScSystemPower(
    _In_ enum OSSystemPowerKind kind)
{
    Thread_t* thread;
    oserr_t   oserr;
    int       halting;

    if (kind != OSSYSTEMPOWER_OFF && kind != OSSYSTEMPOWER_REBOOT) {
        return OS_EINVALPARAMS;
    }

    // CapabilityVerify logs the missing capability.
    oserr = CapabilityVerify(CAPABILITY_POWER_CONTROL);
    if (oserr != OS_EOK) {
        WARNING("ScSystemPower: the %s asked by memory space %u was refused: %u",
                __KindName(kind), GetCurrentMemorySpaceHandle(), oserr);
        return oserr;
    }

    thread = ThreadCurrentForCore(ArchProcessorCoreId());
    DEBUG("ScSystemPower: %s asked by thread %s (%u) of memory space %u", __KindName(kind),
          ThreadName(thread), ThreadHandle(thread), GetCurrentMemorySpaceHandle());

    // Stop the other cores first, so nothing runs on them while the
    // platform turns the machine off or resets it.
    halting = ProcessorHaltOthers();
    oserr = ProcessorWaitForOthersHalted(__HALT_WAIT_MS);
    if (oserr != OS_EOK) {
        WARNING("ScSystemPower: not every core halted within %u ms, going on", __HALT_WAIT_MS);
    }
    DEBUG("ScSystemPower: %i other core(s) asked to halt, calling the platform", halting);

    // The halted cores may hold the log lock. Panic mode prints without
    // waiting for it, and prints what has not been printed yet.
    LogEnterPanicMode();

    // An IOMMU unit refuses every device access that the kernel did not map.
    // Firmware that runs after a reset does not expect that, so translation is
    // turned off first. The other cores are halted by now, so no call for a unit
    // runs on another core at the same time. A failure is logged, and the power
    // call goes on.
    DMAIOMMUBootUnitsStop();

    oserr = ArchPlatformPower(kind);
    ERROR("ScSystemPower: the platform could not do the %s: %u, halting", __KindName(kind), oserr);
    for (;;) {
        ArchProcessorHalt();
    }
}
