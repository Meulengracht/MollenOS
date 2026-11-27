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
#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include "private.h"

/**
 * @brief Carries the information a secondary CPU needs before it can enter C code.
 *
 * Arm64SecondaryEntry searches this array using the CPU's MPIDR affinity.
 * The descriptor, entry code, and startup stack must be accessible before
 * translation is enabled. Assembly uses fixed offsets into the descriptor,
 * so the assertions below must match its field order and size.
 */
struct Arm64SecondaryState {
    // Full hardware affinity identifying the CPU, not its kernel-assigned ID.
    uint64_t Affinity;
    // Top of the reserved startup stack, which grows toward lower addresses.
    uint64_t Stack;
    // Physical root for TTBR0, keeping the boot identity mapping.
    uint64_t Table0;
    // Physical root for TTBR1, providing the shared kernel mappings.
    uint64_t Table1;
    // TCR_EL1 settings for address sizes and how hardware reads the tables.
    uint64_t Tcr;
    // MAIR_EL1 settings assigning memory types to descriptor attribute indexes.
    uint64_t Mair;
    // Kernel-assigned CPU ID passed to Arm64SecondaryStart after assembly setup.
    uint64_t Id;
    // Nonzero marks a prepared descriptor for the assembly search, not a CPU
    // that has finished startup. CpuStateRunning supplies that later indication.
    uint64_t Ready;
    // The GIC version, so the assembly knows whether the ICC registers exist
    // before it leaves EL2.
    uint64_t GicVersion;
    // Padding to match the 128-byte descriptor used by assembly.
    uint64_t Reserved[7];
};

// Keep descriptors and stacks in the reserved kernel image so startup never
// depends on allocating memory from the CPU that is not running yet. Each
// secondary gets its own stack instead of sharing the boot CPU's live stack.
struct Arm64SecondaryState g_arm64SecondaryState[ARM64_CPU_COUNT];
static unsigned char g_secondaryStacks[ARM64_CPU_COUNT][ARM64_SECONDARY_STACK_SIZE]
    __attribute__((aligned(ARM64_PAGE_SIZE)));

// Assembly reads these fields without C type information or a usable stack.
// A layout mismatch would select incorrect roots, stack pointers, or CPU IDs.
_Static_assert(ARM64_CPU_COUNT == ARM64_SECONDARY_SLOTS, "ARM64 secondary slot count");
_Static_assert(sizeof(struct Arm64SecondaryState) == ARM64_SECONDARY_STATE_SIZE, "ARM64 secondary state size");
_Static_assert(offsetof(struct Arm64SecondaryState, Stack) == ARM64_SECONDARY_STACK, "ARM64 secondary stack offset");
_Static_assert(offsetof(struct Arm64SecondaryState, Table0) == ARM64_SECONDARY_TABLES, "ARM64 secondary table offset");
_Static_assert(offsetof(struct Arm64SecondaryState, Tcr) == ARM64_SECONDARY_CONTROLS, "ARM64 secondary control offset");
_Static_assert(offsetof(struct Arm64SecondaryState, Id) == ARM64_SECONDARY_ID, "ARM64 secondary ID offset");
_Static_assert(offsetof(struct Arm64SecondaryState, GicVersion) == ARM64_SECONDARY_GIC, "ARM64 secondary GIC offset");
_Static_assert(offsetof(struct Arm64SecondaryState, Ready) == ARM64_SECONDARY_READY, "ARM64 secondary ready offset");

/**
 * @brief Provides the physical startup entry used by spin-table and PSCI firmware.
 *
 * Assembly establishes the stack, exception vectors, EL1 controls, and memory
 * translation before calling Arm64SecondaryStart. Pass its address to firmware.
 * it is not a normal C function to call on the requesting CPU.
 */
extern void Arm64SecondaryEntry(void);

