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
 * System Component Infrastructure 
 * - The Central Processing Unit Component is one of the primary actors
 *   in a domain. 
 */
#define __MODULE "CCPU"
#define __TRACE

#include <arch/types.h>
#include <arch/platform.h>
#include <arch/cpu.h>
#include <arch/irqstate.h>
#include <interrupts/interrupts.h>
#include <assert.h>
#include <component/domain.h>
#include <component/cpu.h>
#include <component/timer.h>
#include <os/types/deviceio.h>
#include <os/volatile.h>
#include <os/tls.h>
#include <debug.h>
#include <handles/handle.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <string.h>

#include "cpu_private.h"

// The interrupt walk counters of two cores must not share a cache line, or every
// interrupt on one core would slow down the other. The counters are at the same
// offset in each record, and two records never overlap. The counters of two cores
// are therefore at least one record apart. A cache line is 64 bytes on most of
// our CPUs, and 128 bytes on some AArch64 ones.
#define __LARGEST_CACHE_LINE 128U

_Static_assert(sizeof(SystemCpuCore_t) >= __LARGEST_CACHE_LINE,
               "the interrupt walk counters of two cores must be a cache line apart");

// So yes, we could remove this and use the list and the TLS area. The reason we still
// keep this is to provide a quick lookup of core structures.
static SystemCpuCore_t* g_coreTable[__CPU_MAX_COUNT] = { 0 };

SystemCpuCore_t*
GetProcessorCore(
    _In_ uuid_t coreId)
{
    assert(coreId < __CPU_MAX_COUNT);
    return g_coreTable[coreId];
}

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    return g_coreTable[ArchProcessorCoreId()];
}

static void
__ConstructCpuCore(
    _In_ SystemCpuCore_t* core,
    _In_ uuid_t           coreId,
    _In_ SystemCpuState_t state,
    _In_ int              external)
{
    // zero out the entire structure first
    memset(core, 0, sizeof(SystemCpuCore_t));

    // Clearing the structure does not set UUID_INVALID. Set the empty finish
    // slot explicitly before the first interrupt can inspect it.
    core->Id            = coreId;
    core->State         = state;
    core->External      = external;
    core->PendingFinish = UUID_INVALID;

    // Scheduler  = { 0 } TODO SchedulerConstruct
    queue_construct(&core->FunctionQueue[0]);
    queue_construct(&core->FunctionQueue[1]);
}

void
CpuInitializePlatform(
    _In_ SystemCpu_t*     cpu,
    _In_ SystemCpuCore_t* core)
{
    // Initialize the boot cpu's primary core pointer immediately before
    // passing it down to the arch layer - so it can use the storage.
    cpu->NumberOfCores = 1;
    cpu->Cores         = core;

    __ConstructCpuCore(core, UUID_INVALID, CpuStateRunning, 0);
    ArchPlatformInitialize(cpu, core);
    
    // Register the primary core that has been registered
    g_coreTable[cpu->Cores->Id] = cpu->Cores;
}

void
CpuCoreRegister(
    _In_ SystemCpu_t*     cpu,
    _In_ uuid_t           coreId,
    _In_ SystemCpuState_t initialState,
    _In_ int              external)
{
    SystemCpuCore_t* core;
    SystemCpuCore_t* i;

    assert(cpu != NULL);
    assert(cpu->NumberOfCores > 1);

    core = (SystemCpuCore_t*)kmalloc(sizeof(SystemCpuCore_t));
    assert(core != NULL);
    __ConstructCpuCore(core, coreId, initialState, external);

    // Add the core to the list of cores in this cpu. Cores are only added during
    // boot, on the boot core and before any other core runs, and are never
    // removed. Code that walks the list later therefore needs no lock.
    i = cpu->Cores;
    while (i->Link) {
        i = i->Link;
    }
    i->Link = core;
    
    // Register the TXU in the table for quick access
    g_coreTable[coreId] = core;
}

static void
__InitializeTLS(
    _In_ SystemCpuCore_t* cpuCore)
{
    // Set the first entry of the TLS to point to the core structure,
    // when threads migrate they need this pointer updated.
    __set_reserved(0, (uintptr_t)cpuCore);

    // add any other per-core data here
}

