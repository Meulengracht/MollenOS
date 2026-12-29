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
#include <arch/cpu.h>
#include <arch/cache.h>
#include <arch/mmu.h>
#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <arm64/cpu.h>
#include <machine.h>
#include <os/osdefs.h>
#include <os/types/query.h>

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

// The cache properties a code sync must respect, as one CTR_EL0 value for the
// whole system. A sync runs on one CPU, but its instructions work on the caches
// of all of them, and a thread can move to another CPU afterwards. So the CPU
// with the strictest needs decides for the whole system.
// The value is zero until the boot CPU has stored its own. Zero asks for all
// the work with the smallest lines, so an early sync is safe on every CPU.
static _Atomic(uint64_t) g_systemCacheType;

/**
 * @brief Combines two CTR_EL0 values into one that is safe for both CPUs.
 *
 * Only the fields that a code sync reads are kept.
 */
static uint64_t
__CombineCacheTypes(
    _In_ uint64_t first,
    _In_ uint64_t second)
{
    uint64_t firstData = first & (ARM64_FEATURE_FIELD_MASK << ARM64_CTR_DATA_SHIFT);
    uint64_t secondData = second & (ARM64_FEATURE_FIELD_MASK << ARM64_CTR_DATA_SHIFT);
    uint64_t firstInstruction = first & ARM64_FEATURE_FIELD_MASK;
    uint64_t secondInstruction = second & ARM64_FEATURE_FIELD_MASK;
    uint64_t combined;

    // IDC and DIC say that a step is not needed, so both CPUs must agree. PIPT
    // has both policy bits set, so the policy stays PIPT only if both are PIPT.
    combined = first & second & (ARM64_CTR_IDC | ARM64_CTR_DIC | ARM64_CTR_INSTRUCTION_POLICY);

    // Stepping by the smallest line never skips a line on the other CPU.
    combined |= firstData < secondData ? firstData : secondData;
    combined |= firstInstruction < secondInstruction ? firstInstruction : secondInstruction;
    return combined;
}

/**
 * @brief Adds the cache properties of the current CPU to the system value.
 *
 * Runs before the CPU joins the kernel. The boot CPU waits in
 * ArchProcessorStartCore until each CPU has joined, and starts the first user
 * process after that. A CPU that has not joined by then turns itself off. So
 * the value holds every CPU that can run user code before any user code runs.
 */
static void
__RecordCacheType(
    _In_ unsigned int coreId)
{
    uint64_t cacheType;
    uint64_t current;

    ARM64_READ_SYSTEM(ctr_el0, cacheType);

    // The boot CPU has ID 0 and comes first. It replaces the initial zero,
    // which would otherwise stay the strictest value for good.
    if (coreId == 0) {
        atomic_store_explicit(&g_systemCacheType, cacheType, memory_order_release);
        return;
    }

    // Two CPUs can get here at the same time, so retry if the value changed.
    current = atomic_load_explicit(&g_systemCacheType, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&g_systemCacheType, &current,
            __CombineCacheTypes(current, cacheType), memory_order_acq_rel, memory_order_relaxed)) {
    }
}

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
    ARM64_WRITE_SYSTEM(tpidr_el1, anchor);
    __asm__ volatile("isb" ::: "memory");

    __RecordCacheType(coreId);

    // MRS reads feature/control registers at EL1: user code cannot assume
    // access to these ID registers, so libc asks the kernel for capabilities.
    // "=r" captures each read in a 64-bit compiler-chosen general register.
    ARM64_READ_SYSTEM(id_aa64pfr0_el1, processorFeatures);
    ARM64_READ_SYSTEM(id_aa64isar2_el1, instructionFeatures);
    ARM64_READ_SYSTEM(cpacr_el1, control);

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
        ARM64_READ_SYSTEM(sctlr_el1, control);
        // SCTLR_EL1.MSCEn[33]=1 permits CPY*/SET* execution at EL0. Preserve
        // unrelated MMU/cache/control bits, then synchronize the write with
        // ISB before publishing the capability. EL2/EL3 permissions must
        // already have been established by the handoff/firmware contract.
        control |= ARM64_SCTLR_MOPS_ENABLE;
        ARM64_WRITE_SYSTEM(sctlr_el1, control);
        __asm__ volatile("isb" ::: "memory");
        features |= OSSYSTEMCPUFEATURE_MOPS;
    }

    // Publish only after this core's execution controls have been applied.
    atomic_store_explicit(&g_arm64CpuLocals[coreId].UserCpuFeatures,
        features, memory_order_release);
}