/**
 * @brief Makes both boot translation-table trees visible to a starting CPU.
 *
 * The tables must not change while this runs. Cleans their cache lines and
 * waits for completion before the secondary starts reading with caches disabled.
 * Starting the CPU is a separate step.
 */
extern void Arm64PrepareSecondaryMemory(void);

/**
 * @brief Samples the physical counter used to bound secondary startup waits.
 *
 * The counter advances independently of scheduler timer interrupts, which
 * need not be enabled on the CPU performing startup.
 *
 * @return Current physical counter value in ticks, not nanoseconds.
 */
static uint64_t
__ReadCounter(void)
{
    uint64_t counter;

    // ISB orders the sample after earlier instructions. CNTPCT_EL0 provides
    // the physical timebase whose frequency is stored in the processor block.
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(counter));
    return counter;
}

/**
 * @brief Writes a prepared memory range out of the cache before firmware uses it.
 *
 * The caller must finish writing the range before this runs. Cleans every
 * overlapping data-cache line and waits for completion, so firmware or a CPU
 * with caches disabled can read the updated contents.
 *
 * @param address Kernel-accessible beginning of the range to publish.
 * @param size Range length in bytes. The complete range must be mapped and not wrap.
 */
static void
__PublishRange(
    _In_ uintptr_t address,
    _In_ size_t    size)
{
    uint64_t  ctr;
    size_t    line;
    uintptr_t end = address + size;

    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    // CTR.DminLine gives the cache line size in words. Clean to the point of
    // coherency so firmware and a cache-disabled secondary see the same state.
    line = ARM64_CACHE_WORD_SIZE << ((ctr >> ARM64_CTR_DATA_SHIFT) & ARM64_FEATURE_FIELD_MASK);
    
    // Round down to include the cache line containing the first byte. DC CVAC
    // writes dirty data to the point where other CPUs can observe it. Ordinary
    // stores could leave the new entry address only in our cache.
    for (address &= ~(line - 1); address < end; address += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(address) : "memory");
    }
    
    // Complete all cache maintenance before the caller sends a wakeup event
    // or asks firmware to start a CPU that will consume this range.
    __asm__ volatile("dsb sy" ::: "memory");
}

/**
 * @brief Makes one PSCI firmware call.
 *
 * The platform's SMC/HVC selection must already be validated. Unused
 * arguments should be zero.
 *
 * @param function PSCI function ID, such as ARM64_PSCI_CPU_ON.
 * @param argument1 First function argument, placed in x1.
 * @param argument2 Second function argument, placed in x2.
 * @param argument3 Third function argument, placed in x3.
 * @return Signed PSCI status in x0. Zero means success.
 */
static int64_t
__PsciCall(
    _In_ uint64_t function,
    _In_ uint64_t argument1,
    _In_ uint64_t argument2,
    _In_ uint64_t argument3)
{
    // PSCI's calling convention places the function ID in x0 and its
    // arguments in x1-x3. x0 returns a signed firmware status.
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = argument1;
    register uint64_t x2 __asm__("x2") = argument2;
    register uint64_t x3 __asm__("x3") = argument3;

    // SMC calls the secure monitor. HVC calls the firmware's hypervisor-level
    // interface. Use the advertised method, not a guess based on the CPU model.
    // The operands/clobbers tell the compiler that firmware may change argument
    // and scratch registers or access memory during the call.
    if (g_arm64Platform.PsciConduit == VBOOT_PSCI_SMC) {
        __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
            :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
               "x14", "x15", "x16", "x17", "memory");
    } else {
        __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
            :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
               "x14", "x15", "x16", "x17", "memory");
    }
    
    // Preserve negative PSCI error values instead of interpreting them as
    // unsigned success codes.
    return (int64_t)x0;
}

