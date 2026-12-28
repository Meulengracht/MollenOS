/**
 * Copyright 2017, Philip Meulengracht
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
 * MollenOS X86 Cpu Information Header
 * - Contains some definitions and structures for helping around
 *   in the sub-layer system
 */

#ifndef _x86_CPU_H_
#define _x86_CPU_H_

#include <arch/x86/arch.h>
#include <os/osdefs.h>

#define CPUID_VENDOR_OLDAMD       "AMDisbetter!" /* early engineering samples of AMD K5 processor */
#define CPUID_VENDOR_AMD          "AuthenticAMD"
#define CPUID_VENDOR_HYGON        "HygonGenuine" /* AMD Zen cores sold by Hygon */
#define CPUID_VENDOR_INTEL        "GenuineIntel"
#define CPUID_VENDOR_OLDTRANSMETA "TransmetaCPU"
#define CPUID_VENDOR_TRANSMETA    "GenuineTMx86"
#define CPUID_VENDOR_CYRIX        "CyrixInstead"
#define CPUID_VENDOR_CENTAUR      "CentaurHauls"
#define CPUID_VENDOR_NEXGEN       "NexGenDriven"
#define CPUID_VENDOR_UMC          "UMC UMC UMC "
#define CPUID_VENDOR_SIS          "SiS SiS SiS "
#define CPUID_VENDOR_NSC          "Geode by NSC"
#define CPUID_VENDOR_RISE         "RiseRiseRise"
#define CPUID_VENDOR_VORTEX       "Vortex86 SoC"
#define CPUID_VENDOR_VIA          "VIA VIA VIA "
 
/* Vendor-strings from Virtual Machines.*/
#define CPUID_VENDOR_VMWARE       "VMwareVMware"
#define CPUID_VENDOR_XENHVM       "XenVMMXenVMM"
#define CPUID_VENDOR_MICROSOFT_HV "Microsoft Hv"
#define CPUID_VENDOR_PARALLELS    " lrpepyh vr"

/* Constants and magic values which set the correct
 * bits for x86-specific registers, especially eflags */
#define CPU_EFLAGS_DEFAULT          0x202
#define CPU_EFLAGS_SINGLESTEP       0x100

#define CPU_MSR_LAPIC_BASE       0x0000001B
#define CPU_MSR_APIC_BASE_ENABLE (1ULL << 11)
#define CPU_MSR_APIC_BASE_X2APIC (1ULL << 10)
#define CPU_MSR_X2APIC_BASE      0x00000800
#define CPU_MSR_FS_BASE          0xC0000100
#define CPU_MSR_GS_BASE          0xC0000101
#define CPU_MSR_KERNEL_GS_BASE   0xC0000102

enum CpuFeatures {
	//Features contained in ECX register
	CPUID_FEAT_ECX_SSE3 = 1 << 0,
	CPUID_FEAT_ECX_PCLMUL = 1 << 1,
	CPUID_FEAT_ECX_DTES64 = 1 << 2,
	CPUID_FEAT_ECX_MONITOR = 1 << 3,
	CPUID_FEAT_ECX_DS_CPL = 1 << 4,
	CPUID_FEAT_ECX_VMX = 1 << 5,
	CPUID_FEAT_ECX_SMX = 1 << 6,
	CPUID_FEAT_ECX_EST = 1 << 7,
	CPUID_FEAT_ECX_TM2 = 1 << 8,
	CPUID_FEAT_ECX_SSSE3 = 1 << 9,
	CPUID_FEAT_ECX_CID = 1 << 10,
	CPUID_FEAT_ECX_FMA = 1 << 12,
	CPUID_FEAT_ECX_CX16 = 1 << 13,
	CPUID_FEAT_ECX_ETPRD = 1 << 14,
	CPUID_FEAT_ECX_PDCM = 1 << 15,
	CPUID_FEAT_ECX_DCA = 1 << 18,
	CPUID_FEAT_ECX_SSE4_1 = 1 << 19,
	CPUID_FEAT_ECX_SSE4_2 = 1 << 20,
	CPUID_FEAT_ECX_x2APIC = 1 << 21,
	CPUID_FEAT_ECX_MOVBE = 1 << 22,
	CPUID_FEAT_ECX_POPCNT = 1 << 23,
	CPUID_FEAT_ECX_AES = 1 << 25,
	CPUID_FEAT_ECX_XSAVE = 1 << 26,
	CPUID_FEAT_ECX_OSXSAVE = 1 << 27,
	CPUID_FEAT_ECX_AVX = 1 << 28,
	CPUID_FEAT_ECX_F16C = 1 << 29,
	CPUID_FEAT_ECX_RDRAND = 1 << 30,

