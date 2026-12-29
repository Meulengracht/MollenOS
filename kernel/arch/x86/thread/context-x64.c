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
 * X86-64 Thread Contexts
 */

#define __MODULE "context"
//#define __TRACE

#include <arch/thread.h>
#include <assert.h>
#include <x86/cpu.h>
#include <x86/memory.h>
#include <x86/gdt.h>
#include <debug.h>
#include <heap.h>
#include <log.h>
#include <memoryspace.h>
#include <stack_cache.h>
#include <string.h>
#include <threading.h>

//Identifier to detect newly reset stacks
#define CONTEXT_RESET_IDENTIFIER 0xB00B1E5

///////////////////////////
// LEVEL0 CONTEXT
// Because signals are not supported for kernel threads/contexts we do not
// need to support the PushInterceptor functionality, and thus we do not need
// nor can we actually provide seperation
//      top (stack)
// |  shadow-space   |
// |-----------------|
// |  return-address |
// |-----------------|
// |    context_t    |
// |                 |
// |-----------------|
//
// LEVEL1 && SIGNAL CONTEXT
// Contexts (runtime stacks) are created and located two different places
// within a single page. The layout looks like this. This layout is only
// valid on stack creation, and no longer after first used
//      top (stack)
// |  shadow-space   |
// |-----------------|
// |  return-address |--|--- points to fixed address to detect end of signal handling
// |-----------------|  |
// |      rcx        |  |
// |      rdx        |  |
// |      r8         |  |
// |-----------------|  |
// |    empty-space  |  |
// |                 |  |
// |                 |  |
// |                 |  |
// |                 |  | User-esp points to the base of the stack
// |-----------------|  |
// |    context_t    |  |
// |                 |--|
// |-----------------|  
// By doing this we can support adding interceptors when creating a new
// context, for handling signals this is effective.

oserr_t
ArchThreadContextPushInterceptor(
    _In_ Context_t* context,
    _In_ uintptr_t  temporaryStack,
    _In_ uintptr_t  address,
    _In_ uintptr_t  argument0,
    _In_ uintptr_t  argument1,
    _In_ uintptr_t  argument2)
{
    Context_t saved;
    uintptr_t returnAddress;
    uintptr_t frame;
    oserr_t   status;

    TRACE("[context] [push_interceptor] stack 0x%" PRIxIN ", address 0x%" PRIxIN ", rip 0x%" PRIxIN,
          temporaryStack, address, context->Rip);

    // The interrupted instruction pointer is pushed on the thread's own stack,
    // so the interceptor returns to it. The saved context goes on the selected
    // stack. Both stack pointers come from userspace, so check them before
    // subtracting and only write through the checked user copy.
    if (context->UserRsp < sizeof(context->Rip)) {
        return OS_EINVALPARAMS;
    }

    returnAddress = context->UserRsp - sizeof(context->Rip);

    frame = temporaryStack ? temporaryStack : returnAddress;
    if (frame < sizeof(Context_t)) {
        return OS_EINVALPARAMS;
    }
    frame -= sizeof(Context_t);

    status = MemorySpaceTryCopyToUser(
        (void*)returnAddress,
        &context->Rip,
        sizeof(context->Rip)
    );
    if (status != OS_EOK) {
        return status;
    }

    // The saved copy already has the return address pushed.
    // The active context is only changed once both writes have succeeded.
    saved = *context;
    saved.UserRsp = returnAddress;
    status = MemorySpaceTryCopyToUser((void*)frame, &saved, sizeof(Context_t));
    if (status != OS_EOK) {
        return status;
    }

    context->Rip     = address;
    context->Rcx     = frame;
    context->Rdx     = argument0;
    context->R8      = argument1;
    context->R9      = argument2;
    context->UserRsp = frame;
    return OS_EOK;
}

