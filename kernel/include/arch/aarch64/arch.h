/**
 * MollenOS
 *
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
 *
 * AArch64 Architecture Header
 */

#ifndef __VALI_ARCH_AARCH64_H__
#define __VALI_ARCH_AARCH64_H__

#include <os/osdefs.h>
#include <os/context.h>

#define ARCHITECTURE_NAME "aarch64"

// Allocation block size for memory management
#define ALLOCATION_BLOCK_SIZE 0x100000 // 1 mb

// Physical GIC IDs occupy 0..1019. 1020..1023 are reserved hardware responses.
#define INTERRUPT_PHYSICAL_BASE 32
#define INTERRUPT_PHYSICAL_END  1020

// Extended SPIs are an extra block of shared device interrupts that some
// GICv3 controllers have (GICv3.1 and later). The GIC numbers them from 4096,
// up to 1024 of them.
#define INTERRUPT_EXTENDED_SPI_BASE 4096

// LPIs are message interrupts of a GICv3 with an ITS. They have no wire, and
// the GIC numbers them from 8192.
#define INTERRUPT_LPI_BASE 8192

// The interrupt table index of a GIC interrupt is its GIC ID. The table is a
// sparse array, so the unused ID ranges (1020..4095 and 5120..8191) cost no
// memory.
// RPi boards use GICv2, which has no extended SPIs and no LPIs, so no GIC ID
// there reaches 1020. Table indexes from INTERRUPT_MESSAGE_BASE hold the Pi 4
// aggregate MSI controller's 32 messages. They are software numbers, not GIC
// IDs, and are dispatched by that controller directly.
// The INTERRUPT_CASCADE_SLOT_COUNT indexes from INTERRUPT_CASCADE_BASE are
// the lines of cascade controllers (the Broadcom L2 interrupt controllers,
// up to 7 of 32 lines each). They are software numbers too, each one both
// the system line and the table index of its line. The table ends at 1280,
// the end of its fifth leaf of 256 entries, so these slots need no extra leaf.
// RPi builds therefore have no LPI slots (INTERRUPT_LPI_SLOT_COUNT is 0).
// Generic builds reach up to the first INTERRUPT_LPI_SLOT_COUNT LPIs from
// INTERRUPT_LPI_BASE. The GICv3 backend enables LPIs when an ITS is present,
// and the ITS driver maps device message interrupts to LPI slots.
#if defined(__OSCONFIG_RPI)
#define INTERRUPT_EXTENDED_SPI_MAX_COUNT 0
#define INTERRUPT_LPI_SLOT_COUNT         0
#define INTERRUPT_MESSAGE_BASE           1024
#define INTERRUPT_CASCADE_BASE           (INTERRUPT_MESSAGE_BASE + 32)
#define INTERRUPT_CASCADE_SLOT_COUNT     224
#define MAX_SUPPORTED_INTERRUPTS         (INTERRUPT_CASCADE_BASE + INTERRUPT_CASCADE_SLOT_COUNT)
#else
#define INTERRUPT_EXTENDED_SPI_MAX_COUNT 1024
#define INTERRUPT_LPI_SLOT_COUNT         2048
#define MAX_SUPPORTED_INTERRUPTS         (INTERRUPT_LPI_BASE + INTERRUPT_LPI_SLOT_COUNT)
#endif

// Page size for AArch64 architecture
#define ARM64_PAGE_SIZE 4096

// Max number of supported CPUs on aarch64
#define ARM64_CPU_COUNT 256

// TTBR0 contains the privileged boot identity window and the user mappings.
// TTBR1 contains shared kernel allocations. User space starts at 64 TiB
// (0x400000000000): 4 GiB of user code, then 4 GiB of user heap. The identity
// window lies below it, so it can hold all RAM below 2^46, and the user code
// and heap addresses stay below 2^47. The final TTBR0 L0 slot is private to
// each thread, matching Vali's separate context and thread-local mappings.
#define MEMORY_LOCATION_SHARED_START       0xffff800000000000ULL
#define MEMORY_LOCATION_SHARED_END         0xffff800040000000ULL
#define MEMORY_LOCATION_RING3_CODE         0x400000000000ULL
#define MEMORY_LOCATION_RING3_CODE_END     0x400100000000ULL
#define MEMORY_LOCATION_RING3_HEAP         0x400100000000ULL
#define MEMORY_LOCATION_RING3_HEAP_END     0x400200000000ULL
#define MEMORY_LOCATION_RING3_THREAD_START 0x0000ff8000000000ULL
#define MEMORY_LOCATION_RING3_THREAD_END   0x0000ff8100000000ULL

// Software-generated interrupts are private to the kernel and below the GIC
// PPI/SPI range. They are not exposed as allocatable device interrupt lines.
#define INTERRUPT_SOFTWARE_BASE 0
#define INTERRUPT_SOFTWARE_END 16
#define INTERRUPT_SYSCALL 0
#define INTERRUPT_SCHEDULER 1

// Affinity mask for extracting the relevant bits from the MPIDR register.
#define ARM64_MPIDR_AFFINITY_MASK 0xff00ffffffULL

typedef struct PlatformCpuBlock {
    // CPU model and revision value read from the processor.
    uint64_t Midr;
    // Timer ticks per second, used to measure time and set timer intervals.
    uint64_t CounterFrequency;
} PlatformCpuBlock_t;

struct Arm64GicCore {
    // GICv2 target bit (from ITARGETSR). This is not the same as the MPIDR affinity.
    unsigned int Target;
    // Set once this CPU is able to receive interrupts.
    unsigned int Ready;
    // GICv3 redistributor of this CPU. RedistributorPhysical is first taken from
    // GICC (when MADT has no GICR ranges), and then set to the frame we matched.
    // Redistributor is the mapped address of that frame.
    uint64_t     RedistributorPhysical;
    uintptr_t    Redistributor;
};

typedef struct PlatformCpuCoreBlock {
    // Hardware ID used to identify this core when starting it.
    uint64_t     Affinity;
    // Address where a core checks for its start instruction when 
    // using that start method.
    uint64_t     ReleaseAddress;
    // Stack address for this core's startup code.
    uintptr_t    BootStack;
    // Selects how the system asks this core to start.
    unsigned int EnableMethod;
    struct Arm64GicCore Gic;
} PlatformCpuCoreBlock_t;

typedef struct PlatformThreadBlock {
    // Saved floating-point state, restored when this thread runs again.
    void*     MathBuffer;
    // Per-thread value made available to user programs when this thread runs.
    uintptr_t UserTls;
} PlatformThreadBlock_t;

typedef struct PlatformMemoryBlock {
    // Physical address of this memory space's mapping tables, used when 
    // switching spaces.
    uintptr_t TablePhysical;
    // Physical address of the shared kernel mapping tables, kept active 
    // with this space.
    uintptr_t KernelTablePhysical;
} PlatformMemoryBlock_t;

/**
 * @brief Returns userspace CPU capabilities common to all cores that can run code.
 * 
 * Cores that never started, timed out during startup or failed their setup
 * are left out, as they never run user code.
 * 
 * @return OSSystemCPUFeatures flags. A core that is still starting contributes
 *         no features until it has published its own.
 */
KERNELAPI unsigned int KERNELABI
Arm64GetCpuFeatures(void);

#endif //!__VALI_ARCH_AARCH64_H__
