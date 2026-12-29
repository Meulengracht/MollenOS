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
 * x86 Early Platform Initialization
 * - Reads CPU vendor, brand, features, and initial core ID from CPUID.
 * - Initializes the boot core GDT, IDT, PIC, boot output, SMBIOS, and CPU state.
 */
#define __MODULE "CCPU"

#include <arch/platform.h>
#include <x86/layout.h>
#include <arch/x86/arch.h>
#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include <string.h>
#include <x86/cpu.h>
#include <x86/gdt.h>
#include <x86/idt.h>
#include <x86/pic.h>
#include <x86/smbios.h>
#include <x86/vbe.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define __get_cpuid(Function, Registers) __cpuid(Registers, Function);
#define __get_cpuid_subleaf(Function, Subleaf, Registers) __cpuidex(Registers, Function, Subleaf);
#else
#include <cpuid.h>
#define __get_cpuid(Function, Registers) __cpuid(Function, (Registers)[0], (Registers)[1], (Registers)[2], (Registers)[3]);
#define __get_cpuid_subleaf(Function, Subleaf, Registers) __cpuid_count(Function, Subleaf, (Registers)[0], (Registers)[1], (Registers)[2], (Registers)[3]);
#endif
#define isspace(c) (((c) >= 0x09 && (c) <= 0x0D) || ((c) == 0x20))

/* TrimWhitespaces
 * Trims leading and trailing whitespaces in-place on the given string. This is neccessary
 * because of how x86 cpu's store their brand string (with middle alignment?)..*/
static char*
TrimWhitespaces(char *str)
{
    char *end;

    // Trim leading space
    while (isspace((unsigned char)*str)) str++;
    if(*str == 0) {
        return str; // All spaces?
    }

    // Trim trailing space
    end = str + strlen(str) - 1;
    while (end > str && isspace((unsigned char)*end)) end--;

    // Write new null terminator
    *(end + 1) = 0;
    return str;
}

static void
__ExtractCoreTopology(
    _In_  void* Brand,
    _Out_ int*  CoreBits,
    _Out_ int*  LogicalBits)
{
    uint32_t cpuRegisters[4] = {0 };

    if (!strncmp(Brand, CPUID_VENDOR_OLDAMD, 12) ||
        !strncmp(Brand, CPUID_VENDOR_AMD, 12)) {
        __get_cpuid(0x80000008, cpuRegisters);
    } else if (!strncmp(Brand, CPUID_VENDOR_INTEL, 12)) {
        __get_cpuid(0xB, cpuRegisters);
        *LogicalBits = 0;
    }
    // https://wiki.osdev.org/Detecting_CPU_Topology_(80x86)
}