void
ArchThreadContextReset(
    _In_ Context_t* context,
    _In_ int        contextType,
    _In_ uintptr_t  address,
    _In_ uintptr_t  argument)
{
    uint64_t codeSegment  = 0;
    uint64_t stackSegment = 0;
    uint64_t rbpInitial   = ((uint64_t)context + sizeof(Context_t));
    TRACE("[ArchThreadContextReset] %i: 0x%llx", contextType, context);
	
	// Reset context
    memset(context, 0, sizeof(Context_t));

	// Select proper segments based on context type and run-mode
	if (contextType == THREADING_CONTEXT_LEVEL0) {
        codeSegment  = GDT_KCODE_SEGMENT;
        stackSegment = GDT_KDATA_SEGMENT;
	}
	else if (contextType == THREADING_CONTEXT_LEVEL1 || contextType == THREADING_CONTEXT_SIGNAL) {
        codeSegment  = GDT_UCODE_SEGMENT + 0x03;
        stackSegment = GDT_UDATA_SEGMENT + 0x03;

		// Either initialize the ring3 stuff or zero out the values
	    context->Rax = CONTEXT_RESET_IDENTIFIER;
    }
	else {
		FATAL(FATAL_SCOPE_KERNEL, "ArchThreadContextCreate::INVALID ContextType(%" PRIiIN ")", contextType);
	}

	// Setup segments for the stack
    context->Rbp = rbpInitial;

	// Setup entry, eflags and the code segment
	context->Rip     = address;
    context->Rflags  = CPU_EFLAGS_DEFAULT;
    context->Cs      = codeSegment;
    context->UserRsp = (uint64_t)&context->ReturnAddress;
    context->UserSs  = stackSegment;

    // Setup arguments
    context->Rcx = argument;
}

static void
__GetContextFlags(
        _In_  int           contextType,
        _Out_ unsigned int* placementFlagsOut,
        _Out_ unsigned int* memoryFlagsOut)
{
    unsigned int placementFlags = 0;
    unsigned int memoryFlags    = MAPPING_DOMAIN | MAPPING_STACK;

    if (contextType == THREADING_CONTEXT_LEVEL0) {
        placementFlags = MAPPING_VIRTUAL_GLOBAL;
    } else if (contextType == THREADING_CONTEXT_LEVEL1 || contextType == THREADING_CONTEXT_SIGNAL) {
        placementFlags = MAPPING_VIRTUAL_THREAD;
        memoryFlags |= MAPPING_USERSPACE;
    }
    else {
        FATAL(FATAL_SCOPE_KERNEL, "__GetContextFlags invalid contextType=%i", contextType);
    }

    *placementFlagsOut = placementFlags;
    *memoryFlagsOut = memoryFlags;
}

