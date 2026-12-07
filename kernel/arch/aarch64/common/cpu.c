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

#include <arch/aarch64/arch.h>
#include <arch/utils.h>
#include <arch/interrupts.h>
#include <component/cpu.h>
#include <console.h>
#include <debug.h>
#include <os/osdefs.h>
#include <machine.h>
#include <os/types/query.h>
#include <string.h>

#include "../../../components/cpu_private.h"
#include "private.h"

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
#include "../devicetree/serial-console.h"
#endif

// Slots 0..15 implement the reserved TLS ABI. The logical ID is privileged
// per-CPU data and is independent of the user's TPIDR_EL0/x18 TLS anchor.
struct Arm64CpuLocal g_arm64CpuLocals[ARM64_CPU_COUNT];

// Scheduling can release the outgoing thread's last handle. The janitor may
// then reclaim its kernel stack on another CPU before exception dispatch has
// returned. Dispatch IRQs and kernel yields on storage owned by the CPU.
static unsigned char g_interruptStacks[ARM64_CPU_COUNT][ARM64_INTERRUPT_STACK_SIZE]
    __attribute__((aligned(ARM64_STACK_ALIGNMENT)));

_Static_assert(
    offsetof(struct Arm64CpuLocal, InterruptStackTop) == ARM64_LOCAL_INTERRUPT_STACK,
    "ARM64 vector dispatch stack offset");

void
Arm64InitializeLocal(
    _In_ unsigned int coreId)
{
    uintptr_t    anchor = (uintptr_t)&g_arm64CpuLocals[coreId];
    uint64_t     processorFeatures;
    uint64_t     instructionFeatures;
    uint64_t     control;
    unsigned int features = 0;

    g_arm64CpuLocals[coreId].Id = coreId;
    g_arm64CpuLocals[coreId].InterruptStackTop =
        (uintptr_t)&g_interruptStacks[coreId][sizeof(g_interruptStacks[coreId])];
    
    // TPIDR_EL1 holds our privileged per-core pointer, not user TLS. The "r"
    // operand uses a compiler-chosen 64-bit general register. ISB makes the
    // new register context visible before subsequent code uses the anchor;
    // the memory clobber prevents compiler reordering across its installation.
    __asm__ volatile("msr tpidr_el1, %0\nisb" :: "r"(anchor) : "memory");
    
    // MRS reads feature/control registers at EL1: user code cannot assume
    // access to these ID registers, so libc asks the kernel for capabilities.
    // "=r" captures each read in a 64-bit compiler-chosen general register.
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(processorFeatures));
    __asm__ volatile("mrs %0, id_aa64isar2_el1" : "=r"(instructionFeatures));
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(control));
    
    // ID_AA64PFR0_EL1.AdvSIMD[23:20] is a signed 4-bit field: 0 means
    // Advanced SIMD, 1 adds FP16, and 0xf means absent. Testing <8 accepts
    // nonnegative feature levels, rather than treating zero as unsupported.
    // CPACR_EL1.FPEN[21:20]=0b11 permits FP/SIMD at both EL0 and EL1. Hardware
    // support alone is insufficient: the OS must enable access/save state.
    if (((processorFeatures >> ARM64_PFR0_SIMD_SHIFT) & ARM64_FEATURE_FIELD_MASK) < ARM64_PFR0_SIMD_SIGN_BIT &&
        (control & ARM64_CPACR_FP_MASK) == ARM64_CPACR_FP_ENABLE) {
        features |= OSSYSTEMCPUFEATURE_NEON;
    }
    
    // ID_AA64ISAR2_EL1.MOPS[19:16]=1 advertises memory copy/set instructions;
    // zero means absent. Reject other encodings rather than assuming support.
    if (((instructionFeatures >> ARM64_ISAR2_MOPS_SHIFT) & ARM64_FEATURE_FIELD_MASK) == ARM64_ISAR2_MOPS_SUPPORTED) {
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
        // SCTLR_EL1.MSCEn[33]=1 permits CPY*/SET* execution at EL0. Preserve
        // unrelated MMU/cache/control bits, then synchronize the write with
        // ISB before publishing the capability. EL2/EL3 permissions must
        // already have been established by the handoff/firmware contract.
        control |= ARM64_SCTLR_MOPS_ENABLE;
        __asm__ volatile("msr sctlr_el1, %0\nisb" :: "r"(control) : "memory");
        features |= OSSYSTEMCPUFEATURE_MOPS;
    }
    
    // Publish only after this core's execution controls have been applied.
    atomic_store_explicit(&g_arm64CpuLocals[coreId].UserCpuFeatures,
        features, memory_order_release);
}

