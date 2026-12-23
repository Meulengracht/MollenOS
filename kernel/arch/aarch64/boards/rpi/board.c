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

#include <arch/utils.h>
#include <arm64/devicetree.h>
#include <arm64/gic-ids.h>
#include <arm64/platform.h>
#include <component/cpu.h>
#include <component/ic.h>
#include <debug.h>
#include <machine.h>
#include "device-pool.h"
#include "early-serial.h"
#include "power.h"

static void
__PublishCores(
    _In_ const struct Arm64DeviceTreePlatformDescription* description)
{
    unsigned int            coreId = 1;
    unsigned int            index;
    PlatformCpuCoreBlock_t* core;

    // Keep the already constructed primary at zero. Full affinity values
    // remain in the platform blocks for PSCI/spin-table use.
    GetMachine()->Processor.NumberOfCores = description->Count;
    for (index = 0; index < description->Count; index++) {
        if (index == description->BootIndex) {
            core = CpuCorePlatformBlock(GetMachine()->Processor.Cores);
        } else {
            CpuCoreRegister(&GetMachine()->Processor, coreId, CpuStateShutdown, 0);
            core = CpuCorePlatformBlock(GetProcessorCore(coreId));
            coreId++;
        }

        core->Affinity = description->Cpus[index].Affinity;
        core->ReleaseAddress = description->Cpus[index].ReleaseAddress;
        core->EnableMethod = description->Cpus[index].EnableMethod;
    }
}

oserr_t
ArchDeviceTreeInitialize(
    _In_ const DeviceTree_t* tree)
{
    struct Arm64DeviceTreePlatformDescription description = {0};
    PlatformCpuCoreBlock_t*                   bootCore;
    oserr_t                                   status;

    bootCore = CpuCorePlatformBlock(GetMachine()->Processor.Cores);
    if (bootCore == NULL) {
        return OS_EINVALPARAMS;
    }

    status = Arm64DeviceTreeReadPlatform(tree, bootCore->Affinity, &description);
    if (status != OS_EOK) {
        return status;
    }

    // Validation is complete. Publish register resources before later mapping
    // helpers use them, and assign kernel CPU IDs with the boot CPU kept at zero.
    // Publishing secondary descriptions does not start those CPUs yet.
    g_arm64Platform = description.Platform;
    __PublishCores(&description);
    SetMachineUmaMode();

    RpiInitializeConsole(&description.Platform);

    // The device pool was chosen before logging was up.
    RpiDevicePoolReport();

    // Find and map the watchdog that resets the Raspberry Pi 4, while memory
    // can still be mapped. The power system call runs when the other cores
    // are halted and may hold the locks a mapping needs. A tree without it is
    // fine, the reset then uses PSCI or is not supported.
    status = RpiPowerInitialize(tree);
    if (status != OS_EOK && status != OS_ENOENT) {
        WARNING("ArchDeviceTreeInitialize: power management block unavailable: %u", status);
    }

    // Register the GIC with the shared kernel controller list, using its device
    // tree phandle as the ID and its physical distributor address as the base.
    return CreateInterruptController(
        description.GicPhandle,
        0,
        ARM64_GIC_LINE_COUNT,
        description.Platform.Gic.Distributor
    );
}
