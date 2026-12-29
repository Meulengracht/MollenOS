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

#include <arch/platform.h>
#include <arch/console.h>
#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <arm64/board.h>
#include <arm64/cpu.h>
#include <arm64/platform.h>
#include <component/cpu.h>
#include <console.h>
#include <debug.h>
#include <machine.h>
#include <os/osdefs.h>
#include <string.h>

void
ArchPlatformInitialize(
    _In_ SystemCpu_t*     cpu,
    _In_ SystemCpuCore_t* core)
{
    ArchCpuCoreBlock_t* coreBlock;
    uint64_t                affinity;

    // MPIDR supplies the core's firmware affinity, MIDR its model/revision,
    // and CNTFRQ the common physical-counter frequency in ticks per second.
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(cpu->PlatformData.Midr));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cpu->PlatformData.CounterFrequency));

    CpuCoreSetId(core, 0);
    coreBlock = CpuCorePlatformBlock(core);
    if (coreBlock != NULL) {
        coreBlock->Affinity = affinity & ARM64_MPIDR_AFFINITY_MASK;
    } else {
        ERROR("ArchPlatformInitialize: missing core platform block");
    }

    memcpy(cpu->Vendor, "Arm", sizeof("Arm"));
    memcpy(cpu->Brand, "ARMv8-A", sizeof("ARMv8-A"));

    g_arm64CpuLocals[0].Reserved[0] = (uintptr_t)core;

    // The boot CPU is already running kernel code, and entry.S has published
    // its features. It must always take part in the feature intersection.
    atomic_store_explicit(
        &g_arm64CpuLocals[0].Startup,
        Arm64CpuStartupJoined,
        memory_order_release
    );

    // Describe the loader's boot framebuffer, if there is one, so the syslog
    // service can draw the kernel log on it. The kernel itself never draws.
    // Native RPi boot passes no framebuffer, so nothing changes there.
    if (VideoSetBootFramebuffer(&GetMachine()->BootInformation.Video, ArchConsoleGetTerminal()) != OS_EOK) {
        TRACE("ArchPlatformInitialize: no boot framebuffer");
    }

    Arm64BoardEarlyInitialize();
}
