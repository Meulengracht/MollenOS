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
 * Preparation of a platform device for its driver.
 *
 * DevicePrepare acquires every dependency of the device from its owner, in the
 * order of the device's dependency plan. DeviceStop releases them in reverse
 * order. The tokens are kept per device, so a release that fails can be tried
 * again. The functions at the end of the file let the device's driver use one
 * prepared clock or supply, selected by its position in the plan.
 */

#include <ddk/utils.h>
#include <stdlib.h>

#include "private.h"
#include "dependency-private.h"
#include "ethernet.h"
#include "prepare.h"

/**
 * @brief Saves the callback registration and token for one completed request.
 * The matching release callback receives the token when setup is undone.
 * PlanIndex is the entry's position in the device's dependency plan, which
 * the optional operations use to select a dependency.
 */
struct __PlatformDependencyLease {
    struct PlatformDependencyRegistration* Registration;
    void*                                  Token;
    uint32_t                               PlanIndex;
};

/**
 * @brief Tracks one process's device preparation, including partial setup.
 * Count covers completed requests in setup order. Set Prepared only after all
 * requests succeed. If cleanup fails, keep the remaining tokens for retry.
 */
struct PlatformActivation {
    uuid_t                           Principal;
    int                              Prepared;
    uint32_t                         Count;
    struct __PlatformDependencyLease Leases[FDT_PLATFORM_MAX_DEPENDENCIES];
};

static oserr_t
__PlatformActivationRelease(
    _InOut_ struct PlatformEntry* entry)
{
    struct PlatformActivation*        activation = entry->Activation;
    struct __PlatformDependencyLease* lease;
    oserr_t                           status;

    // Clear Prepared before releasing dependencies, even if cleanup fails.
    // Release children before parents by reversing the setup order.
    activation->Prepared = 0;
    while (activation->Count) {
        lease = &activation->Leases[activation->Count - 1];

        status = lease->Registration->Operations->Release(
            lease->Registration->Context,
            lease->Token
        );
        if (status != OS_EOK) {
            ERROR("__PlatformActivationRelease: node %u dependency %u node %u release failed (%u)",
                  entry->Firmware.FirmwareNode, activation->Count - 1,
                  lease->Registration->Node, status);
            // Keep this and all earlier dependencies. A parent must stay
            // available until its children have been released.
            return status;
        }
        lease->Registration->References--;
        activation->Count--;
    }

    free(activation);
    entry->Activation = NULL;
    return OS_EOK;
}