/**
 * @brief Stops the current secondary CPU for good.
 *
 * Call on a secondary that must not join the kernel, with interrupts masked.
 * PSCI CPUs are powered down with CPU_OFF. Firmware cleans this CPU's caches
 * before it removes power. Spin-table CPUs have no power-down call, and the
 * same happens when firmware refuses CPU_OFF: the CPU then waits forever with
 * all exceptions masked.
 *
 * @param id Kernel CPU ID of the current CPU. Its local storage and core
 *           pointer must be installed, so logging works.
 */
static _Noreturn void
__TurnOffSecondary(
    _In_ unsigned int id)
{
    PlatformCpuCoreBlock_t* block = CpuCorePlatformBlock(GetProcessorCore(id));
    int64_t                 status;

    if (block != NULL && block->EnableMethod == ARM64_CPU_ENABLE_PSCI) {
        // CPU_OFF does not return when it succeeds.
        status = __PsciCall(ARM64_PSCI_CPU_OFF, 0, 0, 0);
        ERROR("PSCI CPU_OFF failed for core %u: %lld", id, status);
    }
    ArchProcessorHalt();
    __builtin_unreachable();
}

/**
 * @brief Prepares a secondary CPU's descriptor for the assembly startup code.
 *
 * Must be called before starting the target CPU. Copies the shared roots and
 * the calling CPU's translation settings, selects the target's startup stack,
 * and writes the tables and descriptor out of the cache. Restarting a live
 * CPU or changing its descriptor concurrently is not supported.
 *
 * @param id Registered kernel CPU ID, less than ARM64_CPU_COUNT.
 * @param block Validated platform information for that same target CPU.
 */
static void
__PrepareSecondaryState(
    _In_ unsigned int            id,
    _In_ PlatformCpuCoreBlock_t* block)
{
    struct Arm64SecondaryState* state = &g_arm64SecondaryState[id];

    // Assembly starts without trusting firmware's logical-ID argument. Give it
    // the hardware affinity to match and a separate stack to enter C safely.
    state->Affinity = block->Affinity;
    state->Stack = (uintptr_t)&g_secondaryStacks[id][ARM64_SECONDARY_STACK_SIZE];
    
    // Share the boot/domain roots rather than building a second set of startup
    // mappings. The same roots need matching TCR and MAIR settings so all CPUs
    // agree on table layout and on the memory types encoded in page descriptors.
    state->Table0 = GetDomainMemorySpace()->PlatformData.TablePhysical;
    state->Table1 = GetDomainMemorySpace()->PlatformData.KernelTablePhysical;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(state->Tcr));
    __asm__ volatile("mrs %0, mair_el1" : "=r"(state->Mair));
    
    // Ready lets assembly ignore unused zero-initialized array slots. It is
    // not the completion flag checked by StartApplicationCore. The target must
    // not be started until the tables and descriptor have been written out.
    state->Id = id;
    state->GicVersion = g_arm64Platform.Gic.Version;
    state->Ready = 1;

    // The target first reads with caches disabled. Publish referenced tables
    // as well as this descriptor before firmware can branch to the entry point.
    Arm64PrepareSecondaryMemory();
    __PublishRange((uintptr_t)state, sizeof(*state));
}

/**
 * @brief Requests secondary startup using its validated firmware method.
 *
 * Writes the spin-table entry before sending a wakeup event, or calls PSCI
 * CPU_ON. Does not wait for CpuStateRunning. Failure leaves the descriptor intact.
 *
 * @param id Registered CPU ID for logging and PSCI context.
 * @param block Target details. Spin-table words must be naturally aligned and
 *              writable through their physical addresses.
 * @return One if requested, zero if unsupported or rejected. This does not confirm startup.
 */
