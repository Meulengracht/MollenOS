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
 * The records of the I/O APICs that firmware lists. The MADT walk adds them on
 * the boot CPU, and ApicInitialize maps the registers and reads the pin count.
 * Nothing changes them after that, so any CPU can read them without a lock,
 * also while it sends an EOI.
 */

#define __MODULE "APIC"
#define __TRACE

#include <debug.h>
#include <heap.h>
#include <limits.h>
#include "internal.h"

// The version register holds the number of the last pin in 8 bits.
#define __IOAPIC_MAX_PINS 256

static X86IoApic_t* g_ioApics = NULL;

oserr_t
ApicRegisterIoApic(
    _In_ uuid_t    id,
    _In_ uint32_t  gsiBase,
    _In_ uintptr_t address)
{
    X86IoApic_t** link;
    X86IoApic_t*  ioApic;

    TRACE("ApicRegisterIoApic(id=%u, gsiBase=%u, address=0x%" PRIxIN ")", id, gsiBase, address);

    // Lines are int in the kernel, and the pin count is not known yet.
    if (gsiBase > INT_MAX - (__IOAPIC_MAX_PINS - 1)) {
        ERROR("ApicRegisterIoApic: I/O APIC %u at 0x%llx starts at GSI %u, which is too large. It is not set up",
              id, (unsigned long long)address, gsiBase);
        return OS_EINVALPARAMS;
    }

    ioApic = kmalloc(sizeof(X86IoApic_t));
    if (ioApic == NULL) {
        ERROR("ApicRegisterIoApic: allocation failed for I/O APIC %u at 0x%llx (GSI %u). It is not set up",
              id, (unsigned long long)address, gsiBase);
        return OS_EOOM;
    }
    ioApic->Id = id;
    ioApic->GsiBase = (int)gsiBase;
    ioApic->PhysicalAddress = address;
    ioApic->Registers = 0;
    ioApic->PinCount = 0;
    ioApic->Link = NULL;

    // Keep the order of the MADT, as ApicInitialize sets them up in this order.
    for (link = &g_ioApics; *link != NULL; link = &(*link)->Link) { }
    *link = ioApic;
    return OS_EOK;
}

X86IoApic_t*
ApicGetNextIoApic(
    _In_Opt_ const X86IoApic_t* previous)
{
    return previous == NULL ? g_ioApics : previous->Link;
}

X86IoApic_t*
ApicGetIoApicByGsi(
    _In_ int gsi)
{
    X86IoApic_t* ioApic;

    // PinCount is 0 until the registers are mapped, so a match can be used.
    for (ioApic = g_ioApics; ioApic != NULL; ioApic = ioApic->Link) {
        if (gsi >= ioApic->GsiBase && gsi - ioApic->GsiBase < ioApic->PinCount) {
            return ioApic;
        }
    }
    return NULL;
}
