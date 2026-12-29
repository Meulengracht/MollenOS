/**
 * Copyright 2018, Philip Meulengracht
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
 * System Component Infrastructure
 * - The Central Processing Unit Component is one of the primary actors
 *   in a domain.
 *
 * The processor object is the primary object and represents a physical
 * processor. A processor contains multiple core objects, and each core object
 * represents a physical core inside a processor. Each core object can contain
 * a number of TXU (Thread eXecution Units). The usual number would be one
 * or two (HT). Each of these TXU's has the ability to schedule threads, handle
 * interrupts, send messages etc.
 *
 */

#ifndef __VALI_CPU_PRIVATE_H__
#define __VALI_CPU_PRIVATE_H__

#include <arch/types.h>
#include <component/cpu.h>
#include "../threads/private.h"

// forward declarations
typedef struct MemorySynchronizationObject MemorySynchronizationObject_t;

typedef struct SystemCpuCore {
    uuid_t           Id;
    SystemCpuState_t State;
    int              External;

    // Static resources
    Thread_t         IdleThread;
    Scheduler_t      Scheduler;

    // State resources
    queue_t                                 FunctionQueue[CpuFunctionCount];
    _Atomic(MemorySynchronizationObject_t*) MemorySync;
    Thread_t*                               CurrentThread;

    // A thread that ended at its last switch, while its stack was still in use. It
    // is finished at the next outer interrupt entry, or by the idle thread before
    // the core halts. See CpuCoreDeferFinish.
    uuid_t                                  PendingFinish;

    Context_t*                              InterruptRegisters;
    int                                     InterruptNesting;

    // The interrupt priority that the current thread of the core runs at. The
    // architecture may apply it when it leaves the outer interrupt. See
    // CpuCoreSetPriority.
    uint32_t                                InterruptPriority;

    // Every interrupt of the core writes these counters. They sit beside the
    // other fields that only this core writes on that path. The counters of two
    // cores never share a cache line, as cpu.c checks.
    CpuInterruptWalks_t                     InterruptWalks;

    struct SystemCpuCore*  Link;
    ArchCpuCoreBlock_t PlatformData;
} SystemCpuCore_t;

#endif //__VALI_CPU_PRIVATE_H__
