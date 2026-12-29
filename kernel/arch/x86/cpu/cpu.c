/**
 * Copyright 2011, Philip Meulengracht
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
 *
 * x86 Cpu Information Header
 * - Contains some definitions and structures for helping around
 *   in the sub-layer system
 */
#define __MODULE "CCPU"

#include <arch/platform.h>
#include <arch/cpu.h>
#include <arch/cache.h>
#include <x86/layout.h>
#include <arch/irqstate.h>
#include <arch/x86/arch.h>
#include <debug.h>
#include <machine.h>
#include <string.h>
#include <x86/cpu.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define __get_cpuid(Function, Registers) __cpuid(Registers, Function);
#define __get_cpuid_subleaf(Function, Subleaf, Registers) __cpuidex(Registers, Function, Subleaf);
#else
#include <cpuid.h>
#define __get_cpuid(Function, Registers) __cpuid(Function, (Registers)[0], (Registers)[1], (Registers)[2], (Registers)[3]);
#define __get_cpuid_subleaf(Function, Subleaf, Registers) __cpuid_count(Function, Subleaf, (Registers)[0], (Registers)[1], (Registers)[2], (Registers)[3]);
#endif

// CR4.SMEP. The CPU faults when it is set on a CPU without the feature.
#define __CR4_SMEP (1U << 20)

// CR4.SMAP makes the CPU refuse accesses of the kernel to the pages of a program. CR4.PKE turns
// on protection keys, which can refuse accesses to single pages of a program.
#define __CR4_SMAP (1U << 21)
#define __CR4_PKE  (1U << 22)

// CPUID leaf 7 lists newer features. Its subleaf 0 has SMEP.
#define __CPUID_LEAF_FEATURES7 7

// The first CPU family of AMD with Zen cores.
#define __AMD_FAMILY_ZEN 0x17U

extern void __hlt(void);
extern void __sti_hlt(void);
extern size_t CpuReadControlRegister4(void);
extern void   CpuWriteControlRegister4(size_t);
extern void CpuEnableSse(void);
extern void CpuEnableGpe(void);
extern void CpuEnableFpu(void);
extern void CpuEnableWriteProtect(void);
extern void _rdmsr(size_t reg, uint64_t* value);
extern void _wrmsr(size_t reg, uint64_t* value);

unsigned int
ArchProcessorGetFeatures(void)
{
    return 0;
}

void
ArchPlatformSetUmaMode(void)
{
    // Determine the state of the pc. 
    // Are MP tables present?
    // Do we need to use the PIC instead of the APIC?
    
    WARNING("ArchPlatformSetUmaMode::end for now");
    for(;;);
}

oserr_t
CpuInitializeFeatures(void)
{
    oserr_t oserr;

    // UEFI and the trampoline of the other cores turn this on already. The first core of a
    // BIOS boot starts without it, and could write to read-only pages.
    CpuEnableWriteProtect();

    // Can we use global pages? We will use this for kernel mappings
    // to speed up refill performance
    if (CpuHasFeatures(0, CPUID_FEAT_EDX_PGE) == OS_EOK) {
        CpuEnableGpe();
    }

	// Can we enable FPU?
	if (CpuHasFeatures(0, CPUID_FEAT_EDX_FPU) == OS_EOK) {
		CpuEnableFpu();
	}

	// Can we enable SSE?
	if (CpuHasFeatures(0, CPUID_FEAT_EDX_SSE) == OS_EOK) {
		CpuEnableSse();
	}
    
    // Set the core up for the method that saves these registers at a thread switch.
    oserr = X86ExtendedStateEnable();

#ifdef __amd64__
    // In 64 bit mode we want to set the GS-base for the OS. The reason
    // we fill the kernel GS base with the user-one is that we start in kernel mode
    // and don't want the user-one swapped in untill later
    uint64_t userGsBase = MEMORY_SEGMENT_GS_USER_BASE;
    uint64_t kernGsBase = MEMORY_LOCATION_TLS_START;
    CpuWriteModelRegister(CPU_MSR_KERNEL_GS_BASE, &userGsBase);
    CpuWriteModelRegister(CPU_MSR_GS_BASE, &kernGsBase);
#endif
    return oserr;
}

// Sets or clears SMEP on the calling core, and returns whether it is on. The core asks its own
// CPUID, as the record of the machine is the one of the boot core.
static bool
__SetSmep(void)
{
    uint32_t cpuRegisters[4] = { 0 };
    bool     hasSmep = false;

    // No register write changes these two answers. So it does no harm when the compiler
    // joins one of the reads with an earlier read of the same leaf on this core.
    __get_cpuid(0, cpuRegisters);
    if (cpuRegisters[0] >= __CPUID_LEAF_FEATURES7) {
        __get_cpuid_subleaf(__CPUID_LEAF_FEATURES7, 0, cpuRegisters);
        hasSmep = (cpuRegisters[1] & CPUID_FEAT7_EBX_SMEP) != 0;
    }

    // Firmware may have left the bit set, so it is written in both cases.
    if (hasSmep) {
        CpuWriteControlRegister4(CpuReadControlRegister4() | (size_t)__CR4_SMEP);
    } else {
        CpuWriteControlRegister4(CpuReadControlRegister4() & ~((size_t)__CR4_SMEP));
    }
    return hasSmep;
}

