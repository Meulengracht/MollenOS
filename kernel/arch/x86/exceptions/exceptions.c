/**
 * Copyright 2023, Philip Meulengracht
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
 */

//#define __TRACE

#include <arch/thread.h>
#include <arch/utils.h>
#include <x86/memory.h>
#include <x86/usercopy.h>
#include <assert.h>
#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include <os/types/register.h>
#include <memoryspace.h>
#include <threading.h>
#include "tss.h"

// The error code of a page fault. The CPU sets PAGE_FAULT_FETCH only while EFER.NXE or
// CR4.SMEP is on. A fetch looks like a read otherwise.
#define PAGE_FAULT_PRESENT  0x1  // The page was present, and the access was refused
#define PAGE_FAULT_WRITE    0x2  // The access was a write
#define PAGE_FAULT_USER     0x4  // The access came from user mode
#define PAGE_FAULT_RESERVED 0x8  // An entry has a bit set that must be zero
#define PAGE_FAULT_FETCH    0x10 // The access was an instruction fetch

extern reg_t __getcr2(void);

static void
HardFault(
    _In_ Context_t*  context,
    _In_ const char* exception,
    _In_ uintptr_t   pfAddress)
{
    uintptr_t    physicalBase = 0;
    unsigned int attributes   = 0;

    // This always ends in DebugPanic. Switch the log now, so the fault details
    // below are printed even if the fault happened while the log lock was held.
    LogEnterPanicMode();

    ERROR(
            "%s ocurred, error-code: %" PRIuIN ", at address: 0x%" PRIxIN "",
            exception, context->ErrorCode, CONTEXT_IP(context)
    );

    // Was it a page-fault?
    if (context->Irq == 14) {
        // The PAGE_FAULT_* bits tell what the error code means
        DEBUG("address which could not be accessed: 0x%" PRIxIN "", pfAddress);
        if (GetMemorySpaceMapping(GetCurrentMemorySpace(), pfAddress, 1, &physicalBase) == OS_EOK) {
            GetMemorySpaceAttributes(GetCurrentMemorySpace(), pfAddress, PAGE_SIZE, &attributes);
            DEBUG("existing mapping for address: 0x%" PRIxIN "", physicalBase);
            DEBUG("existing attribs for address: 0x%" PRIxIN "", attributes);
        }
    }
    else if (context->Irq == 8) {
        // A kernel stack that overflows runs into its guard page. The CPU cannot store
        // the page fault there and raises a double fault instead.
        ERROR("address of the last page fault: 0x%" PRIxIN "", pfAddress);
    }
    ArchThreadContextDump(context);
    DebugPanic(FATAL_SCOPE_KERNEL, context, "FATAL EXCEPTION OCCURRED");
}

static bool
__HandleDivideByZero(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGFPE, 0, NULL, NULL);
    return true;
}

static bool
__HandleSingleStep(
        _In_ Context_t* context)
{
    if (DebugSingleStep(context) == OS_EOK) {
        // Re-enable single-step
    }
    return true;
}

static bool
__HandleBreakpoint(
        _In_ Context_t* context)
{
    DebugBreakpoint(context);
    return true;
}

static bool
__HandleOverflow(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGSEGV, 0, NULL, NULL);
    return true;
}

static bool
__HandleBoundRangeExceeded(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGSEGV, 0, NULL, NULL);
    return true;
}

static bool
__HandleIllegalOpcode(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGILL, 0, NULL, NULL);
    return true;
}

static bool
__HandleDeviceNotAvailable(
        _In_ Context_t* context)
{
    // The CPU raises this when code uses the x87 or vector registers while TS or EM is
    // set in the control register CR0. The kernel clears both when a core starts and
    // never sets them, as the registers are loaded at every thread switch.
    if (IS_KERNEL_CODE(CONTEXT_IP(context))) {
        DebugPanic(
            FATAL_SCOPE_KERNEL,
            context,
            "Device not available at address 0x%" PRIxIN ": CR0.TS or CR0.EM is set, or kernel code raised it",
            CONTEXT_IP(context)
        );
        return true;
    }

    // No cause is left in user code, as a program cannot call the vector itself (idt.c). A
    // signal is still better than a stopped kernel.
    SignalExecuteLocalThreadTrap(context, SIGFPE, 0, NULL, NULL);
    return true;
}

