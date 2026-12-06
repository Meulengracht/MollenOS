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
 * The consumer record: what deviced keeps for one device about the
 * dependencies it needs. A consumer is a device whose firmware node names
 * clocks, supplies or other dependencies. Its bus puts this record inside
 * its own record of the device, and passes it to the functions below.
 *
 * The record holds four things:
 * - The dependency plan, decoded once from the firmware tree (plan.c).
 * - The preparation: the tokens that DevicePrepare acquired (prepare.c).
 * - The supplies that the device's driver runs itself (supply.c).
 * - The controller record, while the device works as a GPIO or clock
 *   controller for other devices (controller/controller.c).
 *
 * The lock of the device's bus protects the record. The functions that also
 * reach an owner need the dependency lock as well, see the locking rule in
 * dependency/owners.h. Each function below says which locks it needs.
 */

#ifndef __DEVICED_DEPENDENCY_CONSUMER_H__
#define __DEVICED_DEPENDENCY_CONSUMER_H__

#include <ddk/devices/resources.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/tree/tree.h>

struct DmPreparation;
struct DmController;

// SupplyManaged keeps one bit per dependency plan entry.
_Static_assert(FDT_PLATFORM_MAX_DEPENDENCIES <= 32, "SupplyManaged needs one bit per plan entry");

/**
 * @brief Which nodes the dependency plan of a device is decoded from.
 */
enum DmConsumerPlanScope {
    // The device's own node and its parent buses. A zeroed record has this
    // scope. The platform bus uses it, because a device there also needs
    // what its parent bus nodes name.
    DmConsumerPlanWithParents = 0,
    // The device's own node only. For a device whose parent is started by
    // other code, such as a child of the RP1 chip.
    DmConsumerPlanOwnNode
};

/**
 * @brief The dependencies of one device. The fields are grouped by the file
 * that writes them. A zeroed record is a device without a plan, and the bus
 * sets Tree, Node, Name and PlanScope before it calls DmConsumerPlanCollect.
 */
struct DmDependencyConsumer {
    // Set by the bus when it collects the device. They do not change
    // afterwards. Tree is the firmware tree that holds the device, and the
    // bus keeps a reference on it. Node is the device's node offset in that
    // tree. Name is the device's name for log lines, and the bus keeps the
    // string until the device is freed. PlanScope says which nodes the plan
    // is decoded from.
    struct FdtTree*               Tree;
    uint32_t                      Node;
    const char*                   Name;
    enum DmConsumerPlanScope      PlanScope;

    // plan.c, once when the bus collects the device. Plan holds the
    // PlanCount entries of the device's dependency plan. PlanStatus is the
    // result of the decode, and Plan is valid only when it is OS_EOK. These do
    // not change after collection, so they can be read without a lock.
    struct FdtPlatformDependency* Plan;
    uint32_t                      PlanCount;
    oserr_t                       PlanStatus;

    // prepare.c: the dependency tokens. NULL when nothing is acquired.
    struct DmPreparation*         Preparation;

    // controller/controller.c: set while the device works as a GPIO or clock
    // controller for other devices.
    struct DmController*          Controller;

    // supply.c: SupplyManaged has a bit set for each supply plan entry that
    // the driver runs itself (DeviceSupplyManage), and SupplyPrincipal is that
    // driver. A prepare by another process clears the bits. Removal of the
    // device clears them too.
    uint32_t                      SupplyManaged;
    uuid_t                        SupplyPrincipal;
};

/**
 * @brief Decode the dependency plan of a device and keep it on the device.
 * Needs no lock. The bus is still collecting its devices.
 * Sets Plan, PlanCount and PlanStatus. A plan that does not decode is not a
 * failure of this call: PlanStatus keeps the decoding error, and nothing is
 * logged. DmConsumerPlanRequire reports the reason once a driver needs the
 * plan.
 *
 * @param consumer Device without a stored plan. Its Tree, Node, Name and
 *                 PlanScope are set.
 * @return OS_EOK, or OS_EOOM when the plan could not be stored. PlanStatus is
 *         OS_EOOM as well then.
 */
