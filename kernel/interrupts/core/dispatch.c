/**
 * MollenOS
 *
 * Copyright 2011, Philip Meulengracht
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
 * Hot-path interrupt dispatch and per-CPU interrupt active state.
 */

#undef __MODULE
#define __MODULE "INIF"
//#define __TRACE

#include <assert.h>
#include <arch/types.h>
#include <component/cpu.h>
#include <debug.h>
#include <interrupts_bus_handler/bus_handler.h>
#include "internal.h"

void
InterruptSetActiveStatus(
    _In_ int active)
{
    SystemCpuCore_t* core = CpuCoreCurrent();
    SystemCpuState_t cpuState = CpuCoreState(core);
    cpuState &= ~(CpuStateInterruptActive);
    if (active) {
        cpuState |= CpuStateInterruptActive;
    }
    CpuCoreSetState(core, cpuState);
}

int
InterruptGetActiveStatus(void)
{
    SystemCpuState_t cpuState = CpuCoreState(CpuCoreCurrent());
    return (cpuState & CpuStateInterruptActive) == 0 ? 0 : 1;
}

static inline bool
__IsSystemInterruptEnabled(
    _In_ SystemInterrupt_t* interrupt)
{
    // A vector can be ready before the rest of its group. Require both flags
    // so no handler runs while group enable is only partly complete.
    if (!atomic_load(&interrupt->Enabled)) {
        return false;
    }
    if (interrupt->GroupEnabled != NULL && !atomic_load(interrupt->GroupEnabled)) {
        return false;
    }
    return true;
}

// Walks the entries of a slot from entry on and calls the handler of each
// enabled one, until one answers handled. Returns that entry, or NULL when no
// handler answered handled.
SystemInterrupt_t*
InterruptRunHandlers(
    _In_ SystemInterrupt_t* entry)
{
    InterruptFunctionTable_t* functions = GetFastInterruptTable();
    irqstatus_t               interruptStatus;

    while (entry != NULL) {
        // A disabled reservation may share a line with enabled devices. Never
        // call its handler, and go on with the next one.
        if (!__IsSystemInterruptEnabled(entry)) {
            entry = atomic_load(&entry->Link);
            continue;
        }

        // InterruptBind has stored the handler and the context that go with this
        // kind of reservation.
        interruptStatus = entry->DispatchHandler(functions, entry->DispatchContext);

        // The bus may need to acknowledge a delayed interrupt even when the
        // device reports no work. Run the bus handler while this walk is still
        // counted. Use the device's result to decide whether to try the next handler.
        InterruptBusHandlerInvoke(entry->BusHandler, functions);

        if (interruptStatus == IRQSTATUS_HANDLED) {
            return entry;
        }
        entry = atomic_load(&entry->Link);
    }
    return NULL;
}

static void
__HandleInterrupt(
    _In_ uint32_t tableIndex)
{
    InterruptTableEntry_t* slot;
    SystemInterrupt_t*     entry = NULL;

    // Count this table walk before reading pointers. Normal removal and unbinding
    // then wait for the whole walk, including bus handlers, before cleanup.
    // This avoids taking the table lock on every interrupt. The lookup takes
    // no lock and never allocates. A missing leaf means no handlers.
    InterruptReadEnter();
    slot = sparse_array_lookup(&g_interruptTable, tableIndex);
    if (slot != NULL) {
        entry = atomic_load(&slot->Descriptor);
    }

    // Only a one-shot line needs to know which entry answered handled.
    if (entry != NULL && atomic_load(&slot->OneShot)) {
        InterruptHandleOneShot(slot, entry);
    } else {
        (void)InterruptRunHandlers(entry);
    }
    InterruptReadExit();
}

void
InterruptHandleDirect(
    _In_ uint32_t tableIndex)
{
    // The upstream handler must already be in interrupt context and will
    // acknowledge its controller. Only dispatch the requested child here.
    assert(InterruptGetActiveStatus());
    assert(tableIndex < MAX_SUPPORTED_INTERRUPTS);
    __HandleInterrupt(tableIndex);
}

Context_t*
InterruptHandle(
    _In_ Context_t* context,
    _In_ uint32_t   tableIndex)
{
    CpuCoreEnterInterrupt(context);
    __HandleInterrupt(tableIndex);

    // Finish the device handler and bus handler before acknowledging
    // the CPU-facing controller, which may then allow the next interrupt.
    ArchInterruptAcknowledge(tableIndex);
    return CpuCoreExitInterrupt(context);
}