unsigned int
Arm64GetCpuFeatures(void)
{
    unsigned int         features = OSSYSTEMCPUFEATURE_NEON | OSSYSTEMCPUFEATURE_MOPS;
    size_t               coreCount = GetMachine()->NumberOfCores;
    size_t               coreId;
    enum Arm64CpuStartup startup;

    if (coreCount == 0 || coreCount > ARM64_CPU_COUNT) {
        return 0;
    }
    
    // A process caches its memcpy choice and can migrate. Intersect every
    // core that runs or may still run code, not just this CPU. A core still
    // in Waiting has not published yet, so its zero slot removes all features.
    // Cores that were never started, timed out or failed are skipped. None
    // of them will ever run user code (see enum Arm64CpuStartup). Acquire
    // pairs with each core's release publication. CPU hotplug is outside
    // this fixed-set ABI.
    for (coreId = 0; coreId < coreCount; coreId++) {
        startup = atomic_load_explicit(
            &g_arm64CpuLocals[coreId].Startup,
            memory_order_acquire
        );
        if (startup != Arm64CpuStartupWaiting && startup != Arm64CpuStartupJoined) {
            continue;
        }
        
        features &= atomic_load_explicit(
            &g_arm64CpuLocals[coreId].UserCpuFeatures,
            memory_order_acquire
        );
    }
    return features;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    struct Arm64CpuLocal* local;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(local));
    return local->Id;
}

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
/**
 * @brief Publishes the RP1 UART0 address of a VALI_RPI5_EARLY_SERIAL build.
 *
 * The address is fixed at build time and does not come from the device tree,
 * so the tree is not needed (NULL is passed). Publishing it this early lets
 * InitializeMachine set the port up right after memory setup, before the
 * device tree is parsed. Only the address is published here. The port is
 * mapped later, once memory can be mapped. ArchDeviceTreeInitialize
 * publishes the same address again.
 */
static void
__PublishEarlySerialPort(void)
{
    Arm64DeviceTreeConsole_t console;
    oserr_t                  status;

    status = Arm64DeviceTreeFindConsole(NULL, ARM64_UART_REGION_MINIMUM, &console);
    if (status != OS_EOK) {
        WARNING("__PublishEarlySerialPort: no RP1 UART0 console address: %u", status);
        return;
    }
    g_arm64Platform.Uart = console.Address;
    g_arm64Platform.UartLength = console.Length;
}
#endif

void
ArchPlatformInitialize(
    _In_ SystemCpu_t*     cpu,
    _In_ SystemCpuCore_t* core)
{
    uint64_t affinity;

    // MPIDR supplies the core's firmware affinity, MIDR its model/revision,
    // and CNTFRQ the common physical-counter frequency in ticks per second.
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(cpu->PlatformData.Midr));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cpu->PlatformData.CounterFrequency));
    
    core->Id = 0;
    core->PlatformData.Affinity = affinity & ARM64_MPIDR_AFFINITY_MASK;
    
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
    if (VideoSetBootFramebuffer(&GetMachine()->BootInformation.Video, VideoGetTerminal()) != OS_EOK) {
        TRACE("ArchPlatformInitialize: no boot framebuffer");
    }

#if defined(__OSCONFIG_RPI5_EARLY_SERIAL)
    __PublishEarlySerialPort();
#endif
}

void
SetMachineUmaMode(void)
{
    GetMachine()->NumberOfCores = GetMachine()->Processor.NumberOfCores;
    GetMachine()->NumberOfActiveCores = 1;
}

void
ArchProcessorIdle(void)
{
    // The initial idle context inherits the loader's interrupt masking.
    // Every idle entry must allow timer and IPI wakeups before sleeping.
    __asm__ volatile("msr daifclr, %0\nwfi" :: "i"(ARM64_DAIF_IRQ) : "memory");
}

