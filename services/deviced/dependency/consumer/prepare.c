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
 * Preparation of a device for its driver.
 *
 * DevicePrepare acquires every dependency of the device from its owner, in the
 * order of the device's dependency plan. DeviceStop releases them in reverse
 * order. The tokens are kept per device, so a release that fails can be tried
 * again. The functions at the end of the file let the device's driver use one
 * prepared clock or supply, selected by its position in the plan.
 *
 * The bus of the device knows what else uses it, such as DMA grants and
 * interrupt sources. It passes its checks in struct DmConsumerStageChecks.
 */

#include <ddk/utils.h>
#include <stdlib.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

/**
 * @brief One dependency that a device holds: its owner, and the token that
 * the owner's Acquire returned. Release receives the token when setup is undone.
 * PlanIndex is the entry's position in the device's dependency plan, which
 * the optional operations use to select a dependency.
 */
struct __PreparedDependency {
    struct DmDependencyOwner* Owner;
    void*                     Token;
    uint32_t                  PlanIndex;
};

/**
 * @brief How far the preparation of a device has come.
 */
enum DmPreparationState {
    // Some dependencies may be acquired. Preparation is still running, failed
    // part way, or a release failed and waits for a retry.
    DmPreparationPartial,
    // Every dependency of the plan is acquired, so the device is prepared.
    DmPreparationComplete
};

/**
 * @brief Tracks one process's device preparation, including partial setup.
 * Count covers the acquired dependencies in setup order. State becomes
 * DmPreparationComplete only after every dependency is acquired. If
 * cleanup fails, keep the remaining tokens for retry.
 */
struct DmPreparation {
    uuid_t                      Principal;
    enum DmPreparationState     State;
    uint32_t                    Count;
    struct __PreparedDependency Dependencies[FDT_PLATFORM_MAX_DEPENDENCIES];
};

oserr_t
DmConsumerRelease(
    _InOut_ struct DmDependencyConsumer* consumer)
{
    struct DmPreparation*        preparation = consumer->Preparation;
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    // The device stops being prepared before any dependency is released,
    // even if cleanup fails. Release children before parents by reversing
    // the setup order.
    preparation->State = DmPreparationPartial;
    while (preparation->Count) {
        prepared = &preparation->Dependencies[preparation->Count - 1];

        status = prepared->Owner->Operations->Release(
            prepared->Owner->Context,
            prepared->Token
        );
        if (status != OS_EOK) {
            ERROR("DmConsumerRelease: node %u dependency %u node %u release failed (%u)",
                  consumer->Node, preparation->Count - 1,
                  prepared->Owner->Node, status);
            // Keep this and all earlier dependencies. A parent must stay
            // available until its children have been released.
            return status;
        }
        prepared->Owner->Users--;
        preparation->Count--;
    }

    free(preparation);
    consumer->Preparation = NULL;
    return OS_EOK;
}

// Ends a prepare that failed part way: what it acquired is given back. When
// that fails as well, the device keeps the remaining tokens, and the driver
// gets the cleanup error, because that is the one it must act on.
static oserr_t
__PrepareFailed(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    oserr_t                      status)
{
    oserr_t cleanup;

    cleanup = DmConsumerRelease(consumer);
    if (cleanup != OS_EOK) {
        return cleanup;
    }
    return status;
}

// Finds the owner of every dependency that is not fixed and checks that its
// user count can grow. Leaves NULL for fixed entries. Changes nothing else.
static oserr_t
__PrepareFindOwners(
    _In_  struct DmDependencyConsumer* consumer,
    _Out_ struct DmDependencyOwner**   owners)
{
    // Every dependency that is not fixed must have an owner before hardware
    // changes. If an owner has not registered yet, preparation can be retried
    // after it has.
    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        if (consumer->Plan[i].Fixed) {
            continue;
        }

        owners[i] = DmDependencyFindOwner(&consumer->Plan[i]);
        if (owners[i] == NULL) {
            WARNING("__PrepareFindOwners: node %u dependency %u node %u has no owner (%u)",
                    consumer->Node, i, consumer->Plan[i].NodeOffset, OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }

        if (owners[i]->Users == UINT32_MAX) {
            ERROR("__PrepareFindOwners: node %u dependency %u node %u user count overflow (%u)",
                  consumer->Node, i, owners[i]->Node, OS_EOVERFLOW);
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
    _InOut_ struct DmDependencyConsumer* consumer,
    _InOut_ struct DmPreparation*        preparation,
    _In_    struct DmDependencyOwner*    owner,
    _In_    uint32_t                     index,
    _In_    uint32_t                     managed)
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
              consumer->Node, index, owner->Node, OS_EOVERFLOW);
        return OS_EOVERFLOW;
    }

    status = owner->Operations->Acquire(
        owner->Context,
        &consumer->Plan[index],
        &prepared->Token
    );
    if (status != OS_EOK) {
        ERROR("__PrepareAcquire: node %u dependency %u node %u could not be acquired (%u)",
              consumer->Node, index, owner->Node, status);
        return status;
    }
    // Count only acquired dependencies, so cleanup never passes a token
    // from a failed Acquire to Release.
    owner->Users++;
    preparation->Count++;

    // A supply is only reserved by Acquire. Switch it on unless the
    // driver runs it itself. An owner that cannot switch has a supply
    // that is always on. The release above undoes this switch too.
    if (consumer->Plan[index].Kind == FdtPlatformSupply && !(managed & (1U << index)) &&
        owner->Operations->SupplySwitch != NULL) {
        status = owner->Operations->SupplySwitch(owner->Context, prepared->Token, 1);
        if (status != OS_EOK) {
            ERROR("__PrepareAcquire: node %u supply %s could not be switched on (%u)",
                  consumer->Node, consumer->Plan[index].Property, status);
            return status;
        }
    }
    return OS_EOK;
}

