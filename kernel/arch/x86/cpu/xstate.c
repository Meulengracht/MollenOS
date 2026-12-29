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
 * x86 Extended Register State
 * - The extended registers are the x87 floating point registers and the vector
 *   registers (SSE, AVX and later ones). This file decides how a thread switch
 *   saves them, and it prepares the save area of a new thread.
 *
 * FXSAVE and FXRSTOR save and load the x87 and SSE registers. XSAVE and XRSTOR do
 * the same for more register groups, but only after the operating system has set
 * the OSXSAVE bit in the control register CR4 and has listed the groups in the
 * control register XCR0.
 *
 * The kernel uses XSAVE when the CPU has it, for the x87 and SSE registers, and for AVX
 * when the CPU has that too. AVX makes the 16 byte XMM registers of SSE 32 bytes long and
 * calls them YMM. Without XSAVE the kernel uses FXSAVE. No AVX register is saved then, so
 * programs must not use AVX. All other groups stay off, AVX-512 (bits 5 to 7 of XCR0)
 * among them. A program must not use a group that is off, and the CPU stops it if it does.
 */
#define __MODULE "XSTA"

#include <x86/layout.h>
#include <arch/x86/arch.h>
#include <x86/cpu.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include <string.h>

#include <cpuid.h>

// CR4.OSXSAVE. CPUID shows programs a copy of this bit. A program takes a set bit
// as the promise that the kernel saves the groups in XCR0.
#define __CR4_OSXSAVE (1 << 18)

// CPUID leaf 0xD describes XSAVE. Subleaf 0 gives the groups that XCR0 accepts in EAX,
// and in EBX the size of a save area for the groups that are in XCR0 at that moment.
#define __CPUID_LEAF_FEATURES 1
#define __CPUID_LEAF_XSAVE    0xD

// The layout of a save area. FXSAVE writes 512 bytes, and an XSAVE area starts with
// the same 512 bytes. A header of 64 bytes follows, and then the upper halves of the
// 16 YMM registers. The header names the groups that the area holds values for.
#define __FXSAVE_AREA_SIZE      512
#define __XSAVE_HEADER_SIZE     64
#define __XSAVE_AVX_SIZE        256
#define __FXSAVE_OFFSET_CONTROL 0  // x87 control word, 16 bits
#define __FXSAVE_OFFSET_MXCSR   24 // SSE control and status register, 32 bits

// The largest area that is accepted. A CPU that wants more reports something wrong, as
// the groups in use need 832 bytes.
#define __AREA_SIZE_MAX 4096

// FXSAVE needs an area aligned to 16 bytes, and XSAVE one aligned to 64 bytes. Both
// fault on another address.
#define __AREA_ALIGNMENT 64U

// The control values of a new thread. Both mask every floating point error, so an
// error gives a result such as infinity and does not stop the program. Both round
// to the nearest value, and x87 results have full precision.
#define __X87_CONTROL_DEFAULT 0x37F
#define __MXCSR_DEFAULT       0x1F80

extern size_t CpuReadControlRegister4(void);
extern void   CpuWriteControlRegister4(size_t value);
extern void   CpuWriteExtendedControlRegister0(uint32_t groups);

// The size of a save area for the groups in XCR0, from CPUID. It is only right after XCR0
// was written. __cpuid_count of the compiler's header must not be used for it. The compiler
// takes two of those reads with the same leaf for one, as it does not know that the write
// of XCR0 changes the answer. It would use the size from before the write. A call to an
// assembly routine is made every time, and at its place.
extern uint32_t CpuReadExtendedStateSize(void);

/**
 * @brief Reads from CPUID which register groups the calling core can save with XSAVE, out
 * of the ones this kernel uses. The result is 0 without XSAVE, and also when CPUID does not
 * list the x87 and SSE registers for it, as they are always needed.
 *
 * The OSXSAVE bit of CPUID is not looked at. It is only a copy of the bit in CR4.
 */
static uint32_t
__GetSupportedGroups(void)
{
    uint32_t base = X86_STATE_GROUP_X87 | X86_STATE_GROUP_SSE;
    uint32_t groups;
    uint32_t features;
    uint32_t eax, ebx, ecx, edx;

    __cpuid(0, eax, ebx, ecx, edx);
    if (eax < __CPUID_LEAF_XSAVE) {
        return 0;
    }

    __cpuid(__CPUID_LEAF_FEATURES, eax, ebx, ecx, edx);
    features = ecx;
    if (!(features & CPUID_FEAT_ECX_XSAVE)) {
        return 0;
    }

    __cpuid_count(__CPUID_LEAF_XSAVE, 0, eax, ebx, ecx, edx);
    groups = eax & base;
    if (groups != base) {
        return 0;
    }
    if (features & CPUID_FEAT_ECX_AVX) {
        groups |= eax & X86_STATE_GROUP_AVX;
    }
    return groups;
}

