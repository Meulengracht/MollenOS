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
 * Translated domain hardware ID connections. Reserves hardware IDs on an IOMMU
 * unit, connects them to the domain's address space, and disconnects or cleans
 * them up when the domain is discarded or destroyed.
 */

#include <assert.h>
#include <debug.h>

#include "domain_internal.h"
#include "recovery_internal.h"

oserr_t
DMAConnectionPrepare(
    _In_ DMATranslatedDomain_t* domain)
{
    DMAAddressSpace_t* space = domain->AddressSpace;
    oserr_t            status;

    // Take an independent reference on the address space before calling the
    // backend. The connection holds this reference until disconnect completes,
    // keeping page tables alive even if the creator's reference is dropped.
    assert(domain->Connection == NULL && domain->ConnectionSpace == NULL);
    status = DMAAddressSpaceAcquire(space);
    if (status != OS_EOK) {
        ERROR("DMAConnectionPrepare: space reference for host %u failed: %u", domain->Host, status);
        return status;
    }

    domain->ConnectionSpace = space;
    domain->ConnectionState = DMAConnectionPrepared;

    status = DMATranslatedSpacePrepareHardwareIDs(
        domain->ConnectionSpace,
        domain->HardwareIDs,
        domain->HardwareIDCount,
        &domain->Connection
    );

    if (domain->Connection == NULL) {
        DMAAddressSpaceRelease(&domain->ConnectionSpace);
        return status;
    }

    // If the unit failed right after PrepareHardwareIDs returned a record,
    // leave the software-only connection in place. The caller discards it
    // through normal cleanup.
    TRACE("DMAConnectionPrepare: host %u prepared %u hardware IDs (status %u)",
          domain->Host, domain->HardwareIDCount, status);
    return status;
}

// Hold manager->UpdateLock and manager->Lock. Verify the domain can start
// connecting to hardware. Sets *startedOut to true when the caller must call
// the backend next. Leaves *startedOut false when the domain is already
// Connected, because repeating Connect on a live domain safely does nothing.
static oserr_t
__BeginConnectLocked(
    _In_  DMATranslatedDomain_t* domain,
    _Out_ bool*                  startedOut)
{
    oserr_t status;

    *startedOut = false;
    if (domain->Manager->State != DMAManagerLive) {
        WARNING("__BeginConnectLocked: manager %u is closed, host %u not connected",
                domain->Manager->ID, domain->Host);
        return OS_ECANCELLED;
    }

    if (domain->State != DMATranslatedDomainReady) {
        WARNING("__BeginConnectLocked: host %u is not ready, state %u",
                domain->Host, (uint32_t)domain->State);
        return OS_EBUSY;
    }

    status = DMAAddressSpaceCheck(domain->AddressSpace);
    if (status != OS_EOK) {
        WARNING("__BeginConnectLocked: unit of host %u has failed: %u", domain->Host, status);
        return status;
    }

    if (domain->ConnectionState == DMAConnectionConnected) {
        // Repeating a successful Connect does nothing, even after devices join.
        return OS_EOK;
    }

    if (domain->ConnectionState != DMAConnectionPrepared ||
        domain->Connection == NULL || domain->Members != 0) {
        WARNING("__BeginConnectLocked: host %u cannot connect, connection state %u, members %u",
                domain->Host, (uint32_t)domain->ConnectionState, domain->Members);
        return OS_EBUSY;
    }

    domain->ConnectionState = DMAConnectionConnecting;
    *startedOut = true;
    return OS_EOK;
}

// Mark the domain Connected only if the manager, domain, and unit stayed
// healthy while the backend call ran outside manager locks. If anything closed
// or failed in the meantime, ConnectionState stays at Connecting so Destroy
// disconnects the hardware routes before freeing the address space.
static oserr_t
__FinishConnect(
    _In_ DMATranslatedDomain_t* domain)
{
    DMAManager_t* manager = domain->Manager;
    oserr_t       status;

    MutexLock(&manager->UpdateLock);
    MutexLock(&manager->Lock);
    if (manager->State != DMAManagerLive || domain->State != DMATranslatedDomainReady) {
        WARNING("__FinishConnect: manager %u or host %u closed while connecting",
                manager->ID, domain->Host);
        status = OS_ECANCELLED;
    } else {
        status = DMAAddressSpaceCheck(domain->ConnectionSpace);
        if (status == OS_EOK) {
            domain->ConnectionState = DMAConnectionConnected;
            TRACE("__FinishConnect: host %u connected %u hardware IDs", domain->Host, domain->HardwareIDCount);
        } else {
            WARNING("__FinishConnect: unit of host %u failed after connect: %u", domain->Host, status);
        }
    }
    MutexUnlock(&manager->Lock);
    MutexUnlock(&manager->UpdateLock);
    return status;
}