static int
__ReleaseSecondary(
    _In_ unsigned int            id,
    _In_ PlatformCpuCoreBlock_t* block)
{
    volatile uint64_t* release;
    int64_t            status;

    // Spin-table firmware waits for its 64-bit release word to contain an entry
    // address. Write the physical entry, not a kernel-only virtual alias that a
    // CPU with translation disabled could not execute.
    if (block->EnableMethod == ARM64_CPU_ENABLE_SPIN_TABLE) {
        release = (void*)(uintptr_t)block->ReleaseAddress;
        *release = (uintptr_t)Arm64SecondaryEntry;
        __PublishRange((uintptr_t)release, sizeof(*release));
        
        // Publish the word before SEV asks a waiting firmware CPU to check it
        // again. SEV sends an event, separate from scheduler/GIC interrupts.
        // It does not confirm that the target reached the entry point.
        __asm__ volatile("sev" ::: "memory");
    } else if (block->EnableMethod == ARM64_CPU_ENABLE_PSCI) {
        // PSCI firmware chooses the hardware startup sequence. Its zero status
        // only accepts the request. StartApplicationCore checks kernel progress.
        // CPU_ON takes the target affinity, the physical entry point and a
        // context value. The context is the kernel CPU ID. Assembly matches by
        // affinity, so it does not depend on the context.
        status = __PsciCall(ARM64_PSCI_CPU_ON, block->Affinity,
            (uintptr_t)Arm64SecondaryEntry, id);
        if (status != 0) {
            // Do not wait or retry after a rejected request, including statuses
            // such as already-on. Report the firmware value for diagnosis.
            ERROR("PSCI CPU_ON failed for affinity %llx: %lld", block->Affinity, status);
            return 0;
        }
    } else {
        // No supported release operation exists for this descriptor. Leaving
        // the target stopped is safer than writing an unknown firmware location.
        ERROR("No start method for core %u", id);
        return 0;
    }
    return 1;
}

/**
 * @brief Starts a registered secondary CPU and waits for kernel startup.
 *
 * For initial boot only. Prepares the descriptor and waits at most one second
 * for CpuStateRunning. Failures are logged. On a timeout, the CPU is marked so
 * that it turns itself off if it arrives later, and the descriptor and stack
 * stay allocated for that late arrival. A CPU that joined in time but has not
 * finished startup is left to finish on its own.
 *
 * @param core Validated secondary CPU. Shared memory/GIC setup and a nonzero
 *             counter frequency must be ready.
 */
void
StartApplicationCore(
    _In_ SystemCpuCore_t* core)
{
    unsigned int            id = CpuCoreId(core);
    PlatformCpuCoreBlock_t* block = CpuCorePlatformBlock(core);
    struct Arm64CpuLocal*   local = &g_arm64CpuLocals[id];
    uint64_t                deadline;
    int                     released;
    enum Arm64CpuStartup    startup;

    // Mark the CPU as waiting before it can run. From here it counts in the
    // user feature check, and it may join until this CPU gives up on it.
    atomic_store_explicit(&local->Startup, Arm64CpuStartupWaiting, memory_order_release);
    
    // Finish writing the descriptor and tables out of the cache before starting
    // the target, as it reads them with caches disabled.
    __PrepareSecondaryState(id, block);
    released = __ReleaseSecondary(id, block);
    // A rejected or unsupported release cannot be made successful by waiting.
    // The release helper already logs its reason. Leave the prepared storage
    // intact, and drop the CPU from the user feature check.
    if (!released) {
        atomic_store_explicit(&local->Startup, Arm64CpuStartupFailed, memory_order_release);
        return;
    }
    
    // The frequency is ticks per second, so adding it gives a one-second
    // deadline without depending on scheduler ticks or enabled local timer IRQs.
    // Stop early if the CPU reports that its own setup failed.
    deadline = __ReadCounter() + GetMachine()->Processor.PlatformData.CounterFrequency;
    while (__ReadCounter() < deadline) {
        if (CpuCoreState(core) & CpuStateRunning) {
            return;
        }
        if (atomic_load_explicit(&local->Startup, memory_order_acquire) == Arm64CpuStartupFailed) {
            ERROR("Core %u failed its own setup and is turning itself off", id);
            return;
        }
        
        // YIELD is a processor hint for this polling loop, not a call into the
        // scheduler and not a sleep that needs an interrupt to make progress.
        __asm__ volatile("yield" ::: "memory");
    }
    
    // Ready in the descriptor only means assembly may read it. Running is set
    // later by shared CPU startup after its scheduler has been initialized.
    if (CpuCoreState(core) & CpuStateRunning) {
        return;
    }
    
    // The CPU may join at the same moment this CPU gives up. Compare-and-swap
    // lets only one of them decide. If the CPU has not joined yet, it never
    // will: it turns itself off when it arrives. Keep the stack and state
    // allocated, because it may still use them to get that far.
    startup = Arm64CpuStartupWaiting;
    if (atomic_compare_exchange_strong_explicit(&local->Startup, &startup,
            Arm64CpuStartupTimedOut, memory_order_acq_rel, memory_order_acquire)) {
        ERROR("Core %u did not enter the kernel in time and will not be used", id);
        return;
    }
    
    if (startup == Arm64CpuStartupFailed) {
        ERROR("Core %u failed its own setup and is turning itself off", id);
        return;
    }
    
    // The CPU joined in time, so it may still come online after this.
    ERROR("Core %u entered the kernel but did not complete startup in time", id);
}