// The bytes that the groups take up in a save area.
static uint32_t
__GetNeededAreaSize(
    _In_ uint32_t groups)
{
    uint32_t size = __FXSAVE_AREA_SIZE + __XSAVE_HEADER_SIZE;

    if (groups & X86_STATE_GROUP_AVX) {
        size += __XSAVE_AVX_SIZE;
    }
    return size;
}

static void
__TurnXsaveOn(
    _In_ uint32_t groups)
{
    // The CPU faults on a write to XCR0 while OSXSAVE is clear, so CR4 comes first.
    // XCR0 is written as a whole, so no group that firmware has turned on is left.
    CpuWriteControlRegister4(CpuReadControlRegister4() | (size_t)__CR4_OSXSAVE);
    CpuWriteExtendedControlRegister0(groups);
}

static void
__TurnXsaveOff(void)
{
    // Firmware may have left OSXSAVE set. A program would then use AVX, and lose the
    // upper halves of its registers at a thread switch, as FXSAVE does not save them.
    // The bit is cleared without a test, so every core does the same steps. XCR0
    // has no effect while the bit is clear, and it cannot be written then.
    CpuWriteControlRegister4(CpuReadControlRegister4() & ~((size_t)__CR4_OSXSAVE));
}

void
X86ExtendedStateInitialize(
    _Out_ X86ExtendedState_t* state)
{
    uint32_t groups = __GetSupportedGroups();
    uint32_t size;

    state->Method   = X86_STATE_SAVE_FXSAVE;
    state->Groups   = X86_STATE_GROUP_X87 | X86_STATE_GROUP_SSE;
    state->AreaSize = __FXSAVE_AREA_SIZE;

    if (groups != 0) {
        __TurnXsaveOn(groups);
        size = CpuReadExtendedStateSize();
        if (size >= __GetNeededAreaSize(groups) && size <= __AREA_SIZE_MAX) {
            state->Method   = X86_STATE_SAVE_XSAVE;
            state->Groups   = groups;
            state->AreaSize = size;
        }
        else {
            ERROR("X86ExtendedStateInitialize: the CPU reports %u bytes for the register groups 0x%x, which "
                  "need %u to %u. XSAVE stays off", size, groups, __GetNeededAreaSize(groups), __AREA_SIZE_MAX);
            __TurnXsaveOff();
        }
    }

    DEBUG("X86ExtendedStateInitialize: saving with %s, groups %s (0x%x), %u bytes",
          state->Method == X86_STATE_SAVE_XSAVE ? "XSAVE" : "FXSAVE",
          (state->Groups & X86_STATE_GROUP_AVX) ? "x87, SSE and AVX" : "x87 and SSE",
          state->Groups, state->AreaSize);
}

oserr_t
X86ExtendedStateEnable(void)
{
    const X86ExtendedState_t* state = &GetMachine()->Processor.PlatformData.ExtendedState;

    if (state->Method == X86_STATE_SAVE_FXSAVE) {
        __TurnXsaveOff();
        return OS_EOK;
    }

    // The cores of a machine can differ. This one would fault on the writes when it does not
    // have every group, so its own CPUID is asked first.
    if ((__GetSupportedGroups() & state->Groups) != state->Groups) {
        return OS_ENOTSUPPORTED;
    }
    __TurnXsaveOn(state->Groups);
    return OS_EOK;
}

oserr_t
X86ExtendedStateCreateArea(
    _Out_ void** areaOut)
{
    uint32_t size       = GetMachine()->Processor.PlatformData.ExtendedState.AreaSize;
    uint16_t x87Control = __X87_CONTROL_DEFAULT;
    uint32_t mxcsr      = __MXCSR_DEFAULT;
    uint8_t* area;

    area = kmalloc(size);
    if (area == NULL) {
        ERROR("X86ExtendedStateCreateArea: no memory for %u bytes", size);
        return OS_EOOM;
    }

    // The heap aligns a block to the size of its cache, which is at least the size
    // asked for. Nothing else promises the alignment, so it is checked here. A load or a
    // save would fault at the first switch otherwise.
    if ((uintptr_t)area & (__AREA_ALIGNMENT - 1)) {
        ERROR("X86ExtendedStateCreateArea: the area 0x%" PRIxIN " is not aligned to %u bytes",
              (uintptr_t)area, __AREA_ALIGNMENT);
        kfree(area);
        return OS_EUNKNOWN;
    }

    // Zeros alone are a wrong first state. They would unmask every floating point
    // error, and the first division by zero would stop the program.
    //
    // The same area is right for XRSTOR. It demands zeros in bytes 8 to 23 of the header
    // and no group in the first eight bytes that is off in XCR0. A group whose bit is clear
    // there gets its start values, which is the control word 0x37F for x87 and zeros for the
    // XMM and YMM registers. MXCSR is the exception. XRSTOR always loads it from the area.
    memset(area, 0, size);
    memcpy(area + __FXSAVE_OFFSET_CONTROL, &x87Control, sizeof(x87Control));
    memcpy(area + __FXSAVE_OFFSET_MXCSR, &mxcsr, sizeof(mxcsr));
    *areaOut = area;
    return OS_EOK;
}
