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
 * Private definitions shared only among files in kernel/arch/x86/interrupts/apic/.
 */

#ifndef __VALI_X86_APIC_INTERNAL_H__
#define __VALI_X86_APIC_INTERNAL_H__

#include <x86/apic.h>

extern uintptr_t g_localApicBaseAddress;

uint64_t
ApicReadLocal64(
    _In_ size_t Register);

void
ApicWriteLocal(
    _In_ size_t   Register,
    _In_ uint32_t Value);

void
ApicWriteLocal64(
    _In_ size_t   Register,
    _In_ uint64_t Value);

int
ApicEnableX2Apic(void);

uint32_t
ApicIoRead(
    _In_ uintptr_t ioApicBase,
    _In_ uint32_t  Register);

void
ApicIoWrite(
    _In_ uintptr_t ioApicBase,
    _In_ uint32_t  Register,
    _In_ uint32_t  Data);

/**
 * @brief Finds the mapped I/O APIC that has a GSI. Takes no lock.
 *
 * @param gsi Global System Interrupt line.
 * @return The I/O APIC, or NULL if no mapped one has the line.
 */
X86IoApic_t*
ApicGetIoApicByGsi(
    _In_ int gsi);

uint64_t
ApicReadIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       Pin);

void
ApicWriteIoEntry(
    _In_ uintptr_t ioApicBase,
    _In_ int       Pin,
    _In_ uint64_t  Data);

int
ApicIsIntegrated(void);

int
ApicGetMaxLvt(void);

uint32_t
ApicComputeLogicalDestination(
    _In_ uuid_t coreId);

#endif //!__VALI_X86_APIC_INTERNAL_H__