unsigned int
ArchProcessorGetFeatures(void)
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
ArchProcessorCoreId(void)
{
    struct Arm64CpuLocal* local;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(local));
    return local->Id;
}

void
ArchPlatformSetUmaMode(void)
{
    GetMachine()->NumberOfCores = GetMachine()->Processor.NumberOfCores;
    GetMachine()->NumberOfActiveCores = 1;
}

void
ArchProcessorIdle(void)
{
    // WFI also ends for a pending interrupt while IRQs are masked, so sleep
    // first and unmask after it. Unmasking first would let an interrupt be
    // taken just before WFI, and the core would then sleep after it. ISB makes
    // the core take the pending interrupt before the caller can mask IRQs again.
    __asm__ volatile("wfi\nmsr daifclr, %0\nisb" :: "i"(ARM64_DAIF_IRQ) : "memory");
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

/**
 * @brief Tells whether the instruction cache must be invalidated as a whole.
 *
 * That is so when it needs an invalidation (DIC is clear) and is not PIPT on
 * every CPU. Invalidating by address would then leave the lines that a CPU
 * keeps for the same frame under other addresses. The kernel does not know all
 * the addresses a frame is mapped at.
 */
static bool
__InvalidatesWholeCache(
    _In_ uint64_t cacheType)
{
    return !(cacheType & ARM64_CTR_DIC) &&
        (cacheType & ARM64_CTR_INSTRUCTION_POLICY) != ARM64_CTR_POLICY_PIPT;
}

void
Arm64CodeSyncRange(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    uint64_t  cacheType = atomic_load_explicit(&g_systemCacheType, memory_order_acquire);
    uintptr_t end = address + length;
    uintptr_t current;
    size_t    line;

    if (length == 0) {
        return;
    }

    // DC CVAU writes a line out to the point of unification. That is the place
    // in the memory system where instruction fetches and data accesses of all
    // CPUs see the same bytes. The line size fields hold log2(words per line).
    if (!(cacheType & ARM64_CTR_IDC)) {
        line = ARM64_CACHE_WORD_SIZE << ((cacheType >> ARM64_CTR_DATA_SHIFT) & ARM64_FEATURE_FIELD_MASK);
        for (current = address & ~(line - 1); current < end; current += line) {
            ARM64_CACHE_LINE("dc cvau", current);
        }
    }

    // Arm64CodeSyncFinish does the rest when nothing is invalidated by address.
    if ((cacheType & ARM64_CTR_DIC) || __InvalidatesWholeCache(cacheType)) {
        return;
    }

    // Wait for the cleans first. Otherwise a CPU could fetch the old bytes
    // again right after its line was invalidated. IC IVAU removes one line from
    // the instruction caches of all CPUs.
    ARM64_CACHE_STEP("dsb ish");
    line = ARM64_CACHE_WORD_SIZE << (cacheType & ARM64_FEATURE_FIELD_MASK);
    for (current = address & ~(line - 1); current < end; current += line) {
        ARM64_CACHE_LINE("ic ivau", current);
    }
}

void
Arm64CodeSyncFinish(void)
{
    uint64_t cacheType = atomic_load_explicit(&g_systemCacheType, memory_order_acquire);

    // IC IALLUIS empties the instruction caches of all CPUs. The cleans of all
    // ranges must be done before it, for the same reason as above.
    if (__InvalidatesWholeCache(cacheType)) {
        ARM64_CACHE_STEP("dsb ish");
        ARM64_CACHE_STEP("ic ialluis");
    }

    // DSB waits until every CPU has done the work. ISB drops instructions this
    // CPU has already fetched. Another CPU drops its own the next time it
    // returns from an exception.
    ARM64_CACHE_STEP("dsb ish");
    ARM64_CACHE_STEP("isb");
}

void
ArchMmuInvalidateTlb(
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
ArchDataCacheLineSize(void)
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

    line = ArchDataCacheLineSize();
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
ArchDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __MaintainDataCache(physical, length, __DataCacheClean);
}

void
ArchDataCacheInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __MaintainDataCache(physical, length, __DataCacheInvalidate);
}

void
ArchDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __MaintainDataCache(physical, length, __DataCacheCleanInvalidate);
}