// Turns SMAP and protection keys off on the calling core, and returns the bits of CR4 that were
// on. The kernel uses neither yet, and firmware may have left them on. A copy from or to a
// program would then get a page fault on a good page. Stage 10 of
// docs/x86-no-execute-design.md turns SMAP on by itself.
static size_t
__ClearUnusedProtections(void)
{
    size_t value = CpuReadControlRegister4();
    size_t unused = value & (size_t)(__CR4_SMAP | __CR4_PKE);

    // A CPU without the features has both bits clear, and they stay clear.
    if (unused != 0) {
        CpuWriteControlRegister4(value & ~unused);
    }
    return unused;
}

void
CpuSmepInitialize(void)
{
    size_t unused = __ClearUnusedProtections();

    if (unused != 0) {
        WARNING("CpuSmepInitialize: firmware left SMAP or protection keys on, CR4 bits 0x%" PRIxIN " are now off",
                unused);
    }

    if (__SetSmep()) {
        GetMachine()->Processor.PlatformData.Flags |= X86_CPU_FLAG_SMEP;
        DEBUG("CpuSmepInitialize: SMEP is on, the kernel cannot run the pages of a program");
    } else {
        GetMachine()->Processor.PlatformData.Flags &= ~X86_CPU_FLAG_SMEP;
        DEBUG("CpuSmepInitialize: SMEP is off, the CPU does not have it");
    }
}

oserr_t
CpuSmepEnable(void)
{
    bool isOn = __SetSmep();
    bool isOnBootCore = (GetMachine()->Processor.PlatformData.Flags & X86_CPU_FLAG_SMEP) != 0;

    // The boot core has logged it when firmware left one of them on.
    (void)__ClearUnusedProtections();

    if (isOnBootCore && !isOn) {
        ERROR("CpuSmepEnable: core %" PRIuIN " has no SMEP, but the boot core has it", ArchProcessorCoreId());
        return OS_ENOTSUPPORTED;
    }

    if (isOn && !isOnBootCore) {
        WARNING("CpuSmepEnable: core %" PRIuIN " has SMEP on, but the boot core does not have it",
                ArchProcessorCoreId());
    }
    return OS_EOK;
}

oserr_t
CpuHasFeatures(
        _In_ unsigned int ecx,
        _In_ unsigned int edx)
{
	// Check ECX features @todo multiple cpus
	if (ecx != 0) {
		if ((GetMachine()->Processor.PlatformData.EcxFeatures & ecx) != ecx) {
			return OS_EUNKNOWN;
		}
	}

	// Check EDX features @todo multiple cpus
	if (edx != 0) {
		if ((GetMachine()->Processor.PlatformData.EdxFeatures & edx) != edx) {
			return OS_EUNKNOWN;
		}
	}
	return OS_EOK;
}

int
CpuIsAmdZen(void)
{
    const char* vendor = GetMachine()->Processor.Vendor;
    uint32_t    cpuRegisters[4] = { 0 };
    uint32_t    family;

    if (!strncmp(vendor, CPUID_VENDOR_HYGON, 12)) {
        return 1;
    }

    if (strncmp(vendor, CPUID_VENDOR_AMD, 12) != 0) {
        return 0;
    }

    // The family is in EAX of leaf 1. The base family (bits 11:8) ends at 0xF. A CPU
    // with that value adds the extended family (bits 27:20) to it.
    __get_cpuid(1, cpuRegisters);
    family = (cpuRegisters[0] >> 8) & 0xF;
    if (family == 0xF) {
        family += (cpuRegisters[0] >> 20) & 0xFF;
    }
    return family >= __AMD_FAMILY_ZEN;
}

void
ArchProcessorIdle(void)
{
	// Interrupts must come on with the halt itself. An interrupt taken between
	// an earlier STI and the HLT would leave the core halted after it.
	__sti_hlt();
}

void
ArchProcessorHalt(void)
{
	ArchIrqStateDisable();
	__hlt();
}

// PCI devices on x86 see the CPU caches, so their contexts are coherent and
// the cache operations below have nothing to do.
size_t
ArchDataCacheLineSize(void)
{
    return GetMachine()->Processor.PlatformData.CacheLineSize;
}

void
ArchDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    _CRT_UNUSED(physical);
    _CRT_UNUSED(length);
}

void
ArchDataCacheInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    _CRT_UNUSED(physical);
    _CRT_UNUSED(length);
}

void
ArchDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    _CRT_UNUSED(physical);
    _CRT_UNUSED(length);
}

void CpuReadModelRegister(uint32_t registerIndex, uint64_t* pointerToValue)
{
    if (CpuHasFeatures(0, CPUID_FEAT_EDX_MSR) == OS_EOK) {
        _rdmsr(registerIndex, pointerToValue);
    }
    else {
        ERROR("[read_msr] MSR is not supported on this cpu: %u", registerIndex);
    }
}

void CpuWriteModelRegister(uint32_t registerIndex, uint64_t* pointerToValue)
{
    if (CpuHasFeatures(0, CPUID_FEAT_EDX_MSR) == OS_EOK) {
        _wrmsr(registerIndex, pointerToValue);
    }
    else {
        ERROR("[write_msr] MSR is not supported on this cpu: %u", registerIndex);
    }
}
