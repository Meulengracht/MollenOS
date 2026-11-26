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

#include <bus/platform/records.h>
#include <bus/platform/owners/owner-list.h>
#include <bus/platform/requests/ethernet.h>
#include <bus/platform/lifecycle/plan.h>
#include <bus/platform/requests/prepare.h>
#include <bus/platform/requests/dma.h>
#include <bus/platform/requests/interrupts.h>
#include <bus/platform/requests/supply.h>

/**
 * @brief One dependency that a device holds: its owner, and the token that
 * the owner's Acquire returned. Release receives the token when setup is undone.
 * PlanIndex is the entry's position in the device's dependency plan, which
 * the optional operations use to select a dependency.
 */
struct __PreparedDependency {
    struct PlatformDependencyOwner* Owner;
    void*                           Token;
    uint32_t                        PlanIndex;
};

/**
 * @brief How far the preparation of a device has come.
 */
enum PlatformPreparationState {
    // Some dependencies may be acquired. Preparation is still running, failed
    // part way, or a release failed and waits for a retry.
    PlatformPreparationPartial,
    // Every dependency of the plan is acquired, so the device is prepared.
    PlatformPreparationComplete
};

/**
 * @brief Tracks one process's device preparation, including partial setup.
 * Count covers the acquired dependencies in setup order. State becomes
 * PlatformPreparationComplete only after every dependency is acquired. If
 * cleanup fails, keep the remaining tokens for retry.
 */
struct PlatformPreparation {
    uuid_t                        Principal;
    enum PlatformPreparationState State;
    uint32_t                      Count;
    struct __PreparedDependency   Dependencies[FDT_PLATFORM_MAX_DEPENDENCIES];
};

static oserr_t
__ReleaseDependencies(
    _InOut_ struct PlatformEntry* entry)
{
    struct PlatformPreparation*  preparation = entry->Preparation;
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    // The device stops being prepared before any dependency is released,
    // even if cleanup fails. Release children before parents by reversing
    // the setup order.
    preparation->State = PlatformPreparationPartial;
    while (preparation->Count) {
        prepared = &preparation->Dependencies[preparation->Count - 1];

        status = prepared->Owner->Operations->Release(
            prepared->Owner->Context,
            prepared->Token
        );
        if (status != OS_EOK) {
            ERROR("__ReleaseDependencies: node %u dependency %u node %u release failed (%u)",
                  entry->Firmware.FirmwareNode, preparation->Count - 1,
                  prepared->Owner->Node, status);
            // Keep this and all earlier dependencies. A parent must stay
            // available until its children have been released.
            return status;
        }
        prepared->Owner->Users--;
        preparation->Count--;
    }

    free(preparation);
    entry->Preparation = NULL;
    return OS_EOK;
}

// Ends a prepare that failed part way: what it acquired is given back. When
// that fails as well, the device keeps the remaining tokens, and the driver
// gets the cleanup error, because that is the one it must act on.
static oserr_t
__PrepareFailed(
    _InOut_ struct PlatformEntry* entry,
    _In_    oserr_t               status)
{
    oserr_t cleanup;

    cleanup = __ReleaseDependencies(entry);
    if (cleanup != OS_EOK) {
        return cleanup;
    }
    return status;
}