static bool
__HandleSegmentNotPresent(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGSEGV, 0, NULL, NULL);
    return true;
}

static bool
__HandleStackSegmentFault(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGSEGV, 0, NULL, NULL);
    return true;
}

static bool
__HandleGeneralProtectionFault(
        _In_ Context_t* context)
{
    SystemCpuCore_t* core   = CpuCoreCurrent();
    Thread_t*        thread = CpuCoreCurrentThread(core);
    MemorySpace_t*   memorySpace;
    if (thread == NULL) {
        return false;
    }

    // A port access can fault because this core's TSS still holds an old copy
    // of the process's I/O map, when another thread of the process acquired
    // the port on a different core. Copy the map and run the instruction again
    // (tss.c).
    memorySpace = ThreadMemorySpace(thread);
    if (memorySpace != NULL &&
        TssUpdateOnFault(context, CpuCorePlatformBlock(core), (uint8_t*)memorySpace->PlatformData.TssIoMap)) {
        return true;
    }

    ERROR("%s: FAULT: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN,
          thread != NULL ? ThreadName(thread) : "Null",
          context->ErrorCode, CONTEXT_IP(context), CONTEXT_SP(context));
    SignalExecuteLocalThreadTrap(context, SIGSEGV, 0, NULL, NULL);
    return true;
}

// Ends an instruction fetch that is not allowed. The program gets a signal, and the kernel
// stops. attributes are the ones of the page.
static bool
__RefuseFetch(
        _In_ Context_t*   context,
        _In_ Thread_t*    thread,
        _In_ uintptr_t    address,
        _In_ unsigned int attributes)
{
    if (context->ErrorCode & PAGE_FAULT_USER) {
        ERROR("%s: EXECUTE_ACCESS_VIOLATION: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN "",
              ThreadName(thread), address, context->ErrorCode, CONTEXT_IP(context));
        SignalExecuteLocalThreadTrap(context, SIGSEGV, SIGNAL_FLAG_PAGEFAULT, (void*)address, (void*)OSPAGEFAULT_RESULT_FAULT);
        return true;
    }

    // The instruction is the one that could not be fetched, so both addresses are mostly the
    // same. The stack in the dump that follows shows where the kernel came from.
    ERROR("%s: EXECUTE_ACCESS_VIOLATION: kernel ran %s: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN "",
          ThreadName(thread), (attributes & MAPPING_USERSPACE) ? "program memory" : "memory that is no code",
          address, context->ErrorCode, CONTEXT_IP(context));
    return false;
}

