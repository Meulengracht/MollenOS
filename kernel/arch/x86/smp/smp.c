/**
 * MollenOS
 *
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
 * Symmetrical Multiprocessoring
 *  - Contains the implementation of booting and initializing the other
 *    cpu cores in the system if any is present
 */
#define __MODULE "SMP0"
#define __TRACE

#include <assert.h>
#include <arch/cpu.h>
#include <x86/layout.h>
#include <arch/irqstate.h>
#include <component/cpu.h>
#include <component/timer.h>
#include <debug.h>
#include <memoryspace.h>
#include <machine.h>
#include <string.h>
#include <x86/apic.h>
#include <x86/cpu.h>
#include <x86/gdt.h>
#include <x86/idt.h>
#include <x86/memory.h>

extern const int   __GlbTramplineCode_length;
extern const char __GlbTramplineCode[];
static uintptr_t  g_jumpSpace = 0;

// Keeps a core out that must not run any thread. It never reports itself as running, and
// ArchProcessorStartCore then logs that it did not come up. The loop is for a non-maskable
// interrupt, which ends a halt.
static void
__HaltCore(void)
{
    for (;;) {
        ArchProcessorHalt();
    }
}

void
SmpApplicationCoreEntry(void)
{
    oserr_t oserr;

    // Clear out interrupts untill the core is up and running. At this point we are
    // running in BSP memory space, with BSP's TLS data.
    ArchIrqStateDisable();
    GdtInstall();
    IdtInstall();
    oserr = CpuInitializeFeatures();

    // Initialize the local apic, so we are ready to receive interrupts, and invoke systems
    // that rely on being able to retrieve the core id. Again we can do this as we are running
    // inside the BSPs memory space where the Local Apic address is correctly mapped.
    ApicInitializeForApplicationCore();

    // A core that lacks a register group of the boot core cannot save and load the registers
    // of a thread. The error is logged here because the log needs the core id.
    if (oserr != OS_EOK) {
        ERROR("SmpApplicationCoreEntry: core %" PRIuIN " lacks some of the register groups 0x%x of the boot "
              "core and is halted", ArchProcessorCoreId(),
              GetMachine()->Processor.PlatformData.ExtendedState.Groups);
        __HaltCore();
    }

    // The core has run on the page tables of the kernel since the trampoline, so SMEP can be
    // turned on here. The function logs its error.
    oserr = CpuSmepEnable();
    if (oserr != OS_EOK) {
        __HaltCore();
    }

    // We are now loaded up enough to run the shared setup. The shared setup calls functions
    // in this order:
    // Creates new memory space
    // Initializes threading
    // Enables interrupts
    CpuCoreStart();
}

// The size of the stack that each other core starts on, and that its idle thread keeps. No
// system call runs on these stacks, so they are smaller than the ones of
// THREADING_KERNEL_STACK_SIZE.
#define __CORE_START_STACK_SIZE 0x4000

// From the top of one start stack to the top of the next one. Each stack has a page below it
// that is never mapped, so an overflow ends in a fault and not in the stack of another core.
#define __CORE_START_STACK_STEP (__CORE_START_STACK_SIZE + PAGE_SIZE)

static bool
__IsTrampolineCodeValid(void)
{
    // Ensure that the trampoline code length is within valid size bounds and aligned to 8 bytes.
    return __GlbTramplineCode_length >= 32 && 
        __GlbTramplineCode_length <= 0x1000 && 
        (__GlbTramplineCode_length & 7) == 0;
}

static void
__DestroyStartStacks(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        range,
    _In_ size_t         count)
{
    // One call for the whole range. It skips the pages that are not mapped, and it gives the
    // addresses back as well, which must happen once.
    oserr_t status = MemorySpaceUnmap(memorySpace, range, count * __CORE_START_STACK_STEP);
    if (status != OS_EOK) {
        ERROR("__DestroyStartStacks: MemorySpaceUnmap 0x%" PRIxIN " failed: %u", range, status);
    }
}