static oserr_t
__AllocateStackInMemory(
        _In_  unsigned int placementFlags,
        _In_  unsigned int memoryFlags,
        _In_  size_t       contextReservedSize,
        _In_  size_t       contextComittedSize,
        _Out_ uintptr_t*   contextAddressOut)
{
    MemorySpace_t* memorySpace = GetCurrentMemorySpace();
    vaddr_t        contextAddress;
    paddr_t*       contextPhysicalAddresses;
    oserr_t        oserr;

    if (contextReservedSize == 0 || contextReservedSize % PAGE_SIZE != 0) {
        return OS_EINVALPARAMS;
    }

    if (contextComittedSize == 0 || contextComittedSize > contextReservedSize) {
        return OS_EINVALPARAMS;
    }

    // The reservation is page aligned, so rounding cannot exceed it.
    contextComittedSize = (contextComittedSize + PAGE_SIZE - 1) & PAGE_MASK;

    // Stack mappings return the top and reserve an unmapped guard page below.
    oserr = MemorySpaceMap(
        memorySpace,
        &(struct MemorySpaceMapOptions) {
            .Length = contextReservedSize,
            .Flags = memoryFlags,
            .PlacementFlags = placementFlags
        },
        &contextAddress
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Allocate enough space to store physical addresses
    contextPhysicalAddresses = kmalloc((contextComittedSize / PAGE_SIZE) * sizeof(paddr_t));
    if (contextPhysicalAddresses == NULL) {
        oserr = OS_EOOM;
        goto error;
    }

    oserr = MemorySpaceCommit(
        memorySpace,
        contextAddress - contextComittedSize,
        contextPhysicalAddresses,
        contextComittedSize,
        0,
        0
    );
    kfree(contextPhysicalAddresses);
    if (oserr != OS_EOK) {
        goto error;
    }

    *contextAddressOut = contextAddress;
    return OS_EOK;

error:
    MemorySpaceUnmap(
        memorySpace,
        contextAddress - contextReservedSize,
        contextReservedSize
    );
    return oserr;
}

// Kernel stacks of the default size come from the stack cache when it has
// one. A cached stack is already mapped and fully committed. Every other
// stack is mapped and committed by __AllocateStackInMemory.
static oserr_t
__AllocateStack(
    _In_  int        contextType,
    _In_  size_t     contextReservedSize,
    _In_  size_t     contextComittedSize,
    _Out_ uintptr_t* contextAddressOut)
{
    unsigned int placementFlags;
    unsigned int memoryFlags;
    oserr_t      oserr;

    if (contextType == THREADING_CONTEXT_LEVEL0) {
        oserr = StackCacheAllocate(contextReservedSize, contextAddressOut);
        if (oserr == OS_EOK) {
            return OS_EOK;
        } else if (oserr != OS_ENOENT) {
            // OS_ENOENT means the cache has no stack of this size. Map a new one.
            ERROR("__AllocateStack: stack cache failed with %u", oserr);
            return oserr;
        }
    }

    __GetContextFlags(contextType, &placementFlags, &memoryFlags);
    return __AllocateStackInMemory(
        placementFlags,
        memoryFlags,
        contextReservedSize,
        contextComittedSize,
        contextAddressOut
    );
}

Context_t*
ArchThreadContextIdle(void)
{
    Context_t*  idleContext;
    Context_t** currentStack = &idleContext;
    uintptr_t   stackAligned;

    // The way we currently calculate the stack-top is by block-aligning it. We expect
    // the stack to be block-aligned, and this probably *does not hold true* for all architectures.
    // For our current architectures we expect this
    stackAligned = (uintptr_t)currentStack & PAGE_MASK;
    stackAligned += PAGE_SIZE;
    stackAligned -= sizeof(Context_t);
    return (Context_t*)stackAligned;
}

Context_t*
ArchThreadContextCreate(
    _In_ int    contextType,
    _In_ size_t contextSize)
{
    oserr_t   oserr;
    uintptr_t contextAddress;
    size_t    committedSize = PAGE_SIZE;

    // Kernel stacks must be fully committed as we use the kernel
    // stacks for dealing with page-faults.
    if (contextType == THREADING_CONTEXT_LEVEL0) {
        committedSize = contextSize;
    }

    oserr = __AllocateStack(
        contextType,
        contextSize,
        committedSize,
        &contextAddress
    );
    if (oserr != OS_EOK) {
        ERROR("ArchThreadContextCreate: failed to allocate memory for stack");
        return NULL;
    }

    contextAddress -= sizeof(Context_t);
	return (Context_t*)contextAddress;
}

static uintptr_t
__FixupAddress(
        _In_ uintptr_t address,
        _In_ uintptr_t originalStackTop,
        _In_ uintptr_t newStackTop)
{
    uintptr_t offset = originalStackTop - address;
    return newStackTop - offset;
}

oserr_t
ArchThreadContextFork(
        _In_  Context_t*  baseContext,
        _In_  Context_t*  returnContext,
        _In_  int         contextType,
        _In_  size_t      contextSize,
        _Out_ Context_t** baseContextOut,
        _Out_ Context_t** contextOut)
{
    oserr_t      oserr;
    uintptr_t    contextAddress;
    Context_t*   newContext;
    uintptr_t    stackTop   = (uintptr_t)baseContext + sizeof(Context_t);
    uintptr_t    newStackTop;
    uintptr_t    stack      = CONTEXT_SP(returnContext);
    size_t       stackUsage = stackTop - stack;
    size_t       committedSize;

    TRACE("ArchThreadContextFork(stackTop=0x%llx, stack=0x%llx, stackUsage=0x%llx)",
          stackTop, stack, stackUsage);

    if (contextSize < sizeof(Context_t)) {
        return OS_EINVALPARAMS;
    }

    if (stack > stackTop || stackUsage > contextSize - sizeof(Context_t)) {
        return OS_EINVALPARAMS;
    }

    if (contextType == THREADING_CONTEXT_LEVEL0) {
        // Kernel stacks must be fully committed as we use the kernel
        // stacks for dealing with page-faults.
        committedSize = contextSize;
    } else {
        // Take extra space for the new context if needed
        committedSize = stackUsage + sizeof(Context_t);
    }

    oserr = __AllocateStack(
        contextType,
        contextSize,
        committedSize,
        &contextAddress
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    // contextAddress now points to the top of the stack
    newStackTop    = contextAddress;  // save it for fix ups
    contextAddress -= stackUsage;     // point to bottom

    // Now we copy from <stack> to <contextAddress>
    memcpy((void*)contextAddress, (const void*)stack, stackUsage);

    // And then, finally, we must set up a new context on top of this, which when unwound
    // somehow lands us back at the caller function. This is where the <returnContext> comes
    // into play, except we need to fix up the stack pointers in it
    contextAddress -= sizeof(Context_t);
    memcpy((void*)contextAddress, returnContext, sizeof(Context_t));

    // Fix up the stack pointers, which must not be their original values
    newContext = (Context_t*)contextAddress;
    newContext->Rbp = __FixupAddress(returnContext->Rbp, stackTop, newStackTop);
    newContext->Rsp = __FixupAddress(returnContext->Rsp, stackTop, newStackTop);

    // Fixup IRQ values which definitely needs to be reset. It's important that the entire Context_t is
    // consumed, otherwise we will be left with values on the stack, messing up the original stack.
    // TODO: this works on bochs, does it work on real HW?
    newContext->Cs      = GDT_KCODE_SEGMENT;
    newContext->UserRsp = (uint64_t)&newContext->ShadowSpace[4]; // point stack pointer beyond the structure
    newContext->UserSs  = GDT_KDATA_SEGMENT;

    *baseContextOut = (Context_t*)(newStackTop - sizeof(Context_t));
    *contextOut = newContext;
    return OS_EOK;
}

void
ArchThreadContextDestroy(
    _In_ Context_t* context,
    _In_ int        contextType,
    _In_ size_t     contextSize)
{
    uintptr_t contextAddress;
    oserr_t   oserr;

    // do not touch LEVEL1+SIGNAL as they are mapped as thread memory in another space
    if (!context || contextType != THREADING_CONTEXT_LEVEL0) {
        return;
    }

    TRACE("ArchThreadContextDestroy(context=0x%llx, size=0x%llx)", context, contextSize);

    // adjust for size of context_t and then adjust back to base address
    contextAddress  = (uintptr_t)context;
    contextAddress += sizeof(Context_t);
    contextAddress -= contextSize;

    // Keep the stack mapped for the next thread when the cache has room.
    // Otherwise unmap it, which synchronizes the change with every core.
    oserr = StackCacheRelease(contextAddress + contextSize, contextSize);
    if (oserr == OS_EOK) {
        return;
    }
    TRACE("ArchThreadContextDestroy: stack not cached (%u), unmapping it", oserr);

    oserr = MemorySpaceUnmap(
            GetCurrentMemorySpace(),
            contextAddress,
            contextSize
    );
    if (oserr != OS_EOK) {
        ERROR("ArchThreadContextDestroy: failed to unmap stack 0x%" PRIxIN ": %u", contextAddress, oserr);
    }
}

oserr_t
ArchThreadContextDump(
	_In_ Context_t* context)
{
	// Dump general registers
	DEBUG("RAX: 0x%llx, RBX 0x%llx, RCX 0x%llx, RDX 0x%llx",
          context->Rax, context->Rbx, context->Rcx, context->Rdx);
	DEBUG("R8: 0x%llx, R9 0x%llx, R10 0x%llx, R11 0x%llx",
          context->R8, context->R9, context->R10, context->R11);
	DEBUG("R12: 0x%llx, R13 0x%llx, R14 0x%llx, R15 0x%llx",
          context->R12, context->R13, context->R14, context->R15);

	// Dump stack registers
	DEBUG("RSP 0x%llx (UserRSP 0x%llx), RBP 0x%llx, Flags 0x%llx",
          context->Rsp, context->UserRsp, context->Rbp, context->Rflags);
        
    // Dump copy registers
	DEBUG("RIP 0x%llx", context->Rip);
	DEBUG("RSI 0x%llx, RDI 0x%llx", context->Rsi, context->Rdi);

	// Dump IRQ information
	DEBUG("IRQ 0x%llx, ErrorCode 0x%llx, UserSS 0x%llx",
          context->Irq, context->ErrorCode, context->UserSs);
	return OS_EOK;
}
