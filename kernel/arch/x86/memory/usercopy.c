/**
 * Copyright 2026, Philip Meulengracht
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
 * Copies between kernel memory and the memory of a program
 * - The routines are in memory/usercopy.s of each word size. This file calls them and finds
 *   out whether a page fault came from one of them.
 */

#define __MODULE "UCPY"

#include <arch/mmu.h>
#include <x86/usercopy.h>
#include <debug.h>
#include <memoryspace.h>
#include <stdatomic.h>

// The bit in the error code of a page fault that says a protection key refused the access. A
// key is a number in the entry of a page, and a register says what each key allows.
#define __PAGE_FAULT_KEY 0x20

// The flag of the saved CPU flags that says that interrupts were on.
#define __FLAG_INTERRUPTS 0x200

// The routines of memory/usercopy.s, and the labels around their instructions that touch the
// memory of a program. They return 0, or 1 when a page could not be used.
extern int        CopyUserMayFill(void*, const void*, size_t);
extern const char CopyUserMayFillBegin[];
extern const char CopyUserMayFillEnd[];
extern const char CopyUserMayFillExit[];
extern int        CopyUserMustNotFill(void*, const void*, size_t);
extern const char CopyUserMustNotFillBegin[];
extern const char CopyUserMustNotFillEnd[];
extern const char CopyUserMustNotFillExit[];

static oserr_t
__CopyUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    int failed;

    // x86 has no instructions for an access with the rights of a program, so both
    // directions use the same routine.
    if (mayFill) {
        failed = CopyUserMayFill(destination, source, length);
    } else {
        failed = CopyUserMustNotFill(destination, source, length);
    }
    return failed ? OS_EINVALPARAMS : OS_EOK;
}

oserr_t
ArchCopyFromUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    return __CopyUser(destination, source, length, mayFill);
}

oserr_t
ArchCopyToUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    return __CopyUser(destination, source, length, mayFill);
}

static bool
__AreInterruptsOn(
    _In_ const Context_t* context)
{
#if defined(__i386__)
    return (context->Eflags & __FLAG_INTERRUPTS) != 0;
#else
    return (context->Rflags & __FLAG_INTERRUPTS) != 0;
#endif
}

static bool
__IsBetween(
    _In_ uintptr_t   address,
    _In_ const char* begin,
    _In_ const char* end)
{
    return address >= (uintptr_t)begin && address < (uintptr_t)end;
}

bool
X86UserCopyHandleFault(
    _InOut_ Context_t* context,
    _In_    uintptr_t  address,
    _In_    bool       isWrite)
{
    static _Atomic(int) reported = 0;
    uintptr_t           instruction = CONTEXT_IP(context);
    uintptr_t           exit;
    bool                mayFill = false;

    if (__IsBetween(instruction, CopyUserMayFillBegin, CopyUserMayFillEnd)) {
        exit = (uintptr_t)CopyUserMayFillExit;
        mayFill = true;
    } else if (__IsBetween(instruction, CopyUserMustNotFillBegin, CopyUserMustNotFillEnd)) {
        exit = (uintptr_t)CopyUserMustNotFillExit;
    } else {
        return false;
    }

    // The kernel side of the copy can fault too. That is an error of the kernel, and must not
    // look like a bad pointer of the program.
    if (!MemorySpaceIsUserRange(address, 1)) {
        return false;
    }

    // Filling a page can sleep. Interrupts are off when the caller holds a spinlock, so it had
    // to use the other routine.
    if (mayFill && !__AreInterruptsOn(context)) {
        if (atomic_exchange(&reported, 1) == 0) {
            ERROR("X86UserCopyHandleFault: a copy that may fill pages runs with interrupts off, address 0x%" PRIxIN,
                  address);
        }
        mayFill = false;
    }

    // The key of a page does not show in its attributes. The page looks good, and the access
    // would be repeated without an end.
    if ((context->ErrorCode & __PAGE_FAULT_KEY) ||
        !MemorySpaceResolveCopyFault(context, address, isWrite, mayFill)) {
        CONTEXT_IP(context) = exit;
    }
    return true;
}
