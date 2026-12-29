/**
 * MollenOS
 *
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
 *
 * X86 Common Threading Interface
 * - Contains shared x86 threading routines
 */
#define __MODULE "XTIF"
//#define __TRACE

#include <component/cpu.h>
#include <arch/cpu.h>
#include <x86/layout.h>
#include <arch/thread.h>
#include <arch/x86/arch.h>
#include <x86/apic.h>
#include <x86/cpu.h>
#include <os/tls.h>
#include <threading.h>
#include <interrupts/interrupts.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>

#include <assert.h>

#include <x86/gdt.h>

#define X86_THREAD_UPDATETLS 0x1

extern void load_fpu(uintptr_t *buffer);
extern void load_fpu_extended(uintptr_t *buffer, uint32_t groups);
extern void save_fpu(uintptr_t *buffer);
extern void save_fpu_extended(uintptr_t *buffer, uint32_t groups);
extern void _yield(void);

static const X86ExtendedState_t*
__GetExtendedState(void)
{
    return &GetMachine()->Processor.PlatformData.ExtendedState;
}

// Tells whether a thread runs user code now or later. Kernel code does not use the
// floating point and vector registers, so only such a thread has values in them.
//
// ThreadCreate sets the run mode before the thread is queued, and nothing changes it
// afterwards. A user thread starts in kernel code and already has the mode there. The
// idle threads, the kernel's own threads and the forked thread of a system call have the
// mode THREADING_KERNELMODE and never return to user code.
static int
__HasUserCode(
    _In_ Thread_t* thread)
{
    return THREADING_RUNMODE(ThreadFlags(thread)) == THREADING_USERMODE;
}

oserr_t
ArchThreadInitialize(
    _In_ Thread_t* thread)
{
    ArchThreadBlock_t* threadData = ThreadPlatformBlock(thread);
    oserr_t                oserr;

    if (!threadData) {
        return OS_EINVALPARAMS;
    }

    // Are we creating the idle thread? Then perform some additional setup for the core
    if (ThreadFlags(thread) & THREADING_IDLE) {
        SystemCpuCore_t* currentCore = GetProcessorCore(ArchProcessorCoreId());
        oserr = TssInitialize(CpuCorePlatformBlock(currentCore));
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    threadData->Flags = X86_THREAD_UPDATETLS;

    // Every thread gets an area. ThreadCreate can still change the run mode to user mode
    // after this call, so a thread without user code cannot be told here.
    oserr = X86ExtendedStateCreateArea(&threadData->MathBuffer);
    if (oserr != OS_EOK) {
        ERROR("ArchThreadInitialize: cannot create the register save area: %u", oserr);
    }
    return oserr;
}

oserr_t
ArchThreadDestroy(
    _In_ Thread_t* thread)
{
    ArchThreadBlock_t* threadData = ThreadPlatformBlock(thread);
    if (!threadData) {
        return OS_EINVALPARAMS;
    }

    if (threadData->MathBuffer) {
        kfree(threadData->MathBuffer);
    }
    return OS_EOK;
}

void
ArchThreadSetUserTls(
    _In_ Thread_t* thread,
    _In_ uintptr_t tlsAddress)
{
    (void)thread;
    (void)tlsAddress;
}

void
ArchThreadYield(void)
{
    // Never yield in interrupt handlers, could cause wierd stuff to happen
    // instead keep track of how nested we are, flag for yield and do it on the way
    // out of last nesting to ensure we've run all interrupt handlers
    if (InterruptGetActiveStatus()) {
        if (ThreadIsCurrentIdle(ArchProcessorCoreId())) {
            oserr_t osStatus = ApicSendInterrupt(InterruptTarget_SELF, UUID_INVALID, INTERRUPT_SCHEDULER);
            if (osStatus != OS_EOK) {
                FATAL(FATAL_SCOPE_KERNEL, "Failed to deliver IPI signal");
            }
        }
    }
    else {
        _yield();
    }
}

void
ArchThreadLeave(
    _In_ Thread_t* thread)
{
    ArchThreadBlock_t*    threadData = ThreadPlatformBlock(thread);
    const X86ExtendedState_t* state      = __GetExtendedState();
    assert(threadData != NULL);

    // The registers still hold the values of the thread, as kernel code does not use
    // them. They are saved before the scheduler may give the thread to another core.
    if (__HasUserCode(thread)) {
        if (state->Method == X86_STATE_SAVE_XSAVE) {
            save_fpu_extended((uintptr_t*)threadData->MathBuffer, state->Groups);
        }
        else {
            save_fpu((uintptr_t*)threadData->MathBuffer);
        }
    }
}

void
ArchThreadEnter(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ Thread_t*        thread)
{
    ArchCpuCoreBlock_t*   coreBlock   = CpuCorePlatformBlock(cpuCore);
    ArchThreadBlock_t*    threadData  = ThreadPlatformBlock(thread);
    MemorySpace_t*            memorySpace = ThreadMemorySpace(thread);
    const X86ExtendedState_t* state       = __GetExtendedState();

    // Load thread-specific resources
    MemorySpaceSwitch(memorySpace);

    if (threadData->Flags & X86_THREAD_UPDATETLS) {
        threadData->Flags &= ~X86_THREAD_UPDATETLS;
        __set_reserved(0, (uintptr_t)cpuCore);
    }
    
    TssUpdateIo(coreBlock, (uint8_t*)memorySpace->PlatformData.TssIoMap);
    TssUpdateThreadStack(coreBlock, (uintptr_t)ThreadContext(thread, THREADING_CONTEXT_LEVEL0));

    // Load the registers at every switch. Waiting for their first use would cost an
    // exception for nearly every thread, and would leave the values of the last thread
    // in the core until then. A thread without user code leaves the registers alone.
    if (__HasUserCode(thread)) {
        if (state->Method == X86_STATE_SAVE_XSAVE) {
            load_fpu_extended((uintptr_t*)threadData->MathBuffer, state->Groups);
        }
        else {
            load_fpu((uintptr_t*)threadData->MathBuffer);
        }
    }
}