// Finds the owner of every dependency that is not fixed and checks that its
// user count can grow. Leaves NULL for fixed entries. Changes nothing else.
static oserr_t
__PrepareFindOwners(
    _In_  struct PlatformEntry*            entry,
    _Out_ struct PlatformDependencyOwner** owners)
{
    // Every dependency that is not fixed must have an owner before hardware
    // changes. If an owner has not registered yet, preparation can be retried
    // after it has.
    for (uint32_t i = 0; i < entry->PlanCount; i++) {
        if (entry->Plan[i].Fixed) {
            continue;
        }

        owners[i] = PlatformDependencyFindOwner(entry->Bus, &entry->Plan[i]);
        if (owners[i] == NULL) {
            WARNING("__PrepareFindOwners: node %u dependency %u node %u has no owner (%u)",
                    entry->Firmware.FirmwareNode, i, entry->Plan[i].NodeOffset, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }

        if (owners[i]->Users == UINT32_MAX) {
            ERROR("__PrepareFindOwners: node %u dependency %u node %u user count overflow (%u)",
                  entry->Firmware.FirmwareNode, i, owners[i]->Node, OS_EOVERFLOW);
            return OS_EOVERFLOW;
        }
    }
    return OS_EOK;
}

// Acquires plan entry index from owner and adds its token to preparation.
// Switches a supply on unless the driver manages it. On failure, the tokens
// acquired so far stay in preparation for the caller to release.
static oserr_t
__PrepareAcquire(
    _InOut_ struct PlatformEntry*           entry,
    _InOut_ struct PlatformPreparation*     preparation,
    _In_    struct PlatformDependencyOwner* owner,
    _In_    uint32_t                        index,
    _In_    uint32_t                        managed)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    prepared = &preparation->Dependencies[preparation->Count];
    prepared->Owner = owner;
    prepared->PlanIndex = index;
    // Several entries can have the same owner. Earlier entries in this
    // loop may have increased its user count since the initial checks.
    if (owner->Users == UINT32_MAX) {
        ERROR("__PrepareAcquire: node %u dependency %u node %u user count overflow (%u)",
              entry->Firmware.FirmwareNode, index, owner->Node, OS_EOVERFLOW);
        return OS_EOVERFLOW;
    }

    status = owner->Operations->Acquire(
        owner->Context,
        &entry->Plan[index],
        &prepared->Token
    );
    if (status != OS_EOK) {
        ERROR("__PrepareAcquire: node %u dependency %u node %u could not be acquired (%u)",
              entry->Firmware.FirmwareNode, index, owner->Node, status);
        return status;
    }
    // Count only acquired dependencies, so cleanup never passes a token
    // from a failed Acquire to Release.
    owner->Users++;
    preparation->Count++;

    // A supply is only reserved by Acquire. Switch it on unless the
    // driver runs it itself. An owner that cannot switch has a supply
    // that is always on. The release above undoes this switch too.
    if (entry->Plan[index].Kind == FdtPlatformSupply && !(managed & (1U << index)) &&
        owner->Operations->SupplySwitch != NULL) {
        status = owner->Operations->SupplySwitch(owner->Context, prepared->Token, 1);
        if (status != OS_EOK) {
            ERROR("__PrepareAcquire: node %u supply %s could not be switched on (%u)",
                  entry->Firmware.FirmwareNode, entry->Plan[index].Property, status);
            return status;
        }
    }
    return OS_EOK;
}