/**
 * @brief Completes per-CPU setup after a secondary's assembly entry reaches EL1.
 *
 * Assembly has already installed vectors, a startup stack, translation, and
 * FP/SIMD access with interrupts masked. This establishes kernel-local storage,
 * interrupt reception, and the timer before shared CPU startup creates the
 * scheduler, marks the CPU running, and enables IRQs. Never returns to firmware.
 * If the boot CPU has stopped waiting, or the GIC interface cannot be set up,
 * the CPU turns itself off instead of joining.
 *
 * @param id Registered kernel CPU ID taken from the affinity-matched descriptor.
 */
_Noreturn void
Arm64SecondaryStart(
    _In_ unsigned int id)
{
    enum Arm64CpuStartup startup;

    // Install TPIDR_EL1 and the interrupt dispatch stack before any per-CPU
    // helper needs them. Publish this CPU's usable instruction features too.
    Arm64InitializeLocal(id);

    // Reserved TLS slot zero is how shared kernel code obtains CpuCoreCurrent.
    // Install the registered core pointer before GIC and shared startup use it.
    g_arm64CpuLocals[id].Reserved[0] = (uintptr_t)GetProcessorCore(id);

    // Join only while the boot CPU is still waiting for us. If it already gave
    // up, it has dropped this CPU from the user feature check, so running here
    // could execute instructions user programs were told are missing.
    startup = Arm64CpuStartupWaiting;
    if (!atomic_compare_exchange_strong_explicit(&g_arm64CpuLocals[id].Startup, &startup,
            Arm64CpuStartupJoined, memory_order_acq_rel, memory_order_acquire)) {
        ERROR("Core %u arrived after startup stopped waiting (state %u), turning off",
            id, (unsigned int)startup);
        __TurnOffSecondary(id);
    }

    // GIC private registers and the physical timer are local to this CPU.
    // The boot CPU cannot set them up for us. Keep IRQs masked until shared
    // startup has created the scheduler that handles them. On failure, report
    // it so the boot CPU stops waiting and the user feature check skips us.
    if (Arm64GicInitializeCore() != OS_EOK) {
        ERROR("Core %u could not initialize its GIC interface, turning off", id);
        atomic_store_explicit(&g_arm64CpuLocals[id].Startup, Arm64CpuStartupFailed,
            memory_order_release);
        __TurnOffSecondary(id);
    }
    Arm64TimerInitializeCore();

    // Shared startup publishes CpuStateRunning and enters the CPU's idle loop.
    // If it unexpectedly returns, halt instead of falling back into firmware or
    // pretending this non-returning entry still has a valid caller to resume.
    CpuCoreStart();
    ArchProcessorHalt();
    __builtin_unreachable();
}