oserr_t
DMATranslatedDomainConnect(
    _In_ DMATranslatedDomain_t* domain)
{
    DMAManager_t* manager;
    bool          started;
    oserr_t       status;
    oserr_t       propagationStatus;

    if (domain == NULL) {
        ERROR("DMATranslatedDomainConnect: domain is NULL");
        return OS_EINVALPARAMS;
    }
    manager = domain->Manager;

    // Flow:
    // 1. Under UpdateLock and Lock, verify the domain can connect and move it
    //    to Connecting. UpdateLock blocks concurrent attachment preparation.
    // 2. Drop both manager locks and call the space helper (which takes
    //    unit->Lock), so closing the manager never waits on hardware timeouts.
    // 3. Re-acquire the manager locks and mark the domain Connected if nothing
    //    closed or failed during step 2.
    // 4. Scan the manager's domains and block recovery groups on any failed unit,
    //    catching failures that happened during or just around this call.
    MutexLock(&manager->UpdateLock);
    MutexLock(&manager->Lock);
    status = __BeginConnectLocked(domain, &started);
    MutexUnlock(&manager->Lock);
    MutexUnlock(&manager->UpdateLock);

    if (status == OS_EOK && started) {
        status = DMATranslatedSpaceConnectHardwareIDs(domain->ConnectionSpace, domain->Connection);
        if (status != OS_EOK) {
            ERROR("DMATranslatedDomainConnect: host %u hardware ID connect failed: %u",
                  domain->Host, status);
        } else {
            status = __FinishConnect(domain);
        }
    }

    propagationStatus = DMARecoveryBlockFailedUnits(manager);
    if (propagationStatus != OS_EOK) {
        ERROR("DMATranslatedDomainConnect: failure propagation failed: %u (connection %u)",
              propagationStatus, status);
    }
    return status;
}

oserr_t
DMAConnectionDestroy(
    _In_ DMATranslatedDomain_t* domain)
{
    enum DMAIOMMUDisconnectMode   mode;
    enum DMAIOMMUOperationOutcome outcome = DMAIOMMUOperationNotStarted;
    oserr_t                       status;

    if (domain->Connection == NULL) {
        assert(domain->ConnectionSpace == NULL);
        return OS_EOK;
    }

    // Hardware routes may already exist (Connecting, Connected, or an earlier
    // incomplete Disconnecting). A Prepared or already Disconnected connection
    // only needs software cleanup.
    if (domain->ConnectionState != DMAConnectionPrepared &&
        domain->ConnectionState != DMAConnectionDisconnected) {
        mode = DMAIOMMUDisconnectRequired;
    } else {
        mode = DMAIOMMUDisconnectSkip;
    }

    status = DMATranslatedSpaceDestroyHardwareIDs(
        domain->ConnectionSpace,
        &domain->Connection,
        mode,
        &outcome
    );
    if (outcome == DMAIOMMUOperationCompleted) {
        domain->ConnectionState = DMAConnectionDisconnected;
    } else if (outcome == DMAIOMMUOperationAttempted) {
        domain->ConnectionState = DMAConnectionDisconnecting;
    }
    if (status != OS_EOK) {
        ERROR("DMAConnectionDestroy: host %u hardware ID cleanup failed: %u", domain->Host, status);
        return status;
    }

    // Drop ConnectionSpace outside unit->Lock because releasing the last space
    // reference acquires unit->Lock.
    DMAAddressSpaceRelease(&domain->ConnectionSpace);
    TRACE("DMAConnectionDestroy: host %u hardware IDs released", domain->Host);
    return OS_EOK;
}
