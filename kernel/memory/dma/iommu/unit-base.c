/**
 * Copyright, Philip Meulengracht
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
 * IOMMU Unit Lifecycle
 * Start, polling, teardown and failure latch gates for one IOMMU hardware
 * unit. The backend passes in every step that touches hardware.
 */

#include <debug.h>
#include <dma/iommu/unit-base.h>

oserr_t
DMAIOMMUUnitBaseInitialize(
    _In_ DMAIOMMUUnitBase_t*            base,
    _In_ uint64_t                       registerBase,
    _In_ uint64_t                       registerLength,
    _In_ DMAIOMMUUnitBaseMapRegisters_t mapRegisters)
{
    base->RegisterBase = registerBase;
    base->RegisterLength = registerLength;

    atomic_init(&base->State, DMAIOMMUUnitBaseProbed);
    list_construct(&base->Spaces);

    // Map the register window once, through the backend's call, so later
    // steps can read and write registers without touching hardware here.
    base->Registers = mapRegisters(registerBase, registerLength);
    if (base->Registers == 0) {
        ERROR("DMAIOMMUUnitBaseInitialize: mapping registers at %llx failed", (unsigned long long)registerBase);
        return OS_EOOM;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitBaseStart(
    _In_ DMAIOMMUUnitBase_t*    base,
    _In_ DMAIOMMUUnitBaseStep_t start,
    _In_ void*                  unit)
{
    enum DMAIOMMUUnitBaseState expected = DMAIOMMUUnitBaseProbed;
    oserr_t                    status;

    // Only one thread can win the move from Probed to Starting. Late callers
    // read the state left behind by that winner instead of racing on hardware
    // setup.
    if (!atomic_compare_exchange_strong(&base->State, &expected, DMAIOMMUUnitBaseStarting)) {
        if (expected == DMAIOMMUUnitBaseReady) {
            return DMAIOMMUUnitCheck(base->Backend);
        }
        WARNING("DMAIOMMUUnitBaseStart: unit %llx cannot start from state %u",
                (unsigned long long)base->RegisterBase, (uint32_t)expected);
        return expected == DMAIOMMUUnitBaseStartFailed ? OS_ECANCELLED : OS_EBUSY;
    }

    TRACE("DMAIOMMUUnitBaseStart: starting unit %llx", (unsigned long long)base->RegisterBase);
    DMAIOMMUUnitLock(base->Backend);
    status = start(unit);
    atomic_store(&base->State, status == OS_EOK ? DMAIOMMUUnitBaseReady : DMAIOMMUUnitBaseStartFailed);
    DMAIOMMUUnitUnlock(base->Backend);
    TRACE("DMAIOMMUUnitBaseStart: unit %llx finished with status %u", (unsigned long long)base->RegisterBase, status);
    return status;
}

oserr_t
DMAIOMMUUnitBasePoll(
    _In_  DMAIOMMUUnitBase_t*    base,
    _In_  DMAIOMMUUnitBasePoll_t poll,
    _In_  void*                  unit,
    _Out_ DMAIOMMUFault_t*       faults,
    _In_  uint32_t               capacity,
    _Out_ uint32_t*              countOut)
{
    enum DMAIOMMUUnitBaseState state;
    oserr_t                    status;

    if (countOut != NULL) {
        *countOut = 0;
    }

    if (base == NULL || poll == NULL || faults == NULL || countOut == NULL || capacity == 0) {
        ERROR("DMAIOMMUUnitBasePoll: invalid arguments, base %p, faults %p, capacity %u",
              (void*)base, (void*)faults, capacity);
        return OS_EINVALPARAMS;
    }

    DMAIOMMUUnitLock(base->Backend);
    state = atomic_load(&base->State);
    if (state == DMAIOMMUUnitBaseProbed || state == DMAIOMMUUnitBaseStarting || state == DMAIOMMUUnitBaseClosing) {
        DMAIOMMUUnitUnlock(base->Backend);
        return OS_EBUSY;
    }

    // Still let poll inspect and clear faults after a failed start, while
    // converting a clean poll result into OS_EBUSY so the unit stays unusable.
    status = poll(unit, faults, capacity, countOut);
    if (status == OS_EOK && state == DMAIOMMUUnitBaseStartFailed) {
        status = OS_EBUSY;
    }
    DMAIOMMUUnitUnlock(base->Backend);
    return status;
}

oserr_t
DMAIOMMUUnitBaseDestroy(
    _In_ DMAIOMMUUnitBase_t*    base,
    _In_ DMAIOMMUUnitBaseStep_t teardown,
    _In_ void*                  unit)
{
    oserr_t status;

    DMAIOMMUUnitLock(base->Backend);
    if (base->Spaces.count != 0 || atomic_load(&base->State) == DMAIOMMUUnitBaseStarting) {
        WARNING("DMAIOMMUUnitBaseDestroy: unit %llx is still in use, %i spaces",
                (unsigned long long)base->RegisterBase, base->Spaces.count);
        DMAIOMMUUnitUnlock(base->Backend);
        return OS_EBUSY;
    }

    // Move to Closing while holding the unit lock so concurrent polls stay out
    // even if teardown fails and needs a retry.
    atomic_store(&base->State, DMAIOMMUUnitBaseClosing);

    // Hardware may still be reading page tables or queues when completions fail
    // or the memory pool is broken, so keep all control memory allocated.
    if (DMAIOMMUUnitBaseIsUnreliable(base) || base->Memory.State == DMAIOMMUMemoryFailed) {
        ERROR("DMAIOMMUUnitBaseDestroy: unit %llx is pinned because hardware completion cannot be trusted",
              (unsigned long long)base->RegisterBase);
        DMAIOMMUUnitUnlock(base->Backend);
        return OS_ECANCELLED;
    }

    status = teardown(unit);
    DMAIOMMUUnitUnlock(base->Backend);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAIOMMUUnitDestroy(&base->Backend);
    if (status != OS_EOK) {
        ERROR("DMAIOMMUUnitBaseDestroy: generic unit destruction at %llx failed: %u",
              (unsigned long long)base->RegisterBase, status);
        return status;
    }
    TRACE("DMAIOMMUUnitBaseDestroy: unit %llx destroyed", (unsigned long long)base->RegisterBase);
    return OS_EOK;
}

oserr_t
DMAIOMMUUnitBaseFail(
    _In_ DMAIOMMUUnitBase_t* base,
    _In_ oserr_t             status)
{
    base->Completion = DMAIOMMUCompletionUnreliable;
    DMAIOMMUUnitFail(base->Backend, status);
    return status;
}

void
DMAIOMMUUnitBasePageTableFail(
    _In_ void*   context,
    _In_ oserr_t status)
{
    DMAIOMMUUnitBaseFail(context, status);
}

bool
DMAIOMMUUnitBaseIsReady(
    _In_ DMAIOMMUUnitBase_t* base)
{
    return atomic_load(&base->State) == DMAIOMMUUnitBaseReady;
}
