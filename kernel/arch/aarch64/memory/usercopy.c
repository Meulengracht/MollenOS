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
 * - The routines are in usercopy.S. This file calls them and finds out whether a data abort
 *   came from one of them.
 */
#define __MODULE "UCPY"

#include <arch/mmu.h>
#include <arm64/abi.h>
#include <arm64/cpu.h>
#include <arm64/usercopy.h>
#include <debug.h>
#include <memoryspace.h>
#include <stdatomic.h>

// LDTR and STTR in every size: the bits that are the same, and their value. Bits 9:5 have the
// number of the register that holds the address.
#define __UNPRIVILEGED_MASK     0x3b200c00U
#define __UNPRIVILEGED_VALUE    0x38000800U
#define __ADDRESS_REGISTER(i)   (((i) >> 5) & 31U)

// The routines of usercopy.S, and the labels around their instructions that touch the memory of
// a program. They return 0, or 1 when a page could not be used.
extern int        Arm64CopyFromUserMayFill(void*, const void*, size_t);
extern int        Arm64CopyToUserMayFill(void*, const void*, size_t);
extern const char Arm64CopyMayFillBegin[];
extern const char Arm64CopyMayFillEnd[];
extern const char Arm64CopyMayFillExit[];
extern int        Arm64CopyFromUserMustNotFill(void*, const void*, size_t);
extern int        Arm64CopyToUserMustNotFill(void*, const void*, size_t);
extern const char Arm64CopyMustNotFillBegin[];
extern const char Arm64CopyMustNotFillEnd[];
extern const char Arm64CopyMustNotFillExit[];

oserr_t
ArchCopyFromUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    int failed;

    if (mayFill) {
        failed = Arm64CopyFromUserMayFill(destination, source, length);
    } else {
        failed = Arm64CopyFromUserMustNotFill(destination, source, length);
    }
    return failed ? OS_EINVALPARAMS : OS_EOK;
}

oserr_t
ArchCopyToUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    int failed;

    if (mayFill) {
        failed = Arm64CopyToUserMayFill(destination, source, length);
    } else {
        failed = Arm64CopyToUserMustNotFill(destination, source, length);
    }
    return failed ? OS_EINVALPARAMS : OS_EOK;
}

static bool
__IsBetween(
    _In_ uint64_t    address,
    _In_ const char* begin,
    _In_ const char* end)
{
    return address >= (uintptr_t)begin && address < (uintptr_t)end;
}

// Finds the address of the program that the interrupted instruction used. Returns false for an
// access of the kernel buffer, which is an error of the kernel when it faults.
static bool
__GetUserAddress(
    _In_  const Context_t* context,
    _Out_ uintptr_t*       addressOut)
{
    uint32_t     instruction = *(const uint32_t*)(uintptr_t)context->Pc;
    unsigned int addressRegister = __ADDRESS_REGISTER(instruction);

    if ((instruction & __UNPRIVILEGED_MASK) != __UNPRIVILEGED_VALUE) {
        return false;
    }

    // A bus error does not always report its address. The register still has it then.
    *addressOut = (uintptr_t)((context->ErrorCode & ARM64_ABORT_NO_ADDRESS) ?
        context->X[addressRegister] : context->FaultAddress);
    return MemorySpaceIsUserRange(*addressOut, 1);
}

bool
Arm64UserCopyHandleFault(
    _InOut_ Context_t* context)
{
    static _Atomic(int) reported = 0;
    unsigned int        kind = context->ErrorCode & ARM64_ABORT_KIND_MASK;
    bool                isWrite = (context->ErrorCode & ARM64_ABORT_WRITE) != 0;
    bool                mayFill = false;
    uintptr_t           address;
    uintptr_t           exit;

    if (__IsBetween(context->Pc, Arm64CopyMayFillBegin, Arm64CopyMayFillEnd)) {
        exit = (uintptr_t)Arm64CopyMayFillExit;
        mayFill = true;
    } else if (__IsBetween(context->Pc, Arm64CopyMustNotFillBegin, Arm64CopyMustNotFillEnd)) {
        exit = (uintptr_t)Arm64CopyMustNotFillExit;
    } else {
        return false;
    }

    if (!__GetUserAddress(context, &address)) {
        return false;
    }

    // Filling a page can sleep. Interrupts are masked when the caller holds a spinlock, so it
    // had to use the other routine.
    if (mayFill && (context->Pstate & ARM64_PSTATE_IRQ_MASKED)) {
        if (atomic_exchange(&reported, 1) == 0) {
            ERROR("Arm64UserCopyHandleFault: a copy that may fill pages runs with interrupts off, address 0x%" PRIxIN,
                  address);
        }
        mayFill = false;
    }

    // Only a missing page and a missing right can be gone at the next try. An alignment error, a
    // bus error and every other kind come again, so they end the copy.
    if ((kind == ARM64_ABORT_TRANSLATION || kind == ARM64_ABORT_PERMISSION) &&
        MemorySpaceResolveCopyFault(context, address, isWrite, mayFill)) {
        return true;
    }
    context->Pc = exit;
    return true;
}