void
CpuCoreStart(void)
{
    SystemDomain_t*  domain;
    SystemCpuCore_t* i;
    SystemCpuCore_t* cpuCore;

#if !defined(__aarch64__)
    oserr_t          osStatus;
    uuid_t           memorySpace;
    uuid_t           securityGroup;
#endif

    TRACE("CpuCoreStart(core=%u)", ArchProcessorCoreId());

    // Retrieve the current core structure
    cpuCore = CpuCoreCurrent();
    if (!cpuCore) {
        ERROR("CpuCoreStart coreId=%u do not match one of the registered cores", ArchProcessorCoreId());
        ArchProcessorHalt();
    }

#if !defined(__aarch64__)
    // Now we need to do a new memory space for this core. We simply create a new memory space
    // with kernel flags and switch to it.
    osStatus = CreateMemorySpace(MEMORY_SPACE_INHERIT, &memorySpace, &securityGroup);
    if (osStatus != OS_EOK) {
        // failed to boot this core!
        ERROR("CpuCoreStart failed to create idle memoryspace for coreId=%u", ArchProcessorCoreId());
        ArchProcessorHalt();
    }
    MemorySpaceSwitch(MEMORYSPACE_GET(memorySpace));
#endif

    // AArch64 enters with the shared kernel tables installed. Its idle TLS
    // lives in TPIDR_EL1, so no private virtual TLS mapping is required here.

    // Now that we have a proper memoryspace for this idle thread, we can install TLS
    __InitializeTLS(cpuCore);

    // Create the idle-thread and scheduler for the core
    ThreadingEnable(cpuCore);
    
#if !defined(__aarch64__)
    // ThreadingEnable has no current thread to inherit from on a secondary core.
    // Keep the private space we installed so scheduling back to idle restores it.
    cpuCore->IdleThread.MemorySpace = MEMORYSPACE_GET(memorySpace);
    cpuCore->IdleThread.MemorySpaceHandle = memorySpace;
#endif
    
    // Notify everyone that we are running beore switching on interrupts, don't
    // add this flag, overwrite and set only this flag
    WRITE_VOLATILE(cpuCore->State, CpuStateRunning);
    atomic_fetch_add(&GetMachine()->NumberOfActiveCores, 1);
    ArchIrqStateEnable();

    // Bootup rest of cores in this domain if we are the primary core of
    // this domain. Then our job is simple
    domain = GetCurrentDomain();
    if (domain != NULL && cpuCore == domain->CoreGroup.Cores) {
        i = domain->CoreGroup.Cores->Link;
        while (i) {
            ArchProcessorStartCore(i);
            i = i->Link;
        }
    }

    // Enter idle loop
    WARNING("CpuCoreStart %" PRIuIN " is online", cpuCore->Id);
    
    // Ensure scheduler is enabled before entering the idle loop.
    SchedulerEnable();
	for (;;) {
		CpuCoreIdleStep();
    }
}

// The halt interrupt handler (ProcessorHaltHandler) never runs a message's
// function. TxuMessageSend still needs one.
static void
__HaltRequest(
    _In_ void* argument)
{
    _CRT_UNUSED(argument);
}

// Sends the halt interrupt to every running core of the processor except the
// one with excludeId. Returns how many were sent.
static int
__HaltCoresOf(
    _In_ SystemCpu_t* processor,
    _In_ uuid_t       excludeId)
{
    SystemCpuCore_t* core = processor->Cores;
    int              sent = 0;
    oserr_t          oserr;

    while (core) {
        if (core->Id != excludeId && (READ_VOLATILE(core->State) & CpuStateRunning)) {
            oserr = TxuMessageSend(core->Id, CpuFunctionHalt, __HaltRequest, NULL, 1);
            if (oserr != OS_EOK) {
                WARNING("ProcessorHaltOthers failed to halt core %u: %u", core->Id, oserr);
            } else {
                sent++;
            }
        }
        core = core->Link;
    }
    return sent;
}

int
ProcessorHaltOthers(void)
{
    uuid_t coreId = ArchProcessorCoreId();
    int    sent = 0;

    if (list_count(&GetMachine()->SystemDomains) == 0) {
        return __HaltCoresOf(&GetMachine()->Processor, coreId);
    }
    foreach(i, &GetMachine()->SystemDomains) {
        SystemDomain_t* domain = (SystemDomain_t*)i->value;
        sent += __HaltCoresOf(&domain->CoreGroup, coreId);
    }
    return sent;
}