	//Features contained in EDX register
	CPUID_FEAT_EDX_FPU = 1 << 0,
	CPUID_FEAT_EDX_VME = 1 << 1,
	CPUID_FEAT_EDX_DE = 1 << 2,
	CPUID_FEAT_EDX_PSE = 1 << 3,
	CPUID_FEAT_EDX_TSC = 1 << 4,
	CPUID_FEAT_EDX_MSR = 1 << 5,
	CPUID_FEAT_EDX_PAE = 1 << 6,
	CPUID_FEAT_EDX_MCE = 1 << 7,
	CPUID_FEAT_EDX_CX8 = 1 << 8,
	CPUID_FEAT_EDX_APIC = 1 << 9,
	CPUID_FEAT_EDX_SEP = 1 << 11,
	CPUID_FEAT_EDX_MTRR = 1 << 12,
	CPUID_FEAT_EDX_PGE = 1 << 13,
	CPUID_FEAT_EDX_MCA = 1 << 14,
	CPUID_FEAT_EDX_CMOV = 1 << 15,
	CPUID_FEAT_EDX_PAT = 1 << 16,
	CPUID_FEAT_EDX_PSE36 = 1 << 17,
	CPUID_FEAT_EDX_PSN = 1 << 18,
	CPUID_FEAT_EDX_CLF = 1 << 19,
	CPUID_FEAT_EDX_DTES = 1 << 21,
	CPUID_FEAT_EDX_ACPI = 1 << 22,
	CPUID_FEAT_EDX_MMX = 1 << 23,
	CPUID_FEAT_EDX_FXSR = 1 << 24,
	CPUID_FEAT_EDX_SSE = 1 << 25,
	CPUID_FEAT_EDX_SSE2 = 1 << 26,
	CPUID_FEAT_EDX_SS = 1 << 27,
	CPUID_FEAT_EDX_HTT = 1 << 28,
	CPUID_FEAT_EDX_TM1 = 1 << 29,
	CPUID_FEAT_EDX_IA64 = 1 << 30,
	CPUID_FEAT_EDX_PBE = 1 << 31
};

// Features that CPUID leaf 7, subleaf 0 lists in the EBX register
#define CPUID_FEAT7_EBX_SMEP (1U << 7)

/**
 * @brief Should be called once for each core, initializes the per-cpu registers for
 * 64 bit mode, and initializes core features.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when the core lacks a register group that the boot
 *         core has turned on. Such a core must not run any thread. Nothing is logged here,
 *         as the log needs the local APIC of the core, which is set up later.
 */
KERNELAPI oserr_t KERNELABI
CpuInitializeFeatures(void);

/**
 * @brief Sets up SMEP on the boot core and logs whether it is on. SMEP is a bit in the
 * control register CR4. While it is set, the CPU raises a page fault when the kernel runs an
 * instruction from a page of a program.
 *
 * Also turns SMAP and protection keys off, which the kernel does not use yet. Logs a warning
 * when firmware had left one of them on.
 *
 * Must be called once, after the kernel has loaded its own page tables. Before that the
 * kernel runs on the page tables of the loader. A UEFI firmware may mark every page there as
 * a page of a program, and the machine would stop at the next instruction.
 */
KERNELAPI void KERNELABI
CpuSmepInitialize(void);

/**
 * @brief Sets up SMEP on the calling core, which must not be the boot core, and turns SMAP and
 * protection keys off there. The log is used, so the local APIC of the core must be set up.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when the boot core has SMEP and this one has not. Such
 *         a core must not run any thread. The error is logged.
 */
KERNELAPI oserr_t KERNELABI
CpuSmepEnable(void);

/**
 * @brief Decides how the floating point and vector registers of a thread are saved,
 * and logs the decision. XSAVE is chosen when the CPU has it, with the x87 and SSE
 * registers, and with AVX when the CPU has that too. The choice is FXSAVE otherwise. Must
 * be called once, on the boot core, before CpuInitializeFeatures. The CPU only tells the
 * size of the save area once XSAVE is on, so this turns it on for the boot core.
 *
 * @param state Receives the save method, the register groups and the area size.
 */
KERNELAPI void KERNELABI
X86ExtendedStateInitialize(
    _Out_ X86ExtendedState_t* state);

/**
 * @brief Sets up the calling core for the save method that was decided on the boot
 * core. CpuInitializeFeatures calls this on every core, the boot core included.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when the core lacks a register group of that
 *         decision. No control register was changed then.
 */
KERNELAPI oserr_t KERNELABI
X86ExtendedStateEnable(void);

/**
 * @brief Allocates the save area of a new thread and writes its first state. Every
 * register is zero, and every floating point error is masked. The size comes from the
 * record of X86ExtendedStateInitialize, which must have been called.
 *
 * @param areaOut Receives the area on success. Release it with kfree.
 * @return OS_EOK, OS_EOOM without memory, or OS_EUNKNOWN when the heap gave a block that
 *         is not aligned to 64 bytes. Each error is logged.
 */
KERNELAPI oserr_t KERNELABI
X86ExtendedStateCreateArea(
    _Out_ void** areaOut);

/**
 * @brief Tells whether the boot CPU has AMD Zen cores: an AMD CPU of family 0x17 or
 * newer, or any Hygon CPU. These are the CPUs with X86_FEATURE_ZEN in Linux. The PS/2
 * interrupts need it, as firmware of these machines describes them differently
 * (X86InterruptApplyOverride). Call it after ArchPlatformInitialize, which reads the
 * vendor.
 *
 * @return 1 for a CPU with Zen cores, 0 for every other one.
 */
KERNELAPI int KERNELABI
CpuIsAmdZen(void);

KERNELAPI oserr_t KERNELABI CpuHasFeatures(unsigned int ecx, unsigned int edx);
KERNELAPI void KERNELABI    CpuReadModelRegister(uint32_t registerIndex, uint64_t* pointerToValue);
KERNELAPI void KERNELABI    CpuWriteModelRegister(uint32_t registerIndex, uint64_t* pointerToValue);

#endif // !_x86_CPU_H_