static bool
__HandlePageFault(
        _In_ Context_t* context)
{
    uintptr_t address = (uintptr_t)__getcr2();
    Thread_t* thread  = CpuCoreCurrentThread(CpuCoreCurrent());
    if (thread == NULL) {
        return false;
    }

    // A reserved bit in an entry means that the page tables are damaged. No access can be
    // trusted then, so the kernel stops, also when a program made the access. The CPU looks
    // at these bits in present entries only. Some old CPUs report the bit without
    // PAGE_FAULT_PRESENT for a page that is just missing, so both must be set.
    if ((context->ErrorCode & PAGE_FAULT_PRESENT) && (context->ErrorCode & PAGE_FAULT_RESERVED)) {
        ERROR("%s: RESERVED_BIT_VIOLATION: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN "",
              ThreadName(thread), address, context->ErrorCode, CONTEXT_IP(context));
        return false;
    }

    // A copy between the kernel and a program ends with an error when a page of the program
    // cannot be used. This must come first, as the code below stops the kernel for that.
    if (!(context->ErrorCode & (PAGE_FAULT_USER | PAGE_FAULT_FETCH)) &&
        X86UserCopyHandleFault(context, address, (context->ErrorCode & PAGE_FAULT_WRITE) != 0)) {
        return true;
    }

    // Debug the error code
    if (context->ErrorCode & PAGE_FAULT_PRESENT) {
        // Page access violation for a page that was present
        unsigned int attributes = 0;
        int          invalidProtectionLevel;
        oserr_t      oserr;

        oserr = GetMemorySpaceAttributes(GetCurrentMemorySpace(), address, PAGE_SIZE, &attributes);
        if (oserr != OS_EOK) {
            // Another thread has removed the mapping by now. Nothing is allowed there.
            attributes = 0;
        }
        invalidProtectionLevel = (context->ErrorCode & PAGE_FAULT_USER) && (attributes & MAPPING_USERSPACE) == 0;

        if (invalidProtectionLevel) {
            ERROR("%s: ACCESS_VIOLATION: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN "",
                  thread != NULL ? ThreadName(thread) : "Null",
                  address, context->ErrorCode, CONTEXT_IP(context));
            if (context->ErrorCode & PAGE_FAULT_USER) {
                SignalExecuteLocalThreadTrap(context, SIGSEGV, SIGNAL_FLAG_PAGEFAULT, (void*)address, NULL);
                return true;
            }
        } else if (context->ErrorCode & PAGE_FAULT_WRITE) {
            // Write access, so lets verify that write attributes are set, if they
            // are not, then the thread tried to write to read-only memory
            if (attributes & MAPPING_READONLY) {
                // If it was a user-process, kill it, otherwise fall through to kernel crash
                ERROR("%s: WRITE_ACCESS_VIOLATION: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN "",
                      thread != NULL ? ThreadName(thread) : "Null",
                      address, context->ErrorCode, CONTEXT_IP(context));
                if (context->ErrorCode & PAGE_FAULT_USER) {
                    SignalExecuteLocalThreadTrap(context, SIGSEGV, SIGNAL_FLAG_PAGEFAULT, (void*)address, NULL);
                    return true;
                }
            } else {
                // Invalidate the address and return
                CpuInvalidateMemoryCache((void*)address, GetMemorySpacePageSize());
                return true;
            }
        } else if (context->ErrorCode & PAGE_FAULT_FETCH) {
            // The entry can allow it by now, as another thread may have changed the rights.
            // This core still had the old copy of the entry then, so drop it and try again.
            // The kernel must never execute a page of a program.
            bool isKernelFetch = !(context->ErrorCode & PAGE_FAULT_USER);
            if (!(attributes & MAPPING_EXECUTABLE) || (isKernelFetch && (attributes & MAPPING_USERSPACE))) {
                return __RefuseFetch(context, thread, address, attributes);
            }
            CpuInvalidateMemoryCache((void*)address, GetMemorySpacePageSize());
            return true;
        } else if (context->ErrorCode & PAGE_FAULT_USER) {
            // A program may read each of its pages, so only an old copy of the entry can
            // refuse this. The CPU does that once at most.
            CpuInvalidateMemoryCache((void*)address, GetMemorySpacePageSize());
            return true;
        } else {
            // Read access violation, but this kernel does not map pages without
            // read access, so something terrible has happened. Fall through to kernel crash
            ERROR("%s: READ_ACCESS_VIOLATION: 0x%" PRIxIN ", 0x%" PRIxIN ", 0x%" PRIxIN "",
                  thread != NULL ? ThreadName(thread) : "Null",
                  address, context->ErrorCode, CONTEXT_IP(context));
        }
    } else {
        // Page was not present, this could be because of lazy-comitting, lets try
        // to fix it by comitting the address.
        if ((context->ErrorCode & PAGE_FAULT_FETCH) && !(context->ErrorCode & PAGE_FAULT_USER)) {
            // Code of the kernel is always present, so the kernel has jumped to a wrong address.
            // Do not commit a page for it, and do not blame the program that runs.
            unsigned int attributes = 0;

            if (GetMemorySpaceAttributes(GetCurrentMemorySpace(), address, PAGE_SIZE, &attributes) != OS_EOK) {
                attributes = 0; // There is no page table for the address
            }
            return __RefuseFetch(context, thread, address, attributes);
        } else if (address < 0x1000) {
            // The first page of memory is left as a NULL catcher, in this case there is no fix and we
            // should only attempt to fix this by executing a trap
            SignalExecuteLocalThreadTrap(context, SIGSEGV, SIGNAL_FLAG_PAGEFAULT, (void*)address, (void*)OSPAGEFAULT_RESULT_FAULT);
        } else {
            enum OSPageFaultCode result;

            // A reservation keeps the rights of the page. Do not commit a page for a fetch that
            // is refused anyway. An address without any entry has no attributes.
            if (context->ErrorCode & PAGE_FAULT_FETCH) {
                unsigned int attributes = 0;
                oserr_t      oserr;

                oserr = GetMemorySpaceAttributes(GetCurrentMemorySpace(), address, PAGE_SIZE, &attributes);
                if (oserr == OS_EOK && attributes != 0 && !(attributes & MAPPING_EXECUTABLE)) {
                    return __RefuseFetch(context, thread, address, attributes);
                }
            }

            result = DebugPageFault(context, address);
            if (result != OSPAGEFAULT_RESULT_MAPPED) {
                SignalExecuteLocalThreadTrap(context, SIGSEGV, SIGNAL_FLAG_PAGEFAULT, (void*)address, (void*)result);
            }
        }
        return true;
    }
    return false;
}