// Maps one stack for each of the other cores, in one range of global access memory. The range
// starts with the unmapped page of the first stack. Every memory space has the page tables of
// global access memory, so a core can use its stack before and after it gets a space of its own.
static oserr_t
__CreateStartStacks(
    _In_  MemorySpace_t* memorySpace,
    _In_  size_t         count,
    _Out_ vaddr_t*       rangeOut)
{
    paddr_t pages[__CORE_START_STACK_SIZE / PAGE_SIZE];
    vaddr_t range;
    vaddr_t mapping;
    oserr_t status;

    range = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, count * __CORE_START_STACK_STEP);
    if (range == 0) {
        ERROR("__CreateStartStacks: no addresses are left for the stacks of %" PRIuIN " cores", count);
        return OS_EOOM;
    }

    for (size_t i = 0; i < count; i++) {
        status = MemorySpaceMap(
            memorySpace,
            &(struct MemorySpaceMapOptions) {
                .VirtualStart = range + (i * __CORE_START_STACK_STEP) + PAGE_SIZE,
                .Pages = &pages[0],
                .Length = __CORE_START_STACK_SIZE,
                .Mask = __MASK,
                .Flags = MAPPING_COMMIT,
                .PlacementFlags = MAPPING_VIRTUAL_FIXED
            },
            &mapping
        );
        if (status != OS_EOK) {
            ERROR("__CreateStartStacks: mapping stack %" PRIuIN " of %" PRIuIN " failed: %u", i + 1, count, status);
            __DestroyStartStacks(memorySpace, range, count);
            return status;
        }
    }

    *rangeOut = range;
    return OS_EOK;
}

static oserr_t
__InitializeApplicationJumpSpace(void)
{
    MemorySpace_t* memorySpace = GetCurrentMemorySpace();
    int            numberOfCores = atomic_load(&GetMachine()->NumberOfCores);
    uintptr_t      page;
    vaddr_t        mapping;
    vaddr_t        stacks;
    uint64_t*      parameters;
    oserr_t        status;

    if (numberOfCores <= 1) {
        return OS_ENOTSUPPORTED;
    }

    // CR3 is loaded in protected mode, before long mode is available.
    if (numberOfCores <= 1 || memorySpace->PlatformData.Cr3PhysicalAddress == 0 ||
        (memorySpace->PlatformData.Cr3PhysicalAddress & 0xfff) ||
        (uint64_t)memorySpace->PlatformData.Cr3PhysicalAddress > UINT32_MAX) {
        return OS_ENOTSUPPORTED;
    }

    if (!__IsTrampolineCodeValid()) {
        ERROR("__InitializeApplicationJumpSpace: trampoline code is invalid.");
        return OS_ENOTSUPPORTED;
    }

    // Ensure that we retrieve a <1mb page for the trampoline code.
    status = AllocatePhysicalMemory(MEMORY_MASK_BIOS, 1, &page);
    if (status != OS_EOK) {
        ERROR("__InitializeApplicationJumpSpace: failed to allocate trampoline page");
        return status;
    }

    // This should never happen, but we check anyway 
    // to ensure the trampoline page is below 1MB.
    if (page == 0 || page >= 0x100000) {
        ERROR("__InitializeApplicationJumpSpace: trampoline page is out of bounds: 0x%" PRIxIN "", page);
        FreePhysicalMemory(1, &page);
        return OS_ENOTSUPPORTED;
    }

    status = __CreateStartStacks(memorySpace, (size_t)(numberOfCores - 1), &stacks);
    if (status != OS_EOK) {
        FreePhysicalMemory(1, &page);
        return status;
    }

    // Allocate from firmware-reported free RAM, then explicitly identity map
    // the SIPI page so instruction fetch survives the transition to paging.
    status = MemorySpaceMap(
        memorySpace,
        &(struct MemorySpaceMapOptions) {
            .VirtualStart = page,
            .Pages = &page,
            .Length = 0x1000,
            .Flags = MAPPING_COMMIT | MAPPING_EXECUTABLE | MAPPING_PERSISTENT,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_FIXED
        },
        &mapping
    );
    if (status != OS_EOK) {
        ERROR("__InitializeApplicationJumpSpace: failed to map trampoline page: %u", status);
        __DestroyStartStacks(memorySpace, stacks, (size_t)(numberOfCores - 1));
        FreePhysicalMemory(1, &page);
        return status;
    }

    // Copy the code directly onto the page, and setup the variable space. This
    // must be aligned with the trampoline code layout.
    memcpy((void*)mapping, __GlbTramplineCode, __GlbTramplineCode_length);
    parameters = (uint64_t*)(mapping + __GlbTramplineCode_length);
    parameters[-1] = (uint64_t)(uintptr_t)SmpApplicationCoreEntry;
    parameters[-2] = (uint64_t)memorySpace->PlatformData.Cr3PhysicalAddress;
    // Each core takes the top of a stack from parameters[-3] and adds parameters[-4] to it in
    // one step, so that the next core gets the next stack.
    parameters[-3] = (uint64_t)(stacks + __CORE_START_STACK_STEP);
    parameters[-4] = __CORE_START_STACK_STEP;

    // Keep the page and stacks alive, including if a target is slow to start.
    // APs atomically claim a stack only after paging has been enabled.
    g_jumpSpace = page;
    TRACE("__InitializeApplicationJumpSpace: page=0x%" PRIxIN ", stacks=%u at 0x%" PRIxIN, page, numberOfCores - 1, stacks);
    return OS_EOK;
}