// Steps:
// 1. Check the plan, the supply choices and the Ethernet MAC.
// 2. Find an owner for each dependency (__PrepareFindOwners).
// 3. Record the preparation in entry.
// 4. Acquire each dependency in plan order (__PrepareAcquire).
// Every check runs before hardware changes. The plan lists parents first,
// so a parent is acquired before its children. A failure in step 4 releases
// what was acquired.
static oserr_t
__PrepareDependencies(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal)
{
    struct PlatformDependencyOwner* owners[FDT_PLATFORM_MAX_DEPENDENCIES] = { 0 };
    struct PlatformPreparation*     preparation;
    uint32_t                        managed;
    oserr_t                         status;

    // The plan was decoded when the bus collected the device. One that did
    // not decode is reported here, the first time a driver needs it.
    status = PlatformPlanRequire(entry);
    if (status != OS_EOK) {
        ERROR("__PrepareDependencies: node %u dependency plan did not decode (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // Supplies the driver runs itself, chosen with DeviceSupplyManage. A
    // choice made by an earlier driver of this device does not carry over.
    PlatformSupplyChoicesFor(entry, principal);
    managed = entry->SupplyManaged;

    // An Ethernet MAC that the bus cannot bring up is rejected before any
    // dependency is enabled.
    status = PlatformEthernetCheckPrepare(entry);
    if (status != OS_EOK) {
        return status;
    }

    status = __PrepareFindOwners(entry, owners);
    if (status != OS_EOK) {
        return status;
    }

    preparation = calloc(1, sizeof(struct PlatformPreparation));
    if (preparation == NULL) {
        ERROR("__PrepareDependencies: node %u could not allocate its preparation state (%u)",
              entry->Firmware.FirmwareNode, OS_EOOM);
        return OS_EOOM;
    }

    preparation->Principal = principal;
    // Save state before calling the owners. If later setup or cleanup fails,
    // the same process can retry without losing tokens that still need release.
    entry->Preparation = preparation;

    // The firmware plan lists parents first. Fixed entries need no owner.
    // Each acquired dependency adds a token to release during cleanup.
    for (uint32_t i = 0; i < entry->PlanCount; i++) {
        if (owners[i] == NULL) {
            continue;
        }

        status = __PrepareAcquire(entry, preparation, owners[i], i, managed);
        if (status != OS_EOK) {
            return __PrepareFailed(entry, status);
        }
    }

    preparation->State = PlatformPreparationComplete;
    return OS_EOK;
}

int
PlatformIsPrepared(
    _In_ const struct PlatformEntry* entry)
{
    return entry->Preparation != NULL && entry->Preparation->State == PlatformPreparationComplete;
}

int
PlatformIsPreparedBy(
    _In_ const struct PlatformEntry* entry,
    _In_ uuid_t                      principal)
{
    return PlatformIsPrepared(entry) && entry->Preparation->Principal == principal;
}

oserr_t
PlatformRequirePreparedBy(
    _In_ const struct PlatformEntry* entry,
    _In_ uuid_t                      principal,
    _In_ const char*                 request)
{
    if (PlatformIsPreparedBy(entry, principal)) {
        return OS_EOK;
    }

    // A device that another process prepared is a permission problem. One
    // that nobody finished preparing only needs DevicePrepare first.
    if (PlatformIsPrepared(entry)) {
        ERROR("PlatformRequirePreparedBy: node %u %s refused, another process prepared the device (%u)",
              entry->Firmware.FirmwareNode, request, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    WARNING("PlatformRequirePreparedBy: node %u %s refused before preparation (%u)",
            entry->Firmware.FirmwareNode, request, OS_EBUSY);
    return OS_EBUSY;
}

int
PlatformIsRuntimeBusy(
    _In_ const struct PlatformEntry* entry)
{
    // Partial setup may still have dependency tokens. These must be released
    // before removal, even if preparation never completed.
    if (entry->Preparation != NULL || entry->Controller != NULL) {
        return 1;
    }
    return PlatformInterruptsInUse(entry, NULL);
}

oserr_t
PlatformDeviceSetStage(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum DeviceStage      stage)
{
    oserr_t  status;
    uint32_t i;

    if (principal == UUID_INVALID) {
        ERROR("PlatformDeviceSetStage: node %u stage %u has no valid principal (%u)",
              entry->Firmware.FirmwareNode, stage, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {
        ERROR("PlatformDeviceSetStage: node %u has invalid stage %u (%u)",
              entry->Firmware.FirmwareNode, stage, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (entry->Preparation != NULL && entry->Preparation->Principal != principal) {
        ERROR("PlatformDeviceSetStage: node %u stage %u requested by a different principal (%u)",
              entry->Firmware.FirmwareNode, stage, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    if (stage == DeviceStart) {
        if (!PlatformIsPrepared(entry)) {
            WARNING("PlatformDeviceSetStage: node %u cannot start before preparation (%u)",
                    entry->Firmware.FirmwareNode, OS_EBUSY);
            return OS_EBUSY;
        }
        // Native masters have no generic bus-master bit. The peripheral driver
        // starts its engine only after buffers and interrupt handlers are ready.
        return OS_EOK;
    }

    if (stage == DevicePrepare && PlatformIsPrepared(entry)) {
        return OS_EOK;
    }

    // A device that works as a GPIO or clock controller must stay prepared
    // while other devices may send it requests. The driver disables its
    // controller kinds first.
    if (entry->Controller != NULL) {
        WARNING("PlatformDeviceSetStage: node %u stage %u while it works as a controller (%u)",
                entry->Firmware.FirmwareNode, stage, OS_EBUSY);
        return OS_EBUSY;
    }

    // Before stopping or preparing again, DMA and IRQ users must finish cleanup.
    // They may still need clocks or power after the driver stops its engine.
    if (entry->Preparation != NULL) {
        if (PlatformDmaInUse(entry)) {
            WARNING("PlatformDeviceSetStage: node %u stage %u still has %u DMA references (%u)",
                    entry->Firmware.FirmwareNode, stage, entry->DmaReferences, OS_EBUSY);
            return OS_EBUSY;
        }

        if (PlatformInterruptsInUse(entry, &i)) {
            WARNING("PlatformDeviceSetStage: node %u stage %u interrupt %u is still allocated (%u)",
                    entry->Firmware.FirmwareNode, stage, i, OS_EBUSY);
            return OS_EBUSY;
        }

        status = __ReleaseDependencies(entry);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (stage == DeviceStop) {
        return OS_EOK;
    }

    status = __PrepareDependencies(entry, principal);
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

void
PlatformPreparationEnd(
    _InOut_ struct PlatformEntry* entry)
{
    oserr_t status;

    // The driver's supply choices end with the device.
    PlatformSupplyChoicesClear(entry);

    if (entry->Preparation == NULL) {
        return;
    }

    // DMA and interrupt users keep clocks and supplies in use, so a device
    // that still has them keeps its dependencies. Bus removal reports it.
    if (PlatformDmaInUse(entry) || PlatformInterruptsInUse(entry, NULL)) {
        WARNING("PlatformPreparationEnd: node %u is released with DMA or interrupts in use",
                entry->Firmware.FirmwareNode);
        return;
    }

    status = __ReleaseDependencies(entry);
    if (status != OS_EOK) {
        ERROR("PlatformPreparationEnd: node %u dependencies could not be released (%u)",
              entry->Firmware.FirmwareNode, status);
    }
}

static oserr_t
__PreparedDependencyFind(
    _In_  struct PlatformEntry*          entry,
    _In_  uuid_t                         principal,
    _In_  uint32_t                       index,
    _In_  enum FdtPlatformDependencyKind kind,
    _Out_ struct __PreparedDependency**  preparedOut)
{
    struct PlatformPreparation* preparation = entry->Preparation;
    oserr_t                     status;

    status = PlatformRequirePreparedBy(entry, principal, "dependency request");
    if (status != OS_EOK) {
        return status;
    }

    // A prepared device has a plan, and the index of an entry never changes.
    if (index >= entry->PlanCount || entry->Plan[index].Kind != kind) {
        ERROR("__PreparedDependencyFind: node %u dependency %u is not of kind %u (%u)",
              entry->Firmware.FirmwareNode, index, (uint32_t)kind, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < preparation->Count; i++) {
        if (preparation->Dependencies[i].PlanIndex == index) {
            *preparedOut = &preparation->Dependencies[i];
            return OS_EOK;
        }
    }

    // Fixed entries need no owner, so they have no token and no operations.
    TRACE("__PreparedDependencyFind: node %u dependency %u is fixed", entry->Firmware.FirmwareNode, index);
    return OS_ENOTSUPPORTED;
}

oserr_t
PlatformPreparedClockRate(
    _In_  struct PlatformEntry* entry,
    _In_  uuid_t                principal,
    _In_  uint32_t              index,
    _Out_ uint64_t*             rate)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(entry, principal, index, FdtPlatformClock, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->ClockRate == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->ClockRate(prepared->Owner->Context, prepared->Token, rate);
}

oserr_t
PlatformPreparedSupplySwitch(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ uint32_t              index,
    _In_ int                   enable)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(entry, principal, index, FdtPlatformSupply, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->SupplySwitch == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->SupplySwitch(prepared->Owner->Context, prepared->Token, enable);
}

oserr_t
PlatformPreparedSupplyVoltage(
    _In_  struct PlatformEntry* entry,
    _In_  uuid_t                principal,
    _In_  uint32_t              index,
    _Out_ uint32_t*             microvolts)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(entry, principal, index, FdtPlatformSupply, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->SupplyVoltage == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->SupplyVoltage(prepared->Owner->Context, prepared->Token, microvolts);
}

oserr_t
PlatformPreparedSupplySetVoltage(
    _In_ struct PlatformEntry* entry,
    _In_ uuid_t                principal,
    _In_ uint32_t              index,
    _In_ uint32_t              minimum,
    _In_ uint32_t              maximum)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    if (minimum > maximum) {
        return OS_EINVALPARAMS;
    }

    status = __PreparedDependencyFind(entry, principal, index, FdtPlatformSupply, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->SupplySetVoltage == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->SupplySetVoltage(
        prepared->Owner->Context,
        prepared->Token,
        minimum,
        maximum
    );
}
