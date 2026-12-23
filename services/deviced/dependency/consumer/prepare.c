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
 * The bus of the device knows what else uses it, such as DMA leases and
 * interrupt sources. It passes its checks in struct DmConsumerStageChecks.
 *
 * DmConsumerReset resets a prepared device by releasing only its reset
 * entries and acquiring them again. See its documentation in consumer.h for
 * what a failure leaves behind.
 *
 * Owner operations send requests to drivers, so they run without the
 * dependency lock. The user count of an owner is raised under that lock
 * before its Acquire is called (a reservation), so the owner stays
 * registered while the call is out. It comes down again under the lock when
 * the acquire fails, or after a release has succeeded.
 */

#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

/**
 * @brief Whether a prepared dependency holds a token.
 */
enum __PreparedDependencyState {
    // Acquire returned Token, and Release has not consumed it. A zeroed
    // record starts here, and DevicePrepare only adds held dependencies.
    __PreparedDependencyHeld = 0,
    // A device reset released this reset entry and could not acquire it
    // again yet. Token is not valid, and the owner's user count no longer
    // counts it. DeviceStop skips it, and the next reset acquires it.
    __PreparedDependencyReleased
};

/**
 * @brief One dependency that a device holds: its owner, and the token that
 * the owner's Acquire returned. Release receives the token when setup is undone.
 * PlanIndex is the entry's position in the device's dependency plan, which
 * the optional operations use to select a dependency. State says whether
 * Token is valid.
 */
struct __PreparedDependency {
    struct DmDependencyOwner*      Owner;
    void*                          Token;
    uint32_t                       PlanIndex;
    enum __PreparedDependencyState State;
};

/**
 * @brief How far the preparation of a device has come.
 */
enum DmPreparationState {
    // Some dependencies may be acquired. Preparation is still running, failed
    // part way, or a release failed and waits for a retry.
    DmPreparationPartial,
    // Every dependency of the plan is acquired, so the device is prepared.
    DmPreparationComplete,
    // The device was prepared, and a reset (DmConsumerReset) failed part way.
    // Some reset entries are released and wait to be acquired again. Every
    // other dependency is still held. Only another reset or DeviceStop is
    // accepted until the reset completes.
    DmPreparationResetting
};