// Counts the cores of the processor, except the one with excludeId, that still
// run. Logs each of them when log is nonzero.
static int
__RunningCoresOf(
    _In_ SystemCpu_t* processor,
    _In_ uuid_t       excludeId,
    _In_ int          log)
{
    SystemCpuCore_t* core = processor->Cores;
    int              running = 0;

    while (core) {
        if (core->Id != excludeId && (READ_VOLATILE(core->State) & CpuStateRunning)) {
            if (log) {
                WARNING("ProcessorWaitForOthersHalted core %u has not halted", core->Id);
            }
            running++;
        }
        core = core->Link;
    }
    return running;
}

static int
__RunningOthers(
    _In_ int log)
{
    uuid_t coreId = ArchProcessorCoreId();
    int    running = 0;

    if (list_count(&GetMachine()->SystemDomains) == 0) {
        return __RunningCoresOf(&GetMachine()->Processor, coreId, log);
    }
    foreach(i, &GetMachine()->SystemDomains) {
        SystemDomain_t* domain = (SystemDomain_t*)i->value;
        running += __RunningCoresOf(&domain->CoreGroup, coreId, log);
    }
    return running;
}

oserr_t
ProcessorWaitForOthersHalted(
    _In_ unsigned int timeoutMs)
{
    OSTimestamp_t deadline;

    for (unsigned int waited = 0; __RunningOthers(0) != 0; waited += 10) {
        if (waited >= timeoutMs) {
            (void)__RunningOthers(1);
            return OS_ETIMEOUT;
        }
        SystemTimerGetMonotonicTime(&deadline);
        OSTimestampAddNsec(&deadline, &deadline, 10 * NSEC_PER_MSEC);
        SystemTimerStall(&deadline);
    }
    return OS_EOK;
}

int
ProcessorMessageSend(
    _In_ int                     ExcludeSelf,
    _In_ SystemCpuFunctionType_t Type,
    _In_ TxuFunction_t           Function,
    _In_ void*                   Argument,
    _In_ int                     Asynchronous)
{
    SystemDomain_t*  Domain;
    SystemCpu_t*     Processor;
    SystemCpuCore_t* CurrentCore = CpuCoreCurrent();
    SystemCpuCore_t* Iter;
    oserr_t       Status;
    int              Executions = 0;
    
    assert(Function != NULL);
    
    Domain = GetCurrentDomain();
    if (Domain != NULL) {
        Processor = &Domain->CoreGroup;
    }
    else {
        Processor = &GetMachine()->Processor;
    }
    
    Iter = Processor->Cores;
    while (Iter) {
        if (ExcludeSelf && Iter == CurrentCore) {
            Iter = Iter->Link;
            continue;
        }
        
        if (READ_VOLATILE(Iter->State) & CpuStateRunning) {
            Status = TxuMessageSend(Iter->Id, Type, Function, Argument, Asynchronous);
            if (Status == OS_EOK) {
                Executions++;
            }
        }
        Iter = Iter->Link;
    }
    return Executions;
}

// Finishes the thread that waits in PendingFinish, if there is one. Call with
// interrupts disabled, when the core no longer runs on that thread's stack.
static void
__FinishPendingThread(
    _In_ SystemCpuCore_t* core)
{
    uuid_t pendingFinish = core->PendingFinish;

    if (pendingFinish == UUID_INVALID) {
        return;
    }

    // Clear the slot first so the same scheduler reference cannot be released
    // twice if the finish leads back here.
    core->PendingFinish = UUID_INVALID;
    ThreadingFinish(pendingFinish);
}

void
CpuCoreEnterInterrupt(
    _In_ Context_t* InterruptContext)
{
    SystemCpuCore_t* core = CpuCoreCurrent();

    if (!core->InterruptNesting) {
        InterruptSetActiveStatus(1);
        core->InterruptRegisters = InterruptContext;
    }
    core->InterruptNesting++;

    // Only an outer entry proves the preceding interrupt returned on the new
    // stack. A nested interrupt may still be using the outgoing thread's stack.
    if (core->InterruptNesting == 1) {
        __FinishPendingThread(core);
    }
#ifdef __OSCONFIG_NESTED_INTERRUPTS
    ArchIrqStateEnable();
#endif
}

void
CpuCoreDeferFinish(
    _In_ SystemCpuCore_t* core,
    _In_ uuid_t           threadHandle)
{
    // ThreadingAdvance has selected a new thread, but the CPU still has to leave
    // the old kernel stack. Keep its scheduler reference until the next outer
    // entry, or until the idle thread runs its next step.
    assert(core == CpuCoreCurrent());
    assert(core->PendingFinish == UUID_INVALID);
    core->PendingFinish = threadHandle;
}