static oserr_t
__PlatformActivationPrepare(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal)
{
    struct FdtPlatformDependencies         dependencies;
    struct PlatformDependencyRegistration* registrations[FDT_PLATFORM_MAX_DEPENDENCIES] = { 0 };
    struct PlatformActivation*             activation;
    struct __PlatformDependencyLease*      lease;
    uint32_t                               managed;
    oserr_t                                status;
    oserr_t                                cleanup;

    status = FdtPlatformDependencies(entry->Bus->Tree, entry->Firmware.FirmwareNode, &dependencies);
    if (status != OS_EOK) {
        ERROR("__PlatformActivationPrepare: node %u could not build dependency plan (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // Supplies the driver runs itself, chosen with DeviceSupplyManage. A
    // choice made by an earlier driver of this device does not carry over.
    if (entry->SupplyPrincipal != principal) {
        entry->SupplyPrincipal = principal;
        entry->SupplyManaged = 0;
    }
    managed = entry->SupplyManaged;

    // An Ethernet MAC that the bus cannot bring up is rejected before any
    // dependency is enabled.
    status = PlatformEthernetCheckPrepare(entry);
    if (status != OS_EOK) {
        return status;
    }

    // All mutable dependencies must have callbacks before hardware changes.
    // If a dependency driver has not registered yet, preparation can be retried
    // after it starts.
    for (uint32_t i = 0; i < dependencies.Count; i++) {
        if (dependencies.Entries[i].Fixed) {
            continue;
        }

        registrations[i] = PlatformDependencyFindOwner(entry->Bus, &dependencies.Entries[i]);
        if (registrations[i] == NULL) {
            WARNING("__PlatformActivationPrepare: node %u dependency %u node %u has no callbacks (%u)",
                    entry->Firmware.FirmwareNode, i, dependencies.Entries[i].NodeOffset, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }

        if (registrations[i]->References == UINT32_MAX) {
            ERROR("__PlatformActivationPrepare: node %u dependency %u node %u reference count overflow (%u)",
                  entry->Firmware.FirmwareNode, i, registrations[i]->Node, OS_EOVERFLOW);
            return OS_EOVERFLOW;
        }
    }

    activation = calloc(1, sizeof(struct PlatformActivation));
    if (activation == NULL) {
        ERROR("__PlatformActivationPrepare: node %u could not allocate activation state (%u)",
              entry->Firmware.FirmwareNode, OS_EOOM);
        return OS_EOOM;
    }

    activation->Principal = principal;
    // Save state before invoking callbacks. If later setup or cleanup fails,
    // the same process can retry without losing tokens that still need release.
    entry->Activation = activation;

    // The firmware plan lists parents first. Fixed entries need no callback.
    // Each completed request adds a token to release during cleanup.
    for (uint32_t i = 0; i < dependencies.Count; i++) {
        if (registrations[i] == NULL) {
            continue;
        }

        lease = &activation->Leases[activation->Count];
        lease->Registration = registrations[i];
        lease->PlanIndex = i;
        // Several entries can use the same registration. Earlier requests in
        // this loop may have increased its count since the initial checks.
        if (registrations[i]->References == UINT32_MAX) {
            ERROR("__PlatformActivationPrepare: node %u dependency %u node %u reference count overflow (%u)",
                  entry->Firmware.FirmwareNode, i, registrations[i]->Node, OS_EOVERFLOW);
            cleanup = __PlatformActivationRelease(entry);
            if (cleanup != OS_EOK) {
                return cleanup;
            }
            return OS_EOVERFLOW;
        }

        status = registrations[i]->Operations->Acquire(
            registrations[i]->Context,
            &dependencies.Entries[i],
            &lease->Token
        );
        if (status != OS_EOK) {
            ERROR("__PlatformActivationPrepare: node %u dependency %u node %u request failed (%u)",
                  entry->Firmware.FirmwareNode, i, registrations[i]->Node, status);
            cleanup = __PlatformActivationRelease(entry);
            if (cleanup != OS_EOK) {
                return cleanup;
            }
            return status;
        }
        // Count only successful requests so cleanup never passes a token from
        // a failed request to the release callback.
        registrations[i]->References++;
        activation->Count++;

        // A supply is only reserved by Acquire. Switch it on unless the
        // driver runs it itself. An owner that cannot switch has a supply
        // that is always on. The release above undoes this switch too.
        if (dependencies.Entries[i].Kind == FdtPlatformSupply && !(managed & (1U << i)) &&
            registrations[i]->Operations->SupplySwitch != NULL) {
            status = registrations[i]->Operations->SupplySwitch(registrations[i]->Context, lease->Token, 1);
            if (status != OS_EOK) {
                ERROR("__PlatformActivationPrepare: node %u supply %s could not be switched on (%u)",
                      entry->Firmware.FirmwareNode, dependencies.Entries[i].Property, status);
                cleanup = __PlatformActivationRelease(entry);
                if (cleanup != OS_EOK) {
                    return cleanup;
                }
                return status;
            }
        }
    }

    activation->Prepared = 1;
    return OS_EOK;
}

int
PlatformIsActivationReady(
    _In_ const struct PlatformEntry* entry)
{
    return entry->Activation != NULL && entry->Activation->Prepared;
}

int
PlatformIsPreparedBy(
    _In_ const struct PlatformEntry* entry,
    _In_ uuid_t                      principal)
{
    return PlatformIsActivationReady(entry) && entry->Activation->Principal == principal;
}

int
PlatformIsRuntimeBusy(
    _In_ const struct PlatformEntry* entry)
{
    unsigned int i;

    // Partial setup may still have dependency tokens. These must be released
    // before removal, even if preparation never completed.
    if (entry->Activation != NULL || entry->Controller != NULL) {
        return 1;
    }
    for (i = 0; i < entry->Firmware.InterruptCount; i++) {
        if (entry->Interrupts[i].Allocation != UUID_INVALID) {
            return 1;
        }
    }
    return 0;
}

oserr_t
PlatformActivationControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum DeviceStage      stage)
{
    oserr_t      status;
    unsigned int i;

    if (principal == UUID_INVALID) {
        ERROR("PlatformActivationControl: node %u stage %u has no valid principal (%u)",
              entry->Firmware.FirmwareNode, stage, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {
        ERROR("PlatformActivationControl: node %u has invalid activation stage %u (%u)",
              entry->Firmware.FirmwareNode, stage, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (entry->Activation != NULL && entry->Activation->Principal != principal) {
        ERROR("PlatformActivationControl: node %u stage %u requested by a different principal (%u)",
              entry->Firmware.FirmwareNode, stage, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    if (stage == DeviceStart) {
        if (!PlatformIsActivationReady(entry)) {
            WARNING("PlatformActivationControl: node %u cannot start before preparation (%u)",
                    entry->Firmware.FirmwareNode, OS_EBUSY);
            return OS_EBUSY;
        }
        // Native masters have no generic bus-master bit. The peripheral driver
        // starts its engine only after buffers and interrupt handlers are ready.
        return OS_EOK;
    }

    if (stage == DevicePrepare && PlatformIsActivationReady(entry)) {
        return OS_EOK;
    }

    // A device that works as a GPIO or clock controller must stay prepared
    // while other devices may send it requests. The driver disables its
    // controller kinds first.
    if (entry->Controller != NULL) {
        WARNING("PlatformActivationControl: node %u stage %u while it works as a controller (%u)",
                entry->Firmware.FirmwareNode, stage, OS_EBUSY);
        return OS_EBUSY;
    }

    // Before stopping or preparing again, DMA and IRQ users must finish cleanup.
    // They may still need clocks or power after the driver stops its engine.
    if (entry->Activation != NULL) {
        if (entry->DmaReferences != 0) {
            WARNING("PlatformActivationControl: node %u stage %u still has %u DMA references (%u)",
                    entry->Firmware.FirmwareNode, stage, entry->DmaReferences, OS_EBUSY);
            return OS_EBUSY;
        }

        for (i = 0; i < entry->Firmware.InterruptCount; i++) {
            if (entry->Interrupts[i].Allocation != UUID_INVALID) {
                WARNING("PlatformActivationControl: node %u stage %u interrupt %u is still allocated (%u)",
                        entry->Firmware.FirmwareNode, stage, i, OS_EBUSY);
                return OS_EBUSY;
            }
        }

        status = __PlatformActivationRelease(entry);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (stage == DeviceStop) {
        return OS_EOK;
    }

    status = __PlatformActivationPrepare(entry, principal);
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

static int
__PlatformInterruptsAllocated(
    _In_ const struct PlatformEntry* entry)
{
    for (unsigned int i = 0; i < entry->Firmware.InterruptCount; i++) {
        if (entry->Interrupts[i].Allocation != UUID_INVALID) {
            return 1;
        }
    }
    return 0;
}

void
PlatformActivationEndLocked(
    _InOut_ struct PlatformEntry* entry)
{
    oserr_t status;

    // The driver's supply choices end with the device.
    entry->SupplyManaged = 0;
    entry->SupplyPrincipal = UUID_INVALID;

    if (entry->Activation == NULL) {
        return;
    }

    // DMA and interrupt users keep clocks and supplies in use, so a device
    // that still has them keeps its dependencies. Bus removal reports it.
    if (entry->DmaReferences != 0 || __PlatformInterruptsAllocated(entry)) {
        WARNING("PlatformActivationEndLocked: node %u is released with DMA or interrupts in use",
                entry->Firmware.FirmwareNode);
        return;
    }

    status = __PlatformActivationRelease(entry);
    if (status != OS_EOK) {
        ERROR("PlatformActivationEndLocked: node %u dependencies could not be released (%u)",
              entry->Firmware.FirmwareNode, status);
    }
}

static oserr_t
__PlatformDependencyLeaseFor(
    _In_  struct PlatformEntry*              entry,
    _In_  uuid_t                             principal,
    _In_  uint32_t                           index,
    _In_  enum FdtPlatformDependencyKind     kind,
    _Out_ struct __PlatformDependencyLease** leaseOut)
{
    struct PlatformActivation*     prepared = entry->Activation;
    struct FdtPlatformDependencies dependencies;
    oserr_t                        status;

    if (prepared == NULL || !prepared->Prepared) {
        WARNING("__PlatformDependencyLeaseFor: node %u dependency %u is used before preparation (%u)",
                entry->Firmware.FirmwareNode, index, OS_EBUSY);
        return OS_EBUSY;
    }

    if (prepared->Principal != principal) {
        ERROR("__PlatformDependencyLeaseFor: node %u dependency %u requested by a different principal (%u)",
              entry->Firmware.FirmwareNode, index, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    // The plan is decoded again to check the kind. The tree cannot change, so
    // indices match the ones saved during preparation.
    status = FdtPlatformDependencies(entry->Bus->Tree, entry->Firmware.FirmwareNode, &dependencies);
    if (status != OS_EOK) {
        ERROR("__PlatformDependencyLeaseFor: node %u could not build dependency plan (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    if (index >= dependencies.Count || dependencies.Entries[index].Kind != kind) {
        ERROR("__PlatformDependencyLeaseFor: node %u dependency %u is not of kind %u (%u)",
              entry->Firmware.FirmwareNode, index, (uint32_t)kind, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < prepared->Count; i++) {
        if (prepared->Leases[i].PlanIndex == index) {
            *leaseOut = &prepared->Leases[i];
            return OS_EOK;
        }
    }

    // Fixed entries need no owner, so they have no lease and no operations.
    TRACE("__PlatformDependencyLeaseFor: node %u dependency %u is fixed", entry->Firmware.FirmwareNode, index);
    return OS_ENOTSUPPORTED;
}

oserr_t
PlatformDependencyClockRate(
    _In_  struct PlatformEntry* entry,
    _In_  uuid_t                principal,
    _In_  uint32_t              index,
    _Out_ uint64_t*             rate)
{
    struct __PlatformDependencyLease* lease;
    oserr_t                           status;

    status = __PlatformDependencyLeaseFor(entry, principal, index, FdtPlatformClock, &lease);
    if (status != OS_EOK) {
        return status;
    }

    if (lease->Registration->Operations->ClockRate == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return lease->Registration->Operations->ClockRate(lease->Registration->Context, lease->Token, rate);
}

oserr_t
PlatformDependencySupplySwitch(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ uint32_t              index,
    _In_ int                   enable)
{
    struct __PlatformDependencyLease* lease;
    oserr_t                           status;

    status = __PlatformDependencyLeaseFor(entry, principal, index, FdtPlatformSupply, &lease);
    if (status != OS_EOK) {
        return status;
    }

    if (lease->Registration->Operations->SupplySwitch == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return lease->Registration->Operations->SupplySwitch(lease->Registration->Context, lease->Token, enable);
}

oserr_t
PlatformDependencySupplyVoltage(
    _In_  struct PlatformEntry* entry,
    _In_  uuid_t                principal,
    _In_  uint32_t              index,
    _Out_ uint32_t*             microvolts)
{
    struct __PlatformDependencyLease* lease;
    oserr_t                           status;

    status = __PlatformDependencyLeaseFor(entry, principal, index, FdtPlatformSupply, &lease);
    if (status != OS_EOK) {
        return status;
    }

    if (lease->Registration->Operations->SupplyVoltage == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return lease->Registration->Operations->SupplyVoltage(lease->Registration->Context, lease->Token, microvolts);
}

oserr_t
PlatformDependencySetSupplyVoltage(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ uint32_t              index,
    _In_ uint32_t              minimum,
    _In_ uint32_t              maximum)
{
    struct __PlatformDependencyLease* lease;
    oserr_t                           status;

    if (minimum > maximum) {
        return OS_EINVALPARAMS;
    }

    status = __PlatformDependencyLeaseFor(entry, principal, index, FdtPlatformSupply, &lease);
    if (status != OS_EOK) {
        return status;
    }

    if (lease->Registration->Operations->SupplySetVoltage == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return lease->Registration->Operations->SupplySetVoltage(
        lease->Registration->Context,
        lease->Token,
        minimum,
        maximum
    );
}