static bool
__HandleFPUException(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGFPE, 0, NULL, NULL);
    return true;
}

static bool
__HandleSIMDException(
        _In_ Context_t* context)
{
    SignalExecuteLocalThreadTrap(context, SIGFPE, 0, NULL, NULL);
    return true;
}

#define __XHANDLER_COUNT 20U

static const char* g_unknownStr = "unknown exception";
static struct {
    bool       (*handler)(Context_t*);
    const char* description;
} g_handlers[__XHANDLER_COUNT] = {
        { __HandleDivideByZero, "divison by zero exception" },
        { __HandleSingleStep, "single-step exception" },
        { NULL, "nmi exception" },
        { __HandleBreakpoint, "breakpoint exception" },
        { __HandleOverflow, "overflow exception" },
        { __HandleBoundRangeExceeded, "bound-range exceeded exception" },
        { __HandleIllegalOpcode, "illegal opcode exception" },
        { __HandleDeviceNotAvailable, "device not available exception" },
        { NULL, "double-fault exception" },
        { NULL, "coprocessor segment overrun exception" },
        { NULL, "invalid tss exception" },
        { __HandleSegmentNotPresent, "segment not present exception" },
        { __HandleStackSegmentFault, "stack segment exception" },
        { __HandleGeneralProtectionFault, "general protection exception" },
        { __HandlePageFault, "page fault exception" },
        { NULL, "unknown exception" },
        { __HandleFPUException, "fpu floating point exception" },
        { NULL, "unknown exception" },
        { NULL, "unknown exception" },
        { __HandleSIMDException, "simd floating point exception" },
};

void
ExceptionEntry(
    _In_ Context_t* context)
{
    const char* description = g_unknownStr;

    if (context->Irq < __XHANDLER_COUNT) {
        if (g_handlers[context->Irq].handler != NULL) {
            if (g_handlers[context->Irq].handler(context)) {
                return;
            }
        }
        description = g_handlers[context->Irq].description;
    }
    HardFault(context, description, (uintptr_t)__getcr2());
}
