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
 * The choice of the table slot for a line or a software interrupt.
 * - A reservation can leave the choice to the kernel: any software interrupt, or
 *   one line of a list. The slot with the fewest reservations is picked here, as
 *   the interrupt table counts them.
 * - The controller layer (InterruptControllerResolve) then only sees one line or
 *   one software interrupt.
 */

//#define __TRACE

#include <assert.h>
#include <debug.h>
#include <interrupts_controller/controller.h>
#include "internal.h"

// Tells whether a slot is a better choice than the best one so far. Each penalty
// is an answer of InterruptGetPenalty. INTERRUPT_NONE means that the slot can't be
// reserved, or that no slot has been found yet. Of two equal slots the first one
// stays.
static int
__IsBetterSlot(
    _In_ int penalty,
    _In_ int bestPenalty)
{
    if (penalty == INTERRUPT_NONE) {
        return 0;
    }
    return bestPenalty == INTERRUPT_NONE || penalty < bestPenalty;
}

// Finds the software interrupt with the fewest reservations. Returns its table
// index, or INTERRUPT_NONE when none can be reserved.
static int
__FindSoftwareIndex(void)
{
    uint32_t firstIndex;
    uint32_t count;
    uint32_t i;
    int      penalty;
    int      bestPenalty = INTERRUPT_NONE;
    int      bestIndex = INTERRUPT_NONE;

    ArchInterruptGetSoftwareRange(&firstIndex, &count);
    for (i = 0; i < count; i++) {
        penalty = InterruptGetPenalty(firstIndex + i);
        if (__IsBetterSlot(penalty, bestPenalty)) {
            bestIndex = (int)(firstIndex + i);
            bestPenalty = penalty;
        }
    }

    if (bestIndex == INTERRUPT_NONE) {
        WARNING("InterruptSelectRoute: none of the %u software interrupts from table index %u is free",
                count, firstIndex);
    }
    return bestIndex;
}

// A software interrupt that names a table index in Line gets that index. Only
// kernel code reserves software interrupts, and the architecture picks such fixed
// indexes itself (the scheduler and the local APIC error on x86). The descriptor
// of the caller stays as it is, so the caller can use it for another one.
static oserr_t
__SelectSoftwareInterrupt(
    _In_  const InterruptDescriptor_t*   descriptor,
    _In_  unsigned int                   flags,
    _Out_ InterruptControllerResource_t* resource)
{
    InterruptDescriptor_t selected = *descriptor;

    if (flags & INTERRUPT_VECTOR) {
        WARNING("InterruptSelectRoute: a software interrupt can't have a list of lines (flags 0x%x)", flags);
        return OS_EINVALPARAMS;
    }

    if (selected.Line == INTERRUPT_NONE) {
        selected.Line = __FindSoftwareIndex();
        if (selected.Line == INTERRUPT_NONE) {
            return OS_EBUSY;
        }
    }
    return InterruptControllerResolve(&selected, flags, resource);
}

// Gives a resolved line back that was not picked. Nothing is reserved yet, and a
// controller must accept the release then (InterruptLineOperations).
static void
__DropCandidate(
    _In_ const InterruptControllerResource_t* resource)
{
    oserr_t status;

    status = InterruptControllerRelease(resource, 0);
    if (status != OS_EOK) {
        ERROR("InterruptSelectRoute: InterruptControllerRelease line %d, index %u failed: %u",
              resource->Line, resource->TableIndex, status);
    }
    assert(status == OS_EOK);
}

// Picks one line of the list in Vectors. Each line is resolved before its slot is
// compared, as firmware can route it to another line, which has another slot. A
// line that can't be resolved, or whose slot can't be reserved, is left out.
static oserr_t
__SelectCandidate(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource)
{
    InterruptDescriptor_t         candidate;
    InterruptControllerResource_t route;
    int                           penalty;
    int                           bestPenalty = INTERRUPT_NONE;
    int                           i;
    oserr_t                       status;

    for (i = 0; i < INTERRUPT_MAXVECTORS; i++) {
        if (descriptor->Vectors[i] == INTERRUPT_NONE) {
            break;
        }

        candidate = *descriptor;
        candidate.Line = descriptor->Vectors[i];
        status = InterruptControllerResolve(&candidate, flags, &route);
        if (status != OS_EOK) {
            TRACE("InterruptSelectRoute: line %d is left out: %u", descriptor->Vectors[i], status);
            continue;
        }

        penalty = InterruptGetPenalty(route.TableIndex);
        if (!__IsBetterSlot(penalty, bestPenalty)) {
            __DropCandidate(&route);
            continue;
        }

        if (bestPenalty != INTERRUPT_NONE) {
            __DropCandidate(resource);
        }
        *resource = route;
        bestPenalty = penalty;
    }

    if (bestPenalty == INTERRUPT_NONE) {
        WARNING("InterruptSelectRoute: none of the %d lines in the list can be reserved", i);
        return OS_EBUSY;
    }
    descriptor->Line = resource->Line;
    descriptor->AcpiConform = resource->AcpiConform;
    return OS_EOK;
}

// Finds the controller and the table slot for a reservation that is no message.
// Line and AcpiConform of the descriptor get the line that was picked and its
// trigger flags. They stay as they are for a software interrupt and on failure.
// The slot is not reserved yet. Another caller can take it first, and the
// reservation then fails with OS_EBUSY.
// Returns OS_EINVALPARAMS for flags or a line that can't be used, OS_EBUSY when
// nothing is left to pick, or an error of InterruptControllerResolve.
oserr_t
InterruptSelectRoute(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource)
{
    TRACE("InterruptSelectRoute(line=%d, flags=0x%x)", descriptor->Line, flags);

    // A message gets its slot from its controller
    // (InterruptControllerAllocateMessage), so the caller has a bug.
    if (flags & INTERRUPT_MSI) {
        ERROR("InterruptSelectRoute: a message has no line to resolve (flags 0x%x)", flags);
        return OS_EINVALPARAMS;
    }

    if (flags & INTERRUPT_SOFT) {
        return __SelectSoftwareInterrupt(descriptor, flags, resource);
    }
    if (flags & INTERRUPT_VECTOR) {
        return __SelectCandidate(descriptor, flags, resource);
    }
    return InterruptControllerResolve(descriptor, flags, resource);
}