void
ArchProcessorHalt(void)
{
    // Mask Debug, SError, IRQ and FIQ before entering the permanent wait loop.
    __asm__ volatile("msr daifset, %0" :: "i"(ARM64_DAIF_ALL) : "memory");
    for (;;) {
        __asm__ volatile("wfe" ::: "memory");
    }
}

void
CpuFlushInstructionCache(
    _In_ void*  start,
    _In_ size_t length)
{
    uint64_t  ctr;
    uintptr_t address;
    uintptr_t end = (uintptr_t)start + length;
    size_t    dataLine;
    size_t    instructionLine;

    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    
    // CTR.DminLine[19:16] and IminLine[3:0] encode log2(words per cache line).
    // Clean changed data to the point of unification before invalidating the
    // instruction cache, so instruction fetches see the newly written bytes.
    dataLine = ARM64_CACHE_WORD_SIZE << ((ctr >> ARM64_CTR_DATA_SHIFT) & ARM64_FEATURE_FIELD_MASK);
    instructionLine = ARM64_CACHE_WORD_SIZE << (ctr & ARM64_FEATURE_FIELD_MASK);
    
    for (address = (uintptr_t)start & ~(dataLine - 1); address < end; address += dataLine) {
        __asm__ volatile("dc cvau, %0" :: "r"(address) : "memory");
    }
    
    __asm__ volatile("dsb ish" ::: "memory");
    
    for (address = (uintptr_t)start & ~(instructionLine - 1); address < end; address += instructionLine) {
        __asm__ volatile("ic ivau, %0" :: "r"(address) : "memory");
    }
    
    __asm__ volatile("dsb ish\nisb" ::: "memory");
}

void
CpuInvalidateMemoryCache(
    _In_ void*  start,
    _In_ size_t length)
{
    // This kernel interface is used for translation shootdowns, including
    // mappings that are already absent. Do not dereference or DC-maintain them.
    (void)start;
    (void)length;
    
    __asm__ volatile("dsb ishst\ntlbi vmalle1is\ndsb ish\nisb" ::: "memory");
}

size_t
CpuDataCacheLineSize(void)
{
    uint64_t ctr;

    // CTR.DminLine is the smallest data line of any cache in the system, so
    // stepping by it never skips a line in a larger cache.
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return ARM64_CACHE_WORD_SIZE << ((ctr >> ARM64_CTR_DATA_SHIFT) & ARM64_FEATURE_FIELD_MASK);
}

enum __DataCacheOperation {
    __DataCacheClean,
    __DataCacheInvalidate,
    __DataCacheCleanInvalidate
};

/**
 * @brief Apply one cache operation to every line touching a block of RAM.
 *
 * The "to point of coherency" forms are used because that is where devices
 * read and write memory. One loop serves all three operations so they cannot
 * differ in how they round to whole lines.
 *
 * The DC instructions take a virtual address. The loop steps through the
 * physical lines, and Arm64RamKernelAddress gives the kernel address of each
 * one. Every address space links the boot identity window, which holds all
 * RAM at its physical address, so no mapping is needed.
 */
static void
__MaintainDataCache(
    _In_ uintptr_t                 physical,
    _In_ size_t                    length,
    _In_ enum __DataCacheOperation operation)
{
    size_t    line;
    uintptr_t address;
    uintptr_t virtual;
    uintptr_t end = physical + length;

    if (length == 0) {
        return;
    }

    line = CpuDataCacheLineSize();
    for (address = physical & ~(line - 1); address < end; address += line) {
        virtual = Arm64RamKernelAddress(address);
        switch (operation) {
            case __DataCacheClean:
                __asm__ volatile("dc cvac, %0" :: "r"(virtual) : "memory");
                break;
            case __DataCacheInvalidate:
                __asm__ volatile("dc ivac, %0" :: "r"(virtual) : "memory");
                break;
            default:
                __asm__ volatile("dc civac, %0" :: "r"(virtual) : "memory");
                break;
        }
    }

    // Wait for every line to finish before a device is told to use the memory,
    // or before the CPU reads what a device wrote.
    __asm__ volatile("dsb sy" ::: "memory");
}

void
CpuDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __MaintainDataCache(physical, length, __DataCacheClean);
}

void
CpuDataCacheInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __MaintainDataCache(physical, length, __DataCacheInvalidate);
}

void
CpuDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __MaintainDataCache(physical, length, __DataCacheCleanInvalidate);
}