__EXTERN oserr_t
DmConsumerPlanCollect(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief Free the stored plan of a device. The device has an empty plan
 * afterwards. Needs no lock. No request may reach the device any more.
 * Nothing happens for a device without a stored plan.
 *
 * @param consumer Device whose plan is freed. No prepared dependency may
 *                 refer to the plan any more.
 */
__EXTERN void
DmConsumerPlanFree(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief Check that a device has a plan, for a request of the device's driver.
 * Needs no lock. The plan does not change after collection.
 * When the plan did not decode, the firmware decoder runs once more, only to
 * log why. The first decode was quiet, so nothing has said it yet.
 *
 * @param consumer Device whose plan the caller is about to read.
 * @return OS_EOK when Plan and PlanCount are valid, or the decoding error.
 */
__EXTERN oserr_t
DmConsumerPlanRequire(
    _In_ const struct DmDependencyConsumer* consumer);

/**
 * @brief Decide whether one plan entry of a device's own node is the one a
 * request names. Called for the own entries in plan order.
 *
 * @param dependency Plan entry whose Consumer is the device's own node.
 * @param context The context given to DmConsumerPlanFindOwn.
 * @return Nonzero for the entry that is searched for.
 */
typedef int (*DmConsumerPlanMatchFn)(
    _In_ const struct FdtPlatformDependency* dependency,
    _In_ void*                               context);

/**
 * @brief Find an entry of the device's own node in its dependency plan, for
 * a request of the device's driver. Needs no lock. Entries that come from
 * parent buses or linked nodes are skipped, because they are not the driver's
 * to control. Logs an ERROR when the plan did not decode.
 *
 * @param consumer Device whose plan is searched.
 * @param match Called for each own entry, in plan order, until it matches.
 * @param context Passed to match.
 * @param index Receives the plan index of the matching entry.
 * @return OS_EOK, OS_ENOENT when no own entry matches, or the decoding error
 *         of the plan.
 */
__EXTERN oserr_t
DmConsumerPlanFindOwn(
    _In_  const struct DmDependencyConsumer* consumer,
    _In_  DmConsumerPlanMatchFn              match,
    _In_  void*                              context,
    _Out_ uint32_t*                          index);

/**
 * @brief How DmConsumerWaitingCheck logs the first missing dependency.
 * TRACE lines are compiled out unless waiting.c defines __TRACE.
 */
enum DmWaitingLog {
    DmWaitingLogNone,
    DmWaitingLogTrace,
    DmWaitingLogNotice
};

/**
 * @brief Decide whether a device must wait before it is given to a driver.
 * A device waits when its dependency plan decodes and has an entry that is
 * neither fixed nor handled by a registered owner. A device whose plan does
 * not decode does not wait. Its DevicePrepare reports the decoding error.
 *
 * The check reads the plan stored on the device (plan.c), so a plan that did
 * not decode logs nothing here.
 *
 * @param consumer Published or about to be published device.
 * @param log DmWaitingLogNone, or the level of one line that names the first
 *            missing dependency.
 * @return Nonzero when the device must wait.
 */
__EXTERN int
DmConsumerWaitingCheck(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ enum DmWaitingLog            log);

/**
 * @brief What a bus adds to the stage requests of its devices. The bus knows
 * what else uses a device, such as DMA grants and interrupt sources, and the
 * dependency layer does not. Context is passed to both checks.
 */
struct DmConsumerStageChecks {
    /**
     * @brief Refuse a stop, or a prepare that first releases an earlier
     * preparation, while the bus still has users of the device. Those users
     * may need the device's clocks and supplies until they are done. The
     * check logs what is still in use. Required.
     *
     * @param context Context of the checks.
     * @param stage DevicePrepare or DeviceStop, for the log line.
     * @return OS_EOK when nothing uses the device, or OS_EBUSY.
     */
    oserr_t (*CheckIdle)(
        _In_ void*            context,
        _In_ enum DeviceStage stage);

    /**
     * @brief Refuse a prepare for a device that the bus cannot bring up.
     * Called after the plan is known to decode and before any owner is asked.
     * Optional, NULL when the bus has no such rule.
     *
     * @param context Context of the checks.
     * @return OS_EOK, or the error that DevicePrepare fails with.
     */
    oserr_t (*CheckPrepare)(
        _In_ void* context);

    void* Context;
};

/**
 * @brief Prepare, start or stop a device for its verified driver process.
 * DevicePrepare acquires every dependency of the plan from its owner, in plan
 * order. DeviceStop releases them in reverse order. DeviceStart only checks
 * that the device is prepared. Repeating a completed stage succeeds without
 * asking the owners again.
 *
 * @param consumer Device whose stage changes.
 * @param principal Verified nonzero process identity.
 * @param stage DevicePrepare, DeviceStart or DeviceStop.
 * @param checks The checks of the device's bus.
 * @return OS_EOK, OS_EPERMISSIONS for another process than the one that
 *         prepared the device, OS_EBUSY while the device works as a
 *         controller or the bus still has users of it, or the error of an
 *         owner or of validation. A dependency whose release fails keeps its
 *         token for retry.
 */
__EXTERN oserr_t
DmConsumerSetStage(
    _InOut_ struct DmDependencyConsumer*        consumer,
    _In_    uuid_t                              principal,
    _In_    enum DeviceStage                    stage,
    _In_    const struct DmConsumerStageChecks* checks);

/**
 * @brief Release every dependency a device holds, in reverse plan order. The
 * device stops being prepared before the first release. Used when a device
 * leaves the registry without DeviceStop.
 *
 * @param consumer Device with a preparation (Preparation is not NULL).
 * @return OS_EOK when nothing is held any more. An owner's error when a
 *         release failed. That token and the ones acquired before it are kept
 *         for a retry.
 */
__EXTERN oserr_t
DmConsumerRelease(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief Reset a prepared device for the process that prepared it. Only the
 * reset entries of the device's own node change. Resets that a parent bus or
 * a linked node names stay held. Each is released through its owner, in
 * the reverse of the order DevicePrepare acquired them, and then acquired
 * again in that order. Power domains, supplies, clocks, pin states and PHYs
 * stay held. The bus is not asked whether DMA or interrupts are in use, so a
 * device keeps them over a reset.
 *
 * Failures:
 * - A failed release leaves that entry holding its token. The entries
 *   released before it stay released.
 * - A failed acquire leaves that entry and the ones after it released. The
 *   entries before it are held again.
 * In both cases the device stays in the resetting state, which only accepts
 * another reset or DeviceStop. Another reset releases every reset entry that
 * still holds a token and then acquires every released one. DeviceStop skips
 * released entries, so no token is released twice.
 * Needs the dependency lock as well as the lock of the consumer's bus.
 *
 * @param consumer Device to reset.
 * @param principal Verified nonzero process identity.
 * @return OS_EOK, OS_EBUSY when the device is not prepared, OS_EPERMISSIONS
 *         for another process than the one that prepared it,
 *         OS_ENOTSUPPORTED when the device's own node has no reset entry with
 *         an owner, or the error of an owner.
 */
__EXTERN oserr_t
DmConsumerReset(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal);

/**
 * @brief Check whether all device dependencies are ready.
 * Needs only the lock of the consumer's bus.
 *
 * @param consumer Device to check.
 * @return Nonzero when preparation completed successfully.
 */
__EXTERN int
DmConsumerIsPrepared(
    _In_ const struct DmDependencyConsumer* consumer);

/**
 * @brief Check whether a device completed preparation for one process.
 * Needs only the lock of the consumer's bus.
 *
 * @param consumer Device to check.
 * @param principal Process that must have prepared the device.
 * @return Nonzero when preparation completed for principal.
 */
__EXTERN int
DmConsumerIsPreparedBy(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uuid_t                             principal);

/**
 * @brief Check that a device is prepared by one process, for a request that
 * needs it. Logs one line that names the request when it is not.
 * Needs only the lock of the consumer's bus.
 *
 * @param consumer Device to check.
 * @param principal Process that must have prepared the device.
 * @param request Short name of the request, for the log line.
 * @return OS_EOK, OS_EBUSY before preparation, or OS_EPERMISSIONS when another
 *         process prepared the device.
 */
__EXTERN oserr_t
DmConsumerRequirePreparedBy(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uuid_t                             principal,
    _In_ const char*                        request);

/**
 * @brief Read the rate of one prepared clock dependency of a device.
 * The four functions below share these rules:
 * index is the entry's position in the device's dependency plan, as returned
 * by FdtPlatformDependencies. The device must be prepared by principal.
 *
 * @return OS_EOK, OS_EBUSY before preparation, OS_EPERMISSIONS for another
 *         principal, OS_EINVALPARAMS for an index of another kind,
 *         OS_ENOTSUPPORTED for a fixed entry or an owner that leaves the
 *         operation NULL, or the owner's error.
 */
__EXTERN oserr_t
DmConsumerPreparedClockRate(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       principal,
    _In_  uint32_t                     index,
    _Out_ uint64_t*                    rate);

/**
 * @brief Switch one prepared supply dependency of a device on or off.
 * Same rules as DmConsumerPreparedClockRate.
 */
__EXTERN oserr_t
DmConsumerPreparedSupplySwitch(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       principal,
    _In_ uint32_t                     index,
    _In_ int                          enable);

/**
 * @brief Read the voltage of one prepared supply dependency of a device.
 * Same rules as DmConsumerPreparedClockRate.
 */
__EXTERN oserr_t
DmConsumerPreparedSupplyVoltage(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       principal,
    _In_  uint32_t                     index,
    _Out_ uint32_t*                    microvolts);

/**
 * @brief Set the voltage range of one prepared supply dependency of a device.
 * Same rules as DmConsumerPreparedClockRate. OS_EINVALPARAMS for an empty range.
 */
__EXTERN oserr_t
DmConsumerPreparedSupplySetVoltage(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       principal,
    _In_ uint32_t                     index,
    _In_ uint32_t                     minimum,
    _In_ uint32_t                     maximum);

/**
 * @brief Handle OSIOCTLREQUEST_CLOCK_RATE.
 *
 * @param consumer Device whose clock is named.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param buffer DeviceClockRequest. The rate is written back into it.
 * @param length Exact wire size.
 * @return See DeviceClockGetRate in ddk/devices/clock.h.
 */
__EXTERN oserr_t
DmConsumerClockRate(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal,
    _InOut_ void*                        buffer,
    _In_    size_t                       length);

/**
 * @brief Handle OSIOCTLREQUEST_SUPPLY_CONTROL.
 *
 * @param consumer Device whose supply is named.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param buffer DeviceSupplyRequest. The answer is written back into it.
 * @param length Exact wire size.
 * @return See the functions in ddk/devices/supply.h.
 */
__EXTERN oserr_t
DmConsumerSupplyControl(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal,
    _InOut_ void*                        buffer,
    _In_    size_t                       length);

/**
 * @brief Keep the supply choices (DeviceSupplyManage) of a device only for
 * the process that made them. Choices of an earlier driver of the device do
 * not carry over, so they are forgotten when principal is another process.
 * Needs only the lock of the consumer's bus.
 *
 * @param consumer Device whose choices are checked.
 * @param principal Process that now drives the device.
 */
__EXTERN void
DmConsumerSupplyChoicesFor(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal);

/**
 * @brief Forget the supply choices of a device and the process that made
 * them, because the device goes away.
 * Needs only the lock of the consumer's bus.
 *
 * @param consumer Device whose choices end.
 */
__EXTERN void
DmConsumerSupplyChoicesClear(
    _InOut_ struct DmDependencyConsumer* consumer);

#endif //!__DEVICED_DEPENDENCY_CONSUMER_H__