void
ArchPlatformInitialize(
    _In_ SystemCpu_t*     cpu,
    _In_ SystemCpuCore_t* core)
{
    uint32_t cpuRegisters[4]    = { 0 };
    char     temporaryBrand[64] = { 0 };
    char*    brandPointer = &temporaryBrand[0];
    uuid_t   coreId = 0;

    __get_cpuid(0, cpuRegisters);

    // Set default id of the primary core
    CpuCoreSetId(core, coreId);

    //logical_CPU_number_within_core = APIC_ID & ( (1 << logical_CPU_bits) -1)
    //core_number_within_chip = (APIC_ID >> logical_CPU_bits) & ( (1 << core_bits) -1)
    //chip_ID = APIC_ID & ~( (1 << (logical_CPU_bits+core_bits) ) -1)

    // Store cpu-id level and store the cpu vendor
    cpu->PlatformData.MaxLevel = cpuRegisters[0];
    memcpy(&cpu->Vendor[0], &cpuRegisters[1], 4);
    memcpy(&cpu->Vendor[4], &cpuRegisters[3], 4);
    memcpy(&cpu->Vendor[8], &cpuRegisters[2], 4);

    // Does it support retrieving features?
    if (cpu->PlatformData.MaxLevel >= 1) {
        __get_cpuid(1, cpuRegisters);
        cpu->PlatformData.EcxFeatures = cpuRegisters[2];
        cpu->PlatformData.EdxFeatures = cpuRegisters[3];

        if (cpuRegisters[3] & CPUID_FEAT_EDX_HTT) {
            cpu->NumberOfCores = (int)((cpuRegisters[1] >> 16) & 0xFF);
            coreId             = (cpuRegisters[1] >> 24) & 0xFF;
            CpuCoreSetId(core, coreId);
        }

        if (cpuRegisters[3] & CPUID_FEAT_EDX_CLF) {
            // Line size is ((EBX >> 8) & 0xff) * 8
            cpu->PlatformData.CacheLineSize = ((cpuRegisters[1] >> 8) & 0xFF) * 8;
        } else {
            // Default cache line size if CLF is not supported
            cpu->PlatformData.CacheLineSize = 64;
        }

        // CPUID.0B:EDX is the full x2APIC ID. The legacy CPUID.01 ID is
        // only eight bits wide and must not be used when x2APIC is present.
        if ((cpu->PlatformData.EcxFeatures & CPUID_FEAT_ECX_x2APIC) &&
            cpu->PlatformData.MaxLevel >= 0xB) {
            __get_cpuid_subleaf(0xB, 0, cpuRegisters);
            coreId = cpuRegisters[3];
            CpuCoreSetId(core, coreId);
        }

        // This can be reported as 0, which means we assume a single cpu
        if (cpu->NumberOfCores == 0) {
            cpu->NumberOfCores = 1;
        }
    }

    // Get core bits and logical bits
    if (cpu->NumberOfCores != 1) {
        //ExtractCoreTopology(&Processor->Vendor[0], &CoreBits, &LogicalBits);
    }

    // Get extensions supported
    __get_cpuid(0x80000000, cpuRegisters);

    // Extract the processor brand string if it's supported
    cpu->PlatformData.MaxLevelExtended = cpuRegisters[0];
    if (cpu->PlatformData.MaxLevelExtended >= 0x80000004) {
        __get_cpuid(0x80000002, cpuRegisters); // First 16 bytes
        memcpy(&temporaryBrand[0], &cpuRegisters[0], 16);
        __get_cpuid(0x80000003, cpuRegisters); // Middle 16 bytes
        memcpy(&temporaryBrand[16], &cpuRegisters[0], 16);
        __get_cpuid(0x80000004, cpuRegisters); // Last 16 bytes
        memcpy(&temporaryBrand[32], &cpuRegisters[0], 16);
        brandPointer = TrimWhitespaces(brandPointer);
        memcpy(&cpu->Brand[0], brandPointer, strlen(brandPointer));
    }

    if (cpu->PlatformData.MaxLevelExtended >= 0x80000007) {
        __get_cpuid(0x80000007, cpuRegisters);
        // EDX[8] = Invariant TSC
        if (cpuRegisters[3] & (1 << 8)) {
            cpu->PlatformData.Flags |= X86_CPU_FLAG_INVARIANT_TSC;
        }
    }

    // Initialize kernel GDT/IDT and perform some other things while we are doing pre-memory setup.
    if (cpu == &GetMachine()->Processor) {
        GdtInitialize();
        IdtInitialize();
        PicInitialize();
        OutputInitialize();
        SmBiosInitialize();
    }

    // Decide how registers are saved. CpuInitializeFeatures sets the core up for it.
    X86ExtendedStateInitialize(&cpu->PlatformData.ExtendedState);

    // Enable cpu features, this will also install the GS bases. We have to do this after loading the
    // GS/FS segment descriptors, otherwise they will clear the addresses in 64 bit.
    if (CpuInitializeFeatures() != OS_EOK) {
        ERROR("ArchPlatformInitialize: the boot core lacks the register groups it has chosen");
    }
}
