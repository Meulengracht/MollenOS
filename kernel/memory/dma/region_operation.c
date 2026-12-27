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
 * Lightweight recovery-group gating for DMA region Begin and End calls.
 * Tracks active region operations through the shared binding admission gate
 * and provides the commit spinlock around region token setup.
 */

//#define __TRACE

#include <debug.h>

#include "recovery_internal.h"

oserr_t
DMABindingBeginRegionOperation(
    _In_    DMABinding_t*                  binding,
    _In_    enum DMABindingOperationMode   mode,
    _InOut_ enum DMABindingOperationCount* countState)
{
    if (mode != DMABindingOperationRegionStart && mode != DMABindingOperationRegionComplete) {
        ERROR("DMABindingBeginRegionOperation: invalid mode %u for binding %u",
              (unsigned int)mode, binding->ID);
        return OS_EINVALPARAMS;
    }

    return DMABindingAdmitOperation(binding, mode, NULL, countState);
}

// Ends a counted region operation and resets *countState to Idle. Repeating
// this call when *countState is already Idle does nothing, which keeps error
// cleanup paths simple.
void
DMABindingEndRegionOperation(
    _In_    DMABinding_t*                  binding,
    _InOut_ enum DMABindingOperationCount* countState)
{
    if (*countState == DMABindingOperationCountActive) {
        DMARecoveryEndBindingOperation(binding, countState);
    }
}

// Re-acquire group->Access.Lock after cache prep and verify the binding is
// still live before marking a region token active. Keeps the spinlock held on
// OS_EOK so the caller can flip token state before a stop slips in.
oserr_t
DMABindingLockRegionCommit(
    _In_ DMABinding_t* binding)
{
    oserr_t status;

    SpinlockAcquireIrq(&binding->Group->Access.Lock);
    status = DMABindingCheckLiveLocked(binding);
    if (status != OS_EOK) {
        SpinlockReleaseIrq(&binding->Group->Access.Lock);
    }
    return status;
}

// Release the spinlock acquired by a successful DMABindingLockRegionCommit.
void
DMABindingUnlockRegionCommit(
    _In_ DMABinding_t* binding)
{
    SpinlockReleaseIrq(&binding->Group->Access.Lock);
}
