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

#define __MODULE "ACPI-ARM64"

#include <arm64/board.h>

void
Arm64BoardEarlyInitialize(void)
{
    // Generic ACPI boards discover their console later from SPCR.
}

#if defined(__OSCONFIG_ACPI_SUPPORT)

#include <arch/acpi.h>
#include <arch/output.h>
#include <arm64/acpi.h>
#include <arm64/gic-ids.h>
#include <arm64/platform.h>
#include <component/cpu.h>
#include <component/ic.h>
#include <debug.h>
#include <log.h>
#include <machine.h>

static void
__InitializeConsole(void)
{
    struct Arm64Platform console = {0};
    oserr_t              status;

    status = Arm64AcpiReadConsole(&console);
    if (status != OS_EOK) {
        return;
    }

    // Map at least the registers the console backend uses.
    g_arm64Platform.Uart = console.Uart;
    g_arm64Platform.UartKind = console.UartKind;
    g_arm64Platform.UartLength = console.UartLength;

    status = SerialPortInitialize();
    if (status != OS_EOK) {
        g_arm64Platform.Uart = 0;
        g_arm64Platform.UartLength = 0;
        g_arm64Platform.UartKind = Arm64UartPl011;
        WARNING("Cannot set up SPCR console: %u", status);
        return;
    }

    // The log stored every message since boot, because ACPI only now told us
    // where the UART is. Print them now.
    LogFlush();
    DEBUG("SPCR %s console at 0x%llx", console.UartKind == Arm64UartGeni ? "Qualcomm GENI" : "PL011",
        (unsigned long long)console.Uart);
}

// The console was set up from SPCR before the other tables were read, and
// the table readers do not fill in the console fields. Copy all of them from
// the published platform into the new description, so publishing it does not
// lose the console. A new console field belongs here too.
static void
__KeepConsole(
    _InOut_ struct Arm64Platform* platform)
{
    platform->Uart = g_arm64Platform.Uart;
    platform->UartLength = g_arm64Platform.UartLength;
    platform->UartKind = g_arm64Platform.UartKind;
}

static void
__PublishCores(
    _In_ const struct Arm64AcpiPlatformDescription* description)
{
    PlatformCpuCoreBlock_t* core;
    unsigned int            logicalId = 1;

    // Logical core 0 is the CPU running this boot code, with per-CPU storage
    // and scheduler state already active. Because neither table order nor ACPI
    // IDs identify the boot CPU, BootIndex matches it by its hardware CPU ID
    // (affinity). Every other enabled CPU is registered in table order starting
    // at logical ID 1 with no gaps.
    GetMachine()->Processor.NumberOfCores = description->Count;

    for (unsigned int i = 0; i < description->Count; i++) {
        if (i == description->BootIndex) {
            core = CpuCorePlatformBlock(GetMachine()->Processor.Cores);
        } else {
            CpuCoreRegister(&GetMachine()->Processor, logicalId, CpuStateShutdown, 0);
            core = CpuCorePlatformBlock(GetProcessorCore(logicalId));
            logicalId++;
        }
        core->Affinity = description->Cpus[i].Affinity;
        core->Gic.RedistributorPhysical = description->Cpus[i].Redistributor;
        core->ReleaseAddress = 0;
        core->EnableMethod = ARM64_CPU_ENABLE_PSCI;
    }

    // Assume all CPUs have equal access time to all RAM for now. We do not
    // parse the SRAT table (which maps which memory sits closest to which CPU),
    // and we do not support adding or removing CPUs at runtime.
    SetMachineUmaMode();
}

oserr_t
ArchAcpiInitialize(void)
{
    struct Arm64AcpiPlatformDescription description = {0};
    oserr_t                             status;

    // Start the serial console from the SPCR (Serial Port Console Redirection)
    // table first. It needs none of the FADT, MADT, or GTDT tables, so errors
    // from reading those later still appear on the console.
    __InitializeConsole();

    status = Arm64AcpiReadPlatform(&description);
    if (status != OS_EOK) {
        return status;
    }

    // A missing IORT is fine on platforms without an SMMU or ITS. Initialize it
    // before registering CPUs so every later DMA and interrupt lookup sees the
    // same frozen catalogue or the same error for the rest of boot.
    status = Arm64AcpiInitializeIort();
    if (status != OS_EOK && status != OS_ENOENT) {
        WARNING("ARM64 IORT discovery unavailable: %u", status);
    }

    // Required tables are parsed now. Register the interrupt
    // controller before creating CPU records so a failure here never leaves
    // CPUs registered without an interrupt controller. CpuCoreRegister asserts
    // internally on allocation failure and halts boot rather than returning an
    // error.
    status = CreateInterruptController(
        description.GicId,
        0,
        ARM64_GIC_LINE_COUNT,
        description.Platform.Gic.Distributor
    );
    if (status != OS_EOK) {
        Arm64AcpiReleaseDescription(&description, 0);
        return status;
    }

    __KeepConsole(&description.Platform);
    g_arm64Platform = description.Platform;
    __PublishCores(&description);

    Arm64AcpiReleaseDescription(&description, 1);
    DEBUG("ARM64 ACPI platform: %u CPUs, GIC interface v%u, timer PPI %u, PSCI %u",
        description.Count, description.Platform.Gic.Version, description.Platform.TimerInterrupt, description.Platform.PsciConduit);
    return OS_EOK;
}

oserr_t
ArchAcpiSearchRootPointer(
    _Out_ uint64_t* physicalOut)
{
    // Arm firmware only passes the RSDP through the UEFI configuration
    // table. There is no BIOS area to search, and reading low physical
    // addresses here could touch device registers or memory that isn't there.
    (void)physicalOut;
    return OS_ENOENT;
}

#endif
