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
 * I/O permission map refresh after a general protection fault.
 *
 * A user mode thread may use an I/O port when its bit in the I/O permission
 * map of the core's TSS is 0. Each memory space keeps the map of its process
 * (PlatformData.TssIoMap), and ArchThreadEnter copies that map into the TSS
 * when a thread is switched in. SetDirectIoAccess changes the map of the
 * memory space and the TSS of the calling core only. Another thread of the
 * same process that keeps running on a different core keeps the old copy in
 * its TSS until it is switched out and in again. A port access there raises
 * a general protection fault, although the process holds the port.
 *
 * TssUpdateOnFault fixes that copy when the fault happens: the fault
 * handler copies the map into the TSS and returns to the faulting
 * instruction, which then runs again.
 *
 * Releasing a port has the opposite gap, and nothing closes it. After a
 * release, another core that runs a thread of the same process keeps the old
 * copy in its TSS. That thread can use the port until the core next switches
 * a thread in. This is accepted for two reasons. The process held the port
 * before, so the window gives it no port it was never granted. And only the
 * owner releases its ports today: deviced does not take a port from a driver
 * that still runs (DestroySystemDeviceIo leaves an acquired range alone).
 * testing/x86_io_map_boot.py runs the grant direction on QEMU.
 */

#define __TRACE

#include <arch/x86/arch.h>
#include <debug.h>
#include <os/context.h>

#if defined(__i386__)
#include <arch/x86/x32/gdt.h>
#else
#include <arch/x86/x64/gdt.h>
#endif

// The low two bits of the code segment selector hold the privilege level the
// processor ran at. The kernel runs at level 0 and user mode at level 3.
#define __CS_PRIVILEGE_MASK 0x3U

/**
 * @brief Copies the I/O permission map of a memory space into the TSS of the
 * current core when a user mode general protection fault finds the two maps
 * different. Called with interrupts disabled from the fault handler, so the
 * core cannot change between the comparison and the copy.
 *
 * Another core may change a byte of ioMap while this compares or copies it
 * (SetDirectIoAccess sets or clears one bit at a time). Each byte copied is
 * then either the old or the new value, and the outcome is one of these:
 * - The change lands before the copy reads its byte. The TSS gets the new
 *   value.
 * - The change lands after. The TSS keeps the old value, which is what the
 *   thread had before the grant or release. When the instruction faults
 *   again, the maps differ and the copy runs once more. Every extra fault
 *   needs another change of the map, so the retries end when the changes do.
 *
 * @param[In] context   The interrupted context. Only a fault from user mode is
 *                      handled.
 * @param[In] coreBlock The platform block of the current core.
 * @param[In] ioMap     The I/O permission map of the faulting thread's memory
 *                      space, or NULL if it has none.
 * @return true if the map was copied and the instruction must run again.
 *         false if the fault is real and must be handled as before.
 */
bool
TssUpdateOnFault(
        _In_ Context_t*              context,
        _In_ PlatformCpuCoreBlock_t* coreBlock,
        _In_ uint8_t*                ioMap)
{
    // A fault in kernel mode never comes from a user port access.
    if ((context->Cs & __CS_PRIVILEGE_MASK) == 0) {
        return false;
    }

    if (ioMap == NULL) {
        return false;
    }

    // Equal maps mean the port was not granted (or the fault has another
    // cause). A second fault on the same instruction after a copy ends here,
    // so the retry cannot loop.
    if (!TssIoNeedsUpdate(coreBlock, ioMap)) {
        return false;
    }

    TssUpdateIo(coreBlock, ioMap);
    TRACE("TssUpdateOnFault: copied the I/O map into the TSS, running 0x%" PRIxIN " again",
          CONTEXT_IP(context));
    return true;
}
