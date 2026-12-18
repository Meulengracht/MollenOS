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
 * PSCI (Power State Coordination Interface) firmware calls. Used to start
 * and stop secondary cores (smp.c) and to turn the machine off or reset it
 * (power-psci.c).
 */

#include <arm64/platform.h>
#include <arm64/psci.h>
#include <vboot/vboot.h>

int64_t
Arm64PsciCall(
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