void
ArchProcessorStartCore(
    _In_ SystemCpuCore_t* core)
{
    OSTimestamp_t deadline;
    uuid_t        coreId = CpuCoreId(core);
    int           timeout;
    oserr_t       status;

    // Check if the core is already running. If it is, there is no need to start it.
    if (CpuCoreState(core) & CpuStateRunning) {
        return;
    }

    // The core can meet a page fault as soon as it runs a thread, and the handler zeroes pages
    status = X86ZeroingPageCreate(core);
    if (status != OS_EOK) {
        ERROR(" > failed to prepare core %" PRIuIN " for zeroing pages: %u", coreId, status);
        return;
    }

    // Initialize jump space
    if (!g_jumpSpace) {
        status = __InitializeApplicationJumpSpace();
        if (status != OS_EOK) {
            ERROR(" > failed to prepare AP trampoline: %u", status);
            return;
        }
    }

    // Perform the IPI
    TRACE(" > booting core %" PRIuIN "", coreId);
    if (ApicPerformIPI(coreId, 1) != OS_EOK) {
        ERROR(" > failed to boot core %" PRIuIN " (ipi failed)", coreId);
        return;
    }

    SystemTimerGetMonotonicTime(&deadline);
    OSTimestampAddNsec(&deadline, &deadline, 10 * NSEC_PER_MSEC);
    SystemTimerStall(&deadline);
    // ApicPerformIPI(Core->Id, 0); is needed on older cpus, but not supported on newer.
    // If there is an external DX the AP's will execute code in bios and won't support SIPI

    // Perform the SIPI - some cpu's require two SIPI's.
    if (ApicPerformSIPI(coreId, g_jumpSpace) != OS_EOK) {
        ERROR(" > failed to boot core %" PRIuIN " (sipi failed)", coreId);
        return;
    }

    // Wait - check if it booted, give it 10ms
    // If it didn't boot then send another SIPI, and wait for completion.
    timeout = 10;
    SystemTimerGetMonotonicTime(&deadline);
    while (!(CpuCoreState(core) & CpuStateRunning) && timeout--) {
        OSTimestampAddNsec(&deadline, &deadline, NSEC_PER_MSEC);
        SystemTimerStall(&deadline);
    }
    
    if (!(CpuCoreState(core) & CpuStateRunning)) {
        ERROR(" > core %" PRIuIN " did not boot within the initial timeout, sending another SIPI", coreId);
        if (ApicPerformSIPI(coreId, g_jumpSpace) != OS_EOK) {
            ERROR(" > failed to boot core %" PRIuIN " (sipi failed)", coreId);
            return;
        }
    }

    // Wait for the core to complete startup, giving it a longer timeout.
    timeout = 1000;
    SystemTimerGetMonotonicTime(&deadline);
    while (!(CpuCoreState(core) & CpuStateRunning) && timeout--) {
        OSTimestampAddNsec(&deadline, &deadline, NSEC_PER_MSEC);
        SystemTimerStall(&deadline);
    }
    
    if (!(CpuCoreState(core) & CpuStateRunning)) {
        ERROR(" > core %" PRIuIN " did not complete startup", coreId);
    }
}