// Steps:
// 1. Check the plan, the supply choices and the rule of the bus.
// 2. Find an owner for each dependency (__PrepareFindOwners).
// 3. Record the preparation in consumer.
// 4. Acquire each dependency in plan order (__PrepareAcquire).
// Every check runs before hardware changes. The plan lists parents first,
// so a parent is acquired before its children. A failure in step 4 releases
// what was acquired.
static oserr_t
__PrepareDependencies(
    _InOut_ struct DmDependencyConsumer*        consumer,
    _In_    uuid_t                              principal,
    _In_    const struct DmConsumerStageChecks* checks)
{
    struct DmDependencyOwner* owners[FDT_PLATFORM_MAX_DEPENDENCIES] = { 0 };
    struct DmPreparation*     preparation;
    uint32_t                  managed;
    oserr_t                   status;

    // The plan was decoded when the bus collected the device. One that did
    // not decode is reported here, the first time a driver needs it.
    status = DmConsumerPlanRequire(consumer);
    if (status != OS_EOK) {
        ERROR("__PrepareDependencies: node %u dependency plan did not decode (%u)",
              consumer->Node, status);
        return status;
    }

    // Supplies the driver runs itself, chosen with DeviceSupplyManage. A
    // choice made by an earlier driver of this device does not carry over.
    DmConsumerSupplyChoicesFor(consumer, principal);
    managed = consumer->SupplyManaged;

    // A device that its bus cannot bring up is rejected before any
    // dependency is enabled. The check logs the reason.
    if (checks->CheckPrepare != NULL) {
        status = checks->CheckPrepare(checks->Context);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = __PrepareFindOwners(consumer, owners);
    if (status != OS_EOK) {
        return status;
    }

    preparation = calloc(1, sizeof(struct DmPreparation));
    if (preparation == NULL) {
        ERROR("__PrepareDependencies: node %u could not allocate its preparation state (%u)",
              consumer->Node, OS_EOOM);
        return OS_EOOM;
    }

    preparation->Principal = principal;
    // Save state before calling the owners. If later setup or cleanup fails,
    // the same process can retry without losing tokens that still need release.
    consumer->Preparation = preparation;

    // The firmware plan lists parents first. Fixed entries need no owner.
    // Each acquired dependency adds a token to release during cleanup.
    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        if (owners[i] == NULL) {
            continue;
        }

        status = __PrepareAcquire(consumer, preparation, owners[i], i, managed);
        if (status != OS_EOK) {
            return __PrepareFailed(consumer, status);
        }
    }

    preparation->State = DmPreparationComplete;
    return OS_EOK;
}

int
DmConsumerIsPrepared(
    _In_ const struct DmDependencyConsumer* consumer)
{
    return consumer->Preparation != NULL && consumer->Preparation->State == DmPreparationComplete;
}

int
DmConsumerIsPreparedBy(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uuid_t                             principal)
{
    return DmConsumerIsPrepared(consumer) && consumer->Preparation->Principal == principal;
}