/**
 * @brief Tracks one process's device preparation, including partial setup.
 * Count covers the acquired dependencies in setup order. State becomes
 * DmPreparationComplete only after every dependency is acquired. If
 * cleanup fails, keep the remaining tokens for retry. A reset that failed
 * part way leaves State at DmPreparationResetting.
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

        // A reset entry that a failed reset released holds no token, and its
        // owner no longer counts it.
        if (prepared->State == __PreparedDependencyReleased) {
            preparation->Count--;
            continue;
        }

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

        // The token is gone, so the owner may be unregistered from now on.
        DmDependencyLock();
        prepared->Owner->Users--;
        DmDependencyUnlock();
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

// Takes back the reservations of plan entries first to end - 1, the ones
// whose Acquire was not called or failed. Fixed entries have no owner.
// Takes the dependency lock itself.
static void
__PrepareTakeBackReservations(
    _In_ struct DmDependencyOwner** owners,
    _In_ uint32_t                   first,
    _In_ uint32_t                   end)
{
    DmDependencyLock();
    for (uint32_t i = first; i < end; i++) {
        if (owners[i] != NULL) {
            owners[i]->Users--;
        }
    }
    DmDependencyUnlock();
}

// Finds the owner of every dependency that is not fixed and reserves one
// user of it, all under the dependency lock. A reserved owner stays
// registered while its Acquire runs without the lock. Leaves NULL for fixed
// entries. On failure nothing stays reserved.
static oserr_t
__PrepareReserveOwners(
    _In_  struct DmDependencyConsumer* consumer,
    _Out_ struct DmDependencyOwner**   owners)
{
    oserr_t  status = OS_EOK;
    uint32_t i;

    // Every dependency that is not fixed must have an owner before hardware
    // changes. If an owner has not registered yet, preparation can be retried
    // after it has. Several entries can have the same owner, so each
    // reservation is checked against the count as it is by then.
    DmDependencyLock();
    for (i = 0; i < consumer->PlanCount; i++) {
        if (consumer->Plan[i].Fixed) {
            continue;
        }

        owners[i] = DmDependencyFindOwner(&consumer->Plan[i]);
        if (owners[i] == NULL) {
            WARNING("__PrepareReserveOwners: node %u dependency %u node %u has no owner (%u)",
                    consumer->Node, i, consumer->Plan[i].NodeOffset, OS_ENOTSUPPORTED);
            status = OS_ENOTSUPPORTED;
            break;
        }

        if (owners[i]->Users == UINT32_MAX) {
            ERROR("__PrepareReserveOwners: node %u dependency %u node %u user count overflow (%u)",
                  consumer->Node, i, owners[i]->Node, OS_EOVERFLOW);
            owners[i] = NULL;
            status = OS_EOVERFLOW;
            break;
        }
        owners[i]->Users++;
    }
    DmDependencyUnlock();

    if (status != OS_EOK) {
        __PrepareTakeBackReservations(owners, 0, i);
        for (uint32_t j = 0; j < consumer->PlanCount; j++) {
            owners[j] = NULL;
        }
    }
    return status;
}

// Acquires plan entry index from owner and adds its token to preparation.
// The owner's user is reserved already. Switches a supply on unless the
// driver manages it. On failure, the tokens acquired so far stay in
// preparation for the caller to release, this entry's included when only
// the switch-on failed. Runs without the dependency lock.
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
    prepared->State = __PreparedDependencyHeld;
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
    // from a failed Acquire to Release. The reservation becomes the token's
    // user.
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
// 2. Find an owner for each dependency and reserve one user of it, under the
//    dependency lock (__PrepareReserveOwners).
// 3. Record the preparation in consumer.
// 4. Acquire each dependency in plan order, without the dependency lock
//    (__PrepareAcquire).
// Every check runs before hardware changes. The plan lists parents first,
// so a parent is acquired before its children. A failure in step 4 takes
// back the reservations of the entries not acquired and releases what was
// acquired.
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
    // The bus also clears the choices when the process of a driver ends.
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

    status = __PrepareReserveOwners(consumer, owners);
    if (status != OS_EOK) {
        return status;
    }

    preparation = calloc(1, sizeof(struct DmPreparation));
    if (preparation == NULL) {
        ERROR("__PrepareDependencies: node %u could not allocate its preparation state (%u)",
              consumer->Node, OS_EOOM);
        __PrepareTakeBackReservations(owners, 0, consumer->PlanCount);
        return OS_EOOM;
    }

    preparation->Principal = principal;
    // Save state before calling the owners. If later setup or cleanup fails,
    // the same process can retry without losing tokens that still need release.
    consumer->Preparation = preparation;

    // The firmware plan lists parents first. Fixed entries need no owner.
    // Each acquired dependency adds a token to release during cleanup.
    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        uint32_t held = preparation->Count;

        if (owners[i] == NULL) {
            continue;
        }

        status = __PrepareAcquire(consumer, preparation, owners[i], i, managed);
        if (status != OS_EOK) {
            // An entry whose Acquire failed holds no token, so its reservation
            // goes back with those of the entries after it. One whose
            // switch-on failed holds a token, which the release gives back.
            __PrepareTakeBackReservations(owners, preparation->Count > held ? i + 1 : i, consumer->PlanCount);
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
    int     worksAsController;
    int     inUse;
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
    // controller kinds first. The dependency lock protects the field.
    DmDependencyLock();
    worksAsController = consumer->Controller != NULL;
    DmDependencyUnlock();
    if (worksAsController) {
        WARNING("DmConsumerSetStage: node %u stage %u while it works as a controller (%u)",
                consumer->Node, stage, OS_EBUSY);
        return OS_EBUSY;
    }

    // Before stopping or preparing again, the users that the bus knows of,
    // such as DMA and interrupts, must finish cleanup. They may still need
    // clocks or power after the driver stops its engine. InUse logs what
    // still uses the device. A controller record is never set by another
    // request, and the device is busy, so nothing checked so far changes
    // meanwhile.
    if (consumer->Preparation != NULL) {
        inUse = checks->InUse(checks->Context);
        if (inUse) {
            WARNING("DmConsumerSetStage: node %u stage %u refused, the device is still in use (%u)",
                    consumer->Node, stage, OS_EBUSY);
            return OS_EBUSY;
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

void
DmConsumerPreparationEnd(
    _InOut_ struct DmDependencyConsumer*        consumer,
    _In_    const struct DmConsumerStageChecks* checks)
{
    int     inUse;
    oserr_t status;

    // The supply choices end with the driver that made them.
    DmConsumerSupplyChoicesClear(consumer);

    if (consumer->Preparation == NULL) {
        return;
    }

    // DMA and interrupt users may still need the clocks and supplies, so a
    // device in use keeps its dependencies. InUse logs what still uses it.
    inUse = checks->InUse(checks->Context);
    if (inUse) {
        ERROR("DmConsumerPreparationEnd: node %u keeps its dependencies, the device is still in use",
              consumer->Node);
        return;
    }

    // The releases may send requests to drivers, so no lock is held for them.
    status = DmConsumerRelease(consumer);
    if (status != OS_EOK) {
        ERROR("DmConsumerPreparationEnd: node %u dependencies could not be released (%u)",
              consumer->Node, status);
    }
}

// Tells whether a prepared dependency is a reset line of the device's own
// node. Resets that a parent bus or a linked node names are left alone,
// because other devices may depend on them.
static int
__IsOwnReset(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ const struct __PreparedDependency* prepared)
{
    const struct FdtPlatformDependency* dependency = &consumer->Plan[prepared->PlanIndex];

    return dependency->Kind == FdtPlatformReset && dependency->Consumer == consumer->Node;
}

// Releases the reset entries of a reset, from the last acquired to the first.
// An entry that an earlier, failed reset already released is skipped. On
// failure the entry keeps its token, and the entries released before it stay
// released.
static oserr_t
__ResetRelease(
    _InOut_ struct DmDependencyConsumer* consumer,
    _InOut_ struct DmPreparation*        preparation)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    for (uint32_t i = preparation->Count; i > 0; i--) {
        prepared = &preparation->Dependencies[i - 1];
        if (!__IsOwnReset(consumer, prepared) ||
            prepared->State != __PreparedDependencyHeld) {
            continue;
        }

        status = prepared->Owner->Operations->Release(
            prepared->Owner->Context,
            prepared->Token
        );
        if (status != OS_EOK) {
            ERROR("__ResetRelease: node %u reset %u node %u could not be released (%u)",
                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);
            return status;
        }
        DmDependencyLock();
        prepared->Owner->Users--;
        DmDependencyUnlock();
        prepared->Token = NULL;
        prepared->State = __PreparedDependencyReleased;
    }
    return OS_EOK;
}

// Acquires the released reset entries of a reset again, from the first
// acquired to the last. On failure the entries before it are held again, and
// it and the entries after it stay released. DmConsumerReset calls this only
// after __ResetRelease succeeded, so every reset entry of the device is
// released by then. The state is still checked, so an entry that holds a
// token is never acquired a second time.
static oserr_t
__ResetAcquire(
    _InOut_ struct DmDependencyConsumer* consumer,
    _InOut_ struct DmPreparation*        preparation)
{
    struct __PreparedDependency* prepared;
    struct DmDependencyOwner*    owner;
    void*                        token;
    oserr_t                      status;

    for (uint32_t i = 0; i < preparation->Count; i++) {
        prepared = &preparation->Dependencies[i];
        if (!__IsOwnReset(consumer, prepared) ||
            prepared->State != __PreparedDependencyReleased) {
            continue;
        }

        // A released entry no longer counts as a user of its owner, so the
        // owner may have been unregistered meanwhile. Find it again and
        // reserve the user under the dependency lock, before the owner is
        // called without it. A failed acquire takes the reservation back.
        DmDependencyLock();
        owner = DmDependencyFindOwner(&consumer->Plan[prepared->PlanIndex]);
        if (owner == NULL) {
            DmDependencyUnlock();
            ERROR("__ResetAcquire: node %u reset %u node %u has no owner any more (%u)",
                  consumer->Node, prepared->PlanIndex, consumer->Plan[prepared->PlanIndex].NodeOffset,
                  OS_ENOTSUPPORTED);
            return OS_ENOTSUPPORTED;
        }
        if (owner->Users == UINT32_MAX) {
            DmDependencyUnlock();
            ERROR("__ResetAcquire: node %u reset %u node %u user count overflow (%u)",
                  consumer->Node, prepared->PlanIndex, owner->Node, OS_EOVERFLOW);
            return OS_EOVERFLOW;
        }
        owner->Users++;
        prepared->Owner = owner;
        DmDependencyUnlock();

        status = prepared->Owner->Operations->Acquire(
            prepared->Owner->Context,
            &consumer->Plan[prepared->PlanIndex],
            &token
        );
        if (status != OS_EOK) {
            ERROR("__ResetAcquire: node %u reset %u node %u could not be acquired again (%u)",
                  consumer->Node, prepared->PlanIndex, prepared->Owner->Node, status);
            DmDependencyLock();
            prepared->Owner->Users--;
            DmDependencyUnlock();
            return status;
        }
        prepared->Token = token;
        prepared->State = __PreparedDependencyHeld;
    }
    return OS_EOK;
}

// Steps:
// 1. Check that the caller prepared the device, and that its own node has a
//    reset entry.
// 2. Mark the preparation as resetting, so other requests wait for the end.
// 3. Release the reset entries, last acquired first (__ResetRelease).
// 4. Acquire them again, first acquired first (__ResetAcquire).
// 5. Mark the preparation complete again.
// Nothing else of the preparation is touched, and the bus is not asked
// whether DMA or interrupts are in use: the device keeps them over a reset.
oserr_t
DmConsumerReset(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal)
{
    struct DmPreparation* preparation = consumer->Preparation;
    uint32_t              resets = 0;
    oserr_t               status;

    if (preparation == NULL ||
        (preparation->State != DmPreparationComplete && preparation->State != DmPreparationResetting)) {
        WARNING("DmConsumerReset: node %u reset refused before preparation (%u)",
                consumer->Node, OS_EBUSY);
        return OS_EBUSY;
    }

    if (preparation->Principal != principal) {
        ERROR("DmConsumerReset: node %u reset refused, another process prepared the device (%u)",
              consumer->Node, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    for (uint32_t i = 0; i < preparation->Count; i++) {
        if (__IsOwnReset(consumer, &preparation->Dependencies[i])) {
            resets++;
        }
    }

    if (resets == 0) {
        WARNING("DmConsumerReset: node %u names no reset that deviced can switch (%u)",
                consumer->Node, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    preparation->State = DmPreparationResetting;
    status = __ResetRelease(consumer, preparation);
    if (status != OS_EOK) {
        return status;
    }

    status = __ResetAcquire(consumer, preparation);
    if (status != OS_EOK) {
        return status;
    }

    preparation->State = DmPreparationComplete;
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
DmConsumerPreparedGpioLine(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       principal,
    _In_ uint32_t                     node,
    _In_ const char*                  property,
    _In_ uint32_t                     controller,
    _In_ uint32_t                     line)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = DmConsumerRequirePreparedBy(consumer, principal, "GPIO line request");
    if (status != OS_EOK) {
        return status;
    }

    // A prepared device has a plan, and its entries never change. The entry
    // is found by the node and property that name the line, and by the line.
    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        const struct FdtPlatformDependency* entry = &consumer->Plan[i];

        if (entry->Kind != FdtPlatformGpio || entry->Consumer != node || entry->NodeOffset != controller ||
            entry->Arguments[0] != line || strcmp(entry->Property, property) != 0) {
            continue;
        }
        return __PreparedDependencyFind(consumer, principal, i, FdtPlatformGpio, &prepared);
    }

    ERROR("DmConsumerPreparedGpioLine: node %u line %u of controller %u (%s of node %u) is no dependency of the "
          "device (%u)", consumer->Node, line, controller, property, node, OS_EPERMISSIONS);
    return OS_EPERMISSIONS;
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
DmConsumerPreparedClockSetMinRate(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       principal,
    _In_  uint32_t                     index,
    _In_  uint64_t                     minimum,
    _Out_ uint64_t*                    rate)
{
    struct __PreparedDependency* prepared;
    oserr_t                      status;

    status = __PreparedDependencyFind(consumer, principal, index, FdtPlatformClock, &prepared);
    if (status != OS_EOK) {
        return status;
    }

    if (prepared->Owner->Operations->ClockSetMinRate == NULL) {
        return OS_ENOTSUPPORTED;
    }
    return prepared->Owner->Operations->ClockSetMinRate(prepared->Owner->Context, prepared->Token, minimum, rate);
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
