/**
 * Copyright 2018, Philip Meulengracht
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

#define __MODULE "MACH"
#define __TRACE

#include <assert.h>
#include <arch/io.h>
#include <arch/platform.h>
#include <arch/thread.h>
#include <arch/utils.h>
#include <machine.h>

// Include the private structure for PerCpu data
#include "components/cpu_private.h"
#include <component/ic.h>

// Optional features here are included, but might not
// actually be used
#include <acpiinterface.h>
#include <devicetree.h>

#include <utils/crc32.h>
#include <debug.h>
#include <dma/iommu.h>
#include <futex.h>
#include <handles/init.h>
#include <handles/set.h>
#include <hpet.h>
#include <scheduler.h>
#include <stdio.h>
#include <threading.h>
#include <userevent.h>

#include "memory/dma/iommu/boot-units.h"

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
#include <arch/output.h>
#include <log.h>
#endif

#if defined(VALI_ARM64_SMMU_SELFTEST)
#include "native.h"
#else
extern void SpawnBootstrapper(void);
#endif

static SystemMachine_t g_machine = {
    { 0 }, { 0 }, { 0 },                        // Strings
    { 0 }, SYSTEM_CPU_INIT, { 0 }, { 0 },              // BootInformation, Processor, MemorySpace, PhysicalMemory
    { 0 }, { { 0 } }, LIST_INIT, // GAMemory, Memory Map, SystemDomains
    NULL, 0, NULL,                                     // InterruptControllers
    SYSTEM_TIMERS_INIT,                                     // SystemTimers
    1, 1,
    1, 0, 0, 0 // Total Information
};
static SystemCpuCore_t g_bootCore = { 0 };

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

static void __DumpVBoot(
        _In_ struct VBoot* bootInformation)
{
    TRACE("Dumping VBOOT Information:");
    TRACE("---------------------------------------");
    TRACE("Magic:            0x%x",   bootInformation->Magic);
    TRACE("Version:          0x%x",   bootInformation->Version);
    TRACE("Firmware:         0x%x",   bootInformation->Firmware);
    TRACE("ConfigTableCount: 0x%x",   bootInformation->ConfigurationTableCount);
    TRACE("ConfigTable:      0x%llx", bootInformation->ConfigurationTable);
    TRACE("Kernel.Base       0x%llx", bootInformation->Kernel.Base);
    TRACE("Kernel.Length     0x%x",   bootInformation->Kernel.Length);
    TRACE("Ramdisk.Data      0x%llx", bootInformation->Ramdisk.Data);
    TRACE("Ramdisk.Length    0x%x",   bootInformation->Ramdisk.Length);
    TRACE("Phoenix.Base      0x%llx", bootInformation->Phoenix.Base);
    TRACE("Phoenix.Length    0x%llx", bootInformation->Phoenix.Length);
    TRACE("Video.FrameBuffer 0x%llx", bootInformation->Video.FrameBuffer);
    TRACE("Video.Mode        %ux%u, %u bits, pitch %u", bootInformation->Video.Width,
          bootInformation->Video.Height, bootInformation->Video.BitsPerPixel, bootInformation->Video.Pitch);
    TRACE("---------------------------------------");
}

_Noreturn void
InitializeMachine(
    _In_ struct VBoot* bootInformation)
{
    oserr_t oserr;

    // Initialize all our static memory systems and global variables
    LogInitialize();
    Crc32GenerateTable();
    FutexInitialize();

    // Boot information must be supplied
    TRACE("InitializeMachine(bootInformation=0x%x)", bootInformation);
    if (bootInformation == NULL) {
        for(;;) {
            ERROR("InitializeMachine bootInformation was NULL");
            ArchProcessorHalt();
        }
    }

    // Reject incompatible producers before the fixed-size copy reads fields
    // whose layout they may not supply. BIOS and UEFI share this version too.
    if (bootInformation->Magic != VBOOT_MAGIC || bootInformation->Version != VBOOT_VERSION) {
        for (;;) {
            ERROR("InitializeMachine received an incompatible VBoot contract");
            ArchProcessorHalt();
        }
    }

    __DumpVBoot(bootInformation);
    sprintf(&g_machine.Architecture[0], "Architecture: %s", ARCHITECTURE_NAME);
    sprintf(&g_machine.Author[0],       "Philip Meulengracht, Copyright 2011.");
    sprintf(&g_machine.Date[0],         "%s - %s", __DATE__, __TIME__);
    memcpy(&g_machine.BootInformation, bootInformation, sizeof(struct VBoot));

    // Initialize the processor structure and the underlying platform. This is called before any
    // memory is taken care of, which means VBoot environment where all physical memory is present.
    CpuInitializePlatform(&g_machine.Processor, &g_bootCore);

    // Initialize memory environment. This should enable and initialize all forms of memory management
    // and should leave the system ready to allocate memory at will. After this call Per-Core memory
    // should also be set up
    oserr = MachineMemoryInitialize(&g_machine, &g_bootCore);
    if (oserr != OS_EOK) {
        ERROR("Failed to initalize system memory system");
        ArchProcessorHalt();
    }

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    // RP1 UART0 is the only output in this build. Its address does not come
    // from the device tree, and CpuInitializePlatform has already published
    // it. Set the port up as soon as device memory can be mapped, and print
    // the lines stored so far. Then an error in device tree parsing or
    // platform discovery below reaches the port before the halt.
    // ArchDeviceTreeInitialize calls SerialPortInitialize again later. That
    // does nothing once the port is mapped, and tries again if it is not.
    // The console is a debug aid, so a failure here does not stop the boot.
    oserr = SerialPortInitialize();
    if (oserr == OS_EOK) {
        LogFlush();
    } else {
        WARNING("Cannot set up the RP1 UART0 console after memory setup: %u", oserr);
    }
#endif

    // Initialize firmware table access and let the architecture describe its
    // CPUs, interrupt controllers and timers before any of them are started.
#ifdef __OSCONFIG_ACPI_SUPPORT
    oserr = AcpiInitializeEarly();
    if (oserr != OS_EOK) {
#if defined(__aarch64__)
        // ARM's ACPI path has no legacy interrupt/timer discovery fallback.
        // A usable table manager is not enough to start devices. Stop before
        // SystemInterruptsInitialize can use an incomplete platform description.
        ERROR("Failed to discover the ARM64 ACPI platform: %u", oserr);
        for (;;) {
            ArchProcessorHalt();
        }
#else
        // Preserve the existing x86 UMA fallback. Its processor and legacy
        // interrupt/timer paths can continue without ACPI topology information.
        SetMachineUmaMode();
#endif
    }
#elif __OSCONFIG_DEVICETREE_SUPPORT
    // Full parsing follows memory initialization. The ARM memory port must
    // retain an identity mapping of this reserved DTB until parsing completes;
    // copying VBoot alone does not make a physical address dereferenceable.
    oserr = DeviceTreeParseFull(
        (const void*)g_machine.BootInformation.DeviceTree.PhysicalBase,
        g_machine.BootInformation.DeviceTree.Length
    );
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize the system from the device tree.");
        ArchProcessorHalt();
    }
#else
    SetMachineUmaMode();
#endif

    // Create the rest of the OS systems
    LogInitializeFull();
    oserr = InitializeHandles();
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize the handle subsystem.");
        ArchProcessorHalt();
    }

    oserr = HandleSetsInitialize();
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize the handle set subsystem.");
        ArchProcessorHalt();
    }

    // initialize the idle thread for this core
    ThreadingEnable(&g_bootCore);

    // initialize the interrupt subsystem
    oserr = SystemInterruptsInitialize();
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize platform message domain.");
        ArchProcessorHalt();
    }

    // Initialize all platform timers. Ok so why tho? Timers are a part of the kernel in
    // vali, as the only form for drivers. This is because the kernel relies on time-management
    // in some form, and thus to have performance atleast so-so we keep those drivers here. One could
    // argue we should move them out, but I haven't prioritized this.
#ifdef __OSCONFIG_ACPI_SUPPORT
    if (AcpiAvailable() == ACPI_AVAILABLE) {
        // There is no return code here because to be honest we don't really care
        // if the HPET is present or not. If it is, great, otherwise wow bad platform.
        HPETInitialize();
    }
#endif
    oserr = PlatformTimersInitialize();
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize timers for system.");
        ArchProcessorHalt();
    }

    // Spawn the time synchronizer after initiating the timer subsystem. This should run in a separate thread
    // as it will wait up to 1 second (worst-case) before being able to synchronize clock sources.
    oserr = SystemSynchronizeTimeSources();
    if (oserr != OS_EOK) {
        ERROR("Failed to spawn time sync thread: %u", oserr);
        ArchProcessorHalt();
    }

    // The handle janitor, which is simply just a thread waiting for handles to destroy, is only made this
    // way because of threads. Threads are like dirty teenagers refusing to take a bath, so we have to clean
    // them when they aren't active. So we clean them in a seperate thread, and as threads are handles, we
    // simply invest in a janitor to clean.
    oserr = InitializeHandleJanitor();
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize system janitor.");
        ArchProcessorHalt();
    }

    // Find the IOMMU units that firmware describes and decide which of them may
    // be started. This must happen before the ACPI device scan below, because
    // every PCI root gets its DMA answer during that scan, and a root behind a
    // unit that will be started gets a different answer. No unit is started here.
    ArchIommuDiscover();

    // Perform the full acpi initialization sequence. This should not be a part of the kernel
    // and should be a seperate driver module. We only need the table-parsing capability of ACPICA in
    // the kernel to discover system metrics/configuration, but the entire ACPICA initialization should
    // be out of the kernel.
    // TODO move this out of kernel some day
#ifdef __OSCONFIG_ACPI_SUPPORT
    if (AcpiAvailable() == ACPI_AVAILABLE) {
        AcpiInitialize();
        if (AcpiDevicesScan() != AE_OK) {
            ERROR("Failed to finalize the ACPI setup.");
            ArchProcessorHalt();
        }
    }
#endif

#ifdef __OSCONFIG_ENABLE_MULTIPROCESSORS
    CpuEnableMultiProcessorMode();
#endif

    // Initialize all userspace subsystems here
    UserEventInitialize();

#if defined(VALI_ARM64_SMMU_SELFTEST)
    // The native SMMUv3 boot test runs instead of userspace. It only queues
    // a kernel thread here, since its DMA calls need the scheduler running.
    oserr = ArmSMMUSelfTestStart();
    if (oserr != OS_EOK) {
        FATAL(FATAL_SCOPE_KERNEL, "SMMU-SELFTEST FAIL step=thread-create status=%u", oserr);
    }
#else
    // Start the IOMMU units that discovery added to the boot unit list. The
    // units start in a kernel thread beside early userspace, and the first
    // call that needs a started unit waits for it, so the bootstrapper is not
    // held back.
    DMAIOMMUBootUnitsStart();

    // Start the bootstrap module if present
    SpawnBootstrapper();
#endif

    // yield before going to assume new threads
    TRACE("End of initialization, yielding control");
    SchedulerEnable();
    ArchThreadYield();

    for (;;) {
        ArchProcessorIdle();
    }
}

oserr_t
AllocatePhysicalMemory(
    _In_  size_t     pageMask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    oserr_t status;

    status = SystemMemoryAllocate(&GetMachine()->PhysicalMemory, pageMask, pageCount, pages);
    if (status == OS_EOK) {
        GetMachine()->NumberOfFreeMemoryBlocks -= (size_t)pageCount;
    }
    return status;
}

void
FreePhysicalMemory(
    _In_ int              pageCount,
    _In_ const uintptr_t* pages)
{
    oserr_t status;
    size_t  freed = 0;

    status = SystemMemoryFree(&GetMachine()->PhysicalMemory, pageCount, pages);
    if (status != OS_EOK) {
        ERROR("FreePhysicalMemory received an invalid page list");
        assert(status == OS_EOK);
        return;
    }
    for (int i = 0; i < pageCount; i++) {
        if (pages[i] != 0) {
            freed++;
        }
    }
    GetMachine()->NumberOfFreeMemoryBlocks += freed;
}