void
CpuCoreIdleStep(void)
{
    SystemCpuCore_t* core = CpuCoreCurrent();

    // Keep interrupts off from the check until the core halts. An interrupt
    // between the two could switch to a thread that ends, and come back here
    // after the check. The core would then sleep while that thread waits.
    (void)ArchIrqStateDisable();

    // This code runs on the idle thread's own stack, so the interrupt that
    // switched to it has left the stack of the ended thread.
    if (core->PendingFinish != UUID_INVALID) {
        // The finish wakes joiners and the janitor. Waking a thread of this
        // core from the idle thread yields at once, and the rest of the finish
        // would then wait until the core is idle again. Mark the core as
        // handling an interrupt, as it is when CpuCoreEnterInterrupt finishes a
        // thread. A wake then sends an interrupt to this core, which stays
        // pending and ends the halt below.
        InterruptSetActiveStatus(1);
        __FinishPendingThread(core);
        InterruptSetActiveStatus(0);
    }

    // Halts and turns interrupts on again.
    ArchProcessorIdle();
}

Context_t*
CpuCoreExitInterrupt(
    _In_ Context_t* InterruptContext)
{
    SystemCpuCore_t* core = CpuCoreCurrent();

#ifdef __OSCONFIG_NESTED_INTERRUPTS
    ArchIrqStateDisable();
#endif
    core->InterruptNesting--;
    if (!core->InterruptNesting) {
        InterruptContext = core->InterruptRegisters;
        core->InterruptRegisters = NULL;
        InterruptSetActiveStatus(0);
    }
    return InterruptContext;
}


element_t*
CpuCorePopQueuedIpc(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return queue_pop(&cpuCore->FunctionQueue[CpuFunctionCustom]);
}

void
CpuCoreQueueIpc(
        _In_ SystemCpuCore_t*        cpuCore,
        _In_ SystemCpuFunctionType_t functionType,
        _In_ element_t*              element)
{
    if (!cpuCore) {
        return;
    }
    queue_push(&cpuCore->FunctionQueue[functionType], element);
}

uuid_t
CpuCoreId(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return UUID_INVALID;
    }
    return cpuCore->Id;
}

void
CpuCoreSetId(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ uuid_t           coreId)
{
    if (!cpuCore) {
        return;
    }
    cpuCore->Id = coreId;
}

void
CpuCoreSetState(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ SystemCpuState_t cpuState)
{
    if (!cpuCore) {
        return;
    }
    WRITE_VOLATILE(cpuCore->State, cpuState);
}

SystemCpuState_t
CpuCoreState(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return CpuStateUnavailable;
    }
    return READ_VOLATILE(cpuCore->State);
}

SystemCpuCore_t*
CpuCoreNext(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return cpuCore->Link;
}

CpuInterruptWalks_t*
CpuCoreInterruptWalks(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return &cpuCore->InterruptWalks;
}

ArchCpuCoreBlock_t*
CpuCorePlatformBlock(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return &cpuCore->PlatformData;
}

void
CpuCoreSetPriority(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ int              priority)
{
    if (!cpuCore) {
        return;
    }
    cpuCore->InterruptPriority = (uint32_t)priority;
}

int
CpuCorePriority(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return 0;
    }
    return (int)cpuCore->InterruptPriority;
}

void
CpuCoreSetCurrentThread(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ Thread_t*        thread)
{
    if (!cpuCore) {
        return;
    }

    // If we are idle task - disable task priority
    if (ThreadFlags(thread) & THREADING_IDLE) {
        CpuCoreSetPriority(cpuCore, 0);
    }
    else {
        CpuCoreSetPriority(
                cpuCore,
                61 - SchedulerObjectGetQueue(
                        ThreadSchedulerHandle(thread)
                )
        );
    }
    cpuCore->CurrentThread = thread;
}

Thread_t*
CpuCoreCurrentThread(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return cpuCore->CurrentThread;
}

Thread_t*
CpuCoreIdleThread(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return &cpuCore->IdleThread;
}

Scheduler_t*
CpuCoreScheduler(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return &cpuCore->Scheduler;
}

void
CpuCoreSetInterruptContext(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ Context_t*       context)
{
    if (!cpuCore) {
        return;
    }
    cpuCore->InterruptRegisters = context;
}

Context_t*
CpuCoreInterruptContext(
        _In_ SystemCpuCore_t* cpuCore)
{
    if (!cpuCore) {
        return NULL;
    }
    return cpuCore->InterruptRegisters;
}