oserr_t
DmConsumerRequirePreparedBy(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uuid_t                             principal,
    _In_ const char*                        request)
{
    if (DmConsumerIsPreparedBy(consumer, principal)) {
        return OS_EOK;
    }

    // A device that another process prepared is a permission problem. One
    // that nobody finished preparing only needs DevicePrepare first.
    if (DmConsumerIsPrepared(consumer)) {
        ERROR("DmConsumerRequirePreparedBy: node %u %s refused, another process prepared the device (%u)",
              consumer->Node, request, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    WARNING("DmConsumerRequirePreparedBy: node %u %s refused before preparation (%u)",
            consumer->Node, request, OS_EBUSY);
    return OS_EBUSY;
}

oserr_t
DmConsumerSetStage(
    _InOut_ struct DmDependencyConsumer*        consumer,
    _In_    uuid_t                              principal,
    _In_    enum DeviceStage                    stage,
    _In_    const struct DmConsumerStageChecks* checks)
{
    oserr_t status;

    if (principal == UUID_INVALID) {
        ERROR("DmConsumerSetStage: node %u stage %u has no valid principal (%u)",
              consumer->Node, stage, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    if (stage != DevicePrepare && stage != DeviceStart && stage != DeviceStop) {
        ERROR("DmConsumerSetStage: node %u has invalid stage %u (%u)",
              consumer->Node, stage, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (consumer->Preparation != NULL && consumer->Preparation->Principal != principal) {
        ERROR("DmConsumerSetStage: node %u stage %u requested by a different principal (%u)",
              consumer->Node, stage, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    if (stage == DeviceStart) {
        if (!DmConsumerIsPrepared(consumer)) {
            WARNING("DmConsumerSetStage: node %u cannot start before preparation (%u)",
                    consumer->Node, OS_EBUSY);
            return OS_EBUSY;
        }
        // Native masters have no generic bus-master bit. The peripheral driver
        // starts its engine only after buffers and interrupt handlers are ready.
        return OS_EOK;
    }

    if (stage == DevicePrepare && DmConsumerIsPrepared(consumer)) {
        return OS_EOK;
    }

    // A device that works as a GPIO or clock controller must stay prepared
    // while other devices may send it requests. The driver disables its
    // controller kinds first.
    if (consumer->Controller != NULL) {
        WARNING("DmConsumerSetStage: node %u stage %u while it works as a controller (%u)",
                consumer->Node, stage, OS_EBUSY);
        return OS_EBUSY;
    }

    // Before stopping or preparing again, the users that the bus knows of,
    // such as DMA and interrupts, must finish cleanup. They may still need
    // clocks or power after the driver stops its engine. The check logs what
    // is still in use.
    if (consumer->Preparation != NULL) {
        status = checks->CheckIdle(checks->Context, stage);
        if (status != OS_EOK) {
            return status;
        }

        status = DmConsumerRelease(consumer);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (stage == DeviceStop) {
        return OS_EOK;
    }

    status = __PrepareDependencies(consumer, principal, checks);
    if (status != OS_EOK) {
        return status;
    }
    return OS_EOK;
}

static oserr_t
__PreparedDependencyFind(
    _In_  struct DmDependencyConsumer*   consumer,
    _In_  uuid_t                         principal,
    _In_  uint32_t                       index,
    _In_  enum FdtPlatformDependencyKind kind,
    _Out_ struct __PreparedDependency**  preparedOut)
{
    struct DmPreparation* preparation = consumer->Preparation;
    oserr_t               status;

    status = DmConsumerRequirePreparedBy(consumer, principal, "dependency request");
    if (status != OS_EOK) {
        return status;
    }

    // A prepared device has a plan, and the index of an entry never changes.
    if (index >= consumer->PlanCount || consumer->Plan[index].Kind != kind) {
        ERROR("__PreparedDependencyFind: node %u dependency %u is not of kind %u (%u)",
              consumer->Node, index, (uint32_t)kind, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < preparation->Count; i++) {
        if (preparation->Dependencies[i].PlanIndex == index) {
            *preparedOut = &preparation->Dependencies[i];
            return OS_EOK;
        }
    }

    // Fixed entries need no owner, so they have no token and no operations.
    TRACE("__PreparedDependencyFind: node %u dependency %u is fixed", consumer->Node, index);
    return OS_ENOTSUPPORTED;
}

oserr_t
DmConsumerPreparedClockRate(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       principal,
    _In_  uint32_t                     index,
    _Out_ uint64_t*                    rate)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(consumer, principal, index, FdtPlatformClock, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->ClockRate == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->ClockRate(prepared->Owner->Context, prepared->Token, rate);
}

oserr_t
DmConsumerPreparedSupplySwitch(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       principal,
    _In_ uint32_t                     index,
    _In_ int                          enable)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(consumer, principal, index, FdtPlatformSupply, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->SupplySwitch == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->SupplySwitch(prepared->Owner->Context, prepared->Token, enable);
}

oserr_t
DmConsumerPreparedSupplyVoltage(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       principal,
    _In_  uint32_t                     index,
    _Out_ uint32_t*                    microvolts)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(consumer, principal, index, FdtPlatformSupply, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->SupplyVoltage == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->SupplyVoltage(prepared->Owner->Context, prepared->Token, microvolts);
}

oserr_t
DmConsumerPreparedSupplySetVoltage(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       principal,
    _In_ uint32_t                     index,
    _In_ uint32_t                     minimum,
    _In_ uint32_t                     maximum)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    if (minimum > maximum) {
        return OS_EINVALPARAMS;
    }

    status = __PreparedDependencyFind(consumer, principal, index, FdtPlatformSupply, &prepared);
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
