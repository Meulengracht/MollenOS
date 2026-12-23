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
 * The record holds five things:
 * - The dependency plan, decoded once from the firmware tree (plan.c).
 * - The preparation: the tokens that DevicePrepare acquired (prepare.c).
 * - The supplies that the device's driver runs itself (supply.c).
 * - The controller record, while the device works as a GPIO or clock
 *   controller for other devices (controller/controller.c).
 * - Whether the device is held back from its driver, because a dependency
 *   has no owner yet (waiting.c).
 *
 * The requests of a device's driver that reach these reach them through
 * DmConsumerRequest (requests.c), on every bus.
 *
 * Locking rule of the record, for the platform bus and the RP1 bus:
 *
 * A request of the device's driver first marks the device busy
 * (DmConsumerRequestBegin), with the bus lock held, and then runs without
 * the bus lock. At the end it marks the device idle again
 * (DmConsumerRequestEnd). A second request for a busy device waits until the
 * device is idle, so two requests of one device never run at the same time,
 * and a slow request of one device does not hold up the other devices of
 * its bus.
 *
 * The fields of a device that a request changes are changed only by the
 * request that marked the device busy. These are the preparation and the
 * supply choices of this record, and the bus's own fields
 * of the device: its I/O handles and its interrupt leases or sources. Code
 * outside a request that reads them holds the bus lock, and either finds the
 * device idle, waits until it is idle (only another request does that), or
 * gives up with OS_EBUSY. Controller is the one exception: the dependency
 * lock protects it, because DmControllerCollect may clear it from the request
 * of any device (controller/controller.c).
 *
 * Bus-wide state stays under the bus lock: the device list, the state of the
 * bus, and the Binding of every device, which a request never changes. The
 * bus lock is taken for short sections only, with no request to a driver and
 * no sleep inside. A bus lock is never taken while the dependency lock is
 * held.
 *
 * The functions that reach an owner run with the device busy and without
 * the bus lock and the dependency lock. They take the dependency lock only
 * for short sections: to find an owner and reserve one of its users, and to
 * count its users down after a release (see the locking rule in
 * dependency/owners.h). The owner operations, with their requests to
 * drivers and their waits, run without it. While one of them is out, only
 * the other requests of this device and the operations on the same
 * controller or on the same regulator wait for it.
 *
 * The ACPI device bus does not use the busy state. It runs each request of a
 * device under a lock of that device (bus/acpi/device.c), and that lock
 * protects Binding there.
 *
 * Each function below says which locks it needs. "The device is busy" means
 * that the caller is the request that marked it busy.
 */

#ifndef __DEVICED_DEPENDENCY_CONSUMER_H__
#define __DEVICED_DEPENDENCY_CONSUMER_H__

#include <ddk/devices/resources.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/tree/tree.h>
#include <os/types/device.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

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
 * @brief Whether a request of the device's driver runs. See the locking rule
 * at the top of this file.
 */
enum DmConsumerRequestState {
    // No request runs. A zeroed record starts here.
    DmConsumerIdle = 0,
    // A request runs. It marked the device busy and changes the fields of
    // the device without the bus lock.
    DmConsumerBusy
};

/**
 * @brief Whether a published device may be given to its driver.
 */
enum DmConsumerBinding {
    // Nothing holds the device back. A zeroed record starts here. A device
    // that never gets a driver, such as a bus node, stays here too.
    DmConsumerBindingAllowed = 0,
    // The device is published, but held back from its driver, because a
    // dependency has no owner yet. A device of the ACPI device bus is held
    // back for the controller that one of its connections names.
    DmConsumerBindingWaiting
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
    // tree. Name is the device's name for log lines, and BusName is the bus
    // label used in waiting logs (defaults to "Platform" when NULL); the bus
    // keeps both strings until the device is freed. PlanScope says which nodes
    // the plan is decoded from.
    struct FdtTree*               Tree;
    uint32_t                      Node;
    const char*                   Name;
    const char*                   BusName;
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

    // requests.c: whether a request of the device's driver runs. Changed
    // only with the bus lock held, by DmConsumerRequestBegin and
    // DmConsumerRequestEnd.
    enum DmConsumerRequestState   RequestState;

    // waiting.c for the platform bus and the RP1 bus: whether the device is
    // held back from its driver. Read and changed only with the bus lock held.
    // The ACPI device bus sets it in bus/acpi/connections.c, under the lock
    // of the device. That bus takes no lock for it while it publishes, because
    // no driver is bound yet.
    enum DmConsumerBinding        Binding;
};

/**
 * @brief Tell whether the bus still takes a request for one of its devices.
 * DmConsumerRequestBegin calls it with the bus lock held, before it marks the
 * device busy and again after every wait, because the bus may have started
 * its removal meanwhile.
 *
 * @param context The context given to DmConsumerRequestBegin.
 * @return OS_EOK, or the error that the request fails with. The function
 *         logs why it refuses.
 */
typedef oserr_t (*DmConsumerBusCheckFn)(
    _In_ void* context);

/**
 * @brief Start a request of the device's driver by marking the device busy.
 * Takes the bus lock itself, and gives it back before it returns.
 *
 * While another request of the device runs, this waits on busIdle, with no
 * time limit, until that request has marked the device idle. Only the
 * device's own driver sends its requests, so only that driver can make a
 * request wait. A request that turns DMA on arrives with the DMA lock held
 * (DmHandleIoctl in core/devices.c), and keeps holding it during this wait.
 *
 * @param consumer The device. Its bus must stay alive for the whole request,
 *                 which core's request count on the device makes sure of.
 * @param busLock The lock of the device's bus.
 * @param busIdle The condition of the bus that DmConsumerRequestEnd signals.
 * @param checkBus Asked before the device is marked busy and after every wait.
 *                 NULL for a cleanup, which is never refused, also while the
 *                 bus is being removed.
 * @param context Passed to checkBus.
 * @return OS_EOK when the device is busy, or the error of checkBus. The
 *         caller must call DmConsumerRequestEnd after OS_EOK, on every path.
 */
__EXTERN oserr_t
DmConsumerRequestBegin(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    struct usched_mtx*           busLock,
    _In_    struct usched_cnd*           busIdle,
    _In_    DmConsumerBusCheckFn         checkBus,
    _In_    void*                        context);

/**
 * @brief End a request that DmConsumerRequestBegin started: mark the device
 * idle and wake every request that waits on the bus. Takes the bus lock
 * itself, and gives it back before it returns.
 *
 * @param consumer The device, marked busy by the caller.
 * @param busLock The lock of the device's bus.
 * @param busIdle The condition of the bus that waiting requests wait on.
 */
__EXTERN void
DmConsumerRequestEnd(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    struct usched_mtx*           busLock,
    _In_    struct usched_cnd*           busIdle);

/**
 * @brief Tell whether a request of the device runs. Hold the bus lock.
 *
 * @param consumer Device to check.
 * @return Nonzero while the device is busy.
 */
__EXTERN int
DmConsumerIsBusy(
    _In_ const struct DmDependencyConsumer* consumer);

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
 * @brief Decide whether a device waits for a dependency owner, and save the
 * answer in its Binding. The bus calls it before it publishes the device, so
 * an owner that registers from then on finds the device waiting and releases
 * it. Takes the bus lock and then the dependency lock itself. For the
 * platform bus and the RP1 bus.
 *
 * @param consumer Device that is about to be published.
 * @param busLock The lock of the device's bus.
 * @param log Passed to DmConsumerWaitingCheck.
 * @return Nonzero when the device waits. The bus then publishes it without
 *         driver binding.
 */
__EXTERN int
DmConsumerWaitingMark(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    struct usched_mtx*           busLock,
    _In_    enum DmWaitingLog            log);

/**
 * @brief Tell whether a device is held back from its driver. The bus calls it
 * after it published a device that DmConsumerWaitingMark held back, because
 * the last owner may have registered in between. Takes the bus lock itself.
 *
 * @param consumer Device of the bus.
 * @param busLock The lock of the device's bus.
 * @return Nonzero while the device waits.
 */
__EXTERN int
DmConsumerIsWaiting(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ struct usched_mtx*                 busLock);

/**
 * @brief Hand a waiting device to its driver when nothing is missing any
 * more. Does nothing for a device that does not wait, and for one that still
 * misses an owner. Needs the bus lock and the dependency lock.
 *
 * It queues a job that enables driver binding, and then sets Binding to
 * DmConsumerBindingAllowed. Binding cannot run here, because it takes the DMA
 * and registry locks and may start the driver. A device whose job could not
 * be queued keeps waiting, and the next call tries again. That error is
 * logged.
 *
 * @param consumer Device of the bus. Its Name and BusName are logged.
 * @param deviceId Registry ID of the device, or UUID_INVALID while the bus
 *                 is still publishing it. Then no job is queued, and the bus
 *                 allows the binding itself once DmConsumerIsWaiting says so.
 */
__EXTERN void
DmConsumerWaitingRelease(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId);

/**
 * @brief Decide whether a device of the ACPI device bus must wait for the
 * controller that one of its connections names (stage N3 of
 * docs/acpi-input-design.md, I6). Such a device has no dependency plan. Its
 * _CRS names the controller by path instead, and the controller's driver
 * enables it with DeviceControllerEnable. An ended controller counts as
 * missing.
 *
 * @param path Namespace path of the controller with padded segments. An
 *             empty path names no device, so it always waits.
 * @param kind DEVICE_CONTROLLER_GPIO or DEVICE_CONTROLLER_I2C.
 * @return Nonzero while no working controller of that kind has the path.
 */
__EXTERN int
DmWaitingForController(
    _In_ const char* path,
    _In_ uint32_t    kind);

/**
 * @brief What a bus adds to the stage requests of its devices. The bus knows
 * what else uses a device, such as DMA leases and interrupt sources, and the
 * dependency layer does not. Context is passed to both checks.
 */
struct DmConsumerStageChecks {
    /**
     * @brief Tell whether DMA or an interrupt still uses what the preparation
     * of the device holds. Those users may need the device's clocks and
     * supplies until they are done, so the dependencies stay while the answer
     * is yes. A bus answers no for a device whose preparation holds nothing
     * that they could need. The callback logs what still uses the device, and
     * the caller logs what it does about it. Required.
     * Called with the device busy, and without the bus lock, the dependency
     * lock and an operation lock. The callback may take the bus lock and the
     * device registry lock itself, one at a time. While the device is busy no
     * new user can come (the bus's PrepareDma answers OS_EBUSY then), so a
     * zero answer stays true until the dependencies are released.
     *
     * @param context Context of the checks.
     * @return Nonzero while the device is in use.
     */
    int (*InUse)(
        _In_ void* context);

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
 * Call with the device busy, and without the bus lock and the dependency
 * lock. Takes the dependency lock for short sections only, so the owners
 * and checks->InUse run without it.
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
 * leaves the registry without DeviceStop. Call with the device busy, and
 * without the bus lock and the dependency lock: the owners may send requests
 * to drivers. After each release the owner's Users is counted down under the
 * dependency lock.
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
 * @brief End what the driver of a device prepared, because the device leaves
 * the registry or the process of its driver has ended: its supply choices and
 * its dependencies, whatever process prepared them. A device that is still in
 * use (checks->InUse) keeps its dependencies, and so does one whose release
 * fails, from the failed token on. Both are logged as errors, and a later call
 * tries again. Nothing happens for a device without a preparation, apart from
 * its supply choices.
 *
 * Call with the device busy, and without the bus lock, the dependency lock and
 * an operation lock: the owners may send requests to drivers. checks->InUse
 * takes the locks it needs itself, and the dependency lock is taken for short
 * sections only.
 *
 * @param consumer Device whose preparation ends.
 * @param checks The checks of the device's bus.
 */
__EXTERN void
DmConsumerPreparationEnd(
    _InOut_ struct DmDependencyConsumer*        consumer,
    _In_    const struct DmConsumerStageChecks* checks);

/**
 * @brief Reset a prepared device for the process that prepared it. Only the
 * reset entries of the device's own node change. Resets that a parent bus or
 * a linked node names stay held. Each is released through its owner, in
 * the reverse of the order DevicePrepare acquired them, and then acquired
 * again in that order. Power domains, supplies, clocks, pin states and GPIO
 * lines stay held. The bus is not asked whether DMA or interrupts are in use, so a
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
 * An entry is acquired again from the owner that DmDependencyFindOwner finds
 * then, as the owner may have gone while the entry was released. Without an
 * owner the acquire fails with OS_ENOTSUPPORTED.
 * Call with the device busy, and without the bus lock and the dependency
 * lock, as for DmConsumerSetStage.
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
 * Needs the device to be busy, or the bus lock with the device idle.
 *
 * @param consumer Device to check.
 * @return Nonzero when preparation completed successfully.
 */
__EXTERN int
DmConsumerIsPrepared(
    _In_ const struct DmDependencyConsumer* consumer);

/**
 * @brief Check whether a device completed preparation for one process.
 * Needs the device to be busy, or the bus lock with the device idle.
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
 * Needs the device to be busy, or the bus lock with the device idle.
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
 * The five functions below share these rules:
 * index is the entry's position in the device's dependency plan, as returned
 * by FdtPlatformDependencies. The device must be prepared by principal.
 * Call with the device busy, and without the bus lock and the dependency
 * lock. The owner takes its own operation lock.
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
 * @brief Make one prepared clock dependency of a device run at minimum Hz or
 * faster, through the owner's ClockSetMinRate.
 * Same rules as DmConsumerPreparedClockRate.
 */
__EXTERN oserr_t
DmConsumerPreparedClockSetMinRate(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       principal,
    _In_  uint32_t                     index,
    _In_  uint64_t                     minimum,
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
 * @brief Handle OSIOCTLREQUEST_CLOCK_MIN_RATE.
 *
 * @param consumer Device whose clock is named.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param buffer DeviceClockRequest with the asked rate. The rate the clock
 *               has afterwards is written back into it.
 * @param length Exact wire size.
 * @return See DeviceClockSetMinRate in ddk/devices/clock.h.
 */
__EXTERN oserr_t
DmConsumerClockMinRate(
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
 * Needs the device to be busy, or the bus lock with the device idle.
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
 * them, because the device goes away or its driver has ended.
 * Needs the device to be busy, or the bus lock with the device idle.
 *
 * @param consumer Device whose choices end.
 */
__EXTERN void
DmConsumerSupplyChoicesClear(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief What a bus adds to the shared requests of its devices
 * (DmConsumerRequest).
 */
struct DmConsumerRequestRules {
    // The stage checks of the bus. Their Context is the bus's record of the
    // device.
    struct DmConsumerStageChecks Stage;

    // The DEVICE_CONTROLLER_* kinds a device of the bus may work as. A
    // controller request that names another kind answers OS_ENOTSUPPORTED.
    // A bit that names no kind at all answers OS_EINVALPARAMS.
    uint32_t                     ControllerKinds;

    /**
     * @brief Tell whether the bus is shutting down. Its devices can then
     * still stop, disable their controllers, read a clock rate, run a
     * supply request, and read their connections and their firmware node.
     * Every other request answers OS_EBUSY. Optional, NULL for a bus that refuses the requests
     * of its devices itself while it goes away.
     * Called without the bus lock and the dependency lock, from the request
     * that marked the device busy. The state of a bus does not change while
     * one of its devices is busy, so it can be read then.
     *
     * @param bus The Bus entry below.
     * @return Nonzero while the bus shuts down.
     */
    int (*IsShuttingDown)(
        _In_ void* bus);

    /**
     * @brief Check the waiting devices of the bus, and give the ones that
     * wait for nothing any more to their drivers from a job. Called after a
     * device of the bus has become a controller, from that device's request,
     * without the bus lock and the dependency lock. Takes both itself, in
     * that order, and skips a bus that is going away. Required.
     *
     * @param bus The Bus entry below.
     */
    void (*ReleaseWaiting)(
        _In_ void* bus);

    /**
     * @brief Release the interrupt leases or sources of a device whose driver
     * process has ended (DmConsumerDriverLost). One that could not be released
     * is logged and stays, and the next one is released anyway. Required.
     * Called with the device busy, and without the bus lock, the dependency
     * lock and an operation lock. Takes the bus lock itself when the bus keeps
     * the interrupts of its devices under it.
     *
     * @param context The Context of the stage checks above.
     */
    void (*ReleaseInterrupts)(
        _In_ void* context);

    // The lock of the device's bus, and the condition its requests wait on
    // while another request of their device runs (DmConsumerRequestBegin).
    struct usched_mtx*           Lock;
    struct usched_cnd*           Idle;

    // The bus of the device, as it was given to DmWaitingRegisterBus. The
    // other buses are told about a new controller, this one is not.
    void*                        Bus;
};

/**
 * @brief Handle a request of a device's driver that is answered from the
 * consumer record: the requests that reach the device's dependencies, and the
 * description of its firmware node. Every bus whose devices have a dependency
 * plan passes these requests here, so a device answers them the same way on
 * each bus:
 *
 * - OSIOCTLREQUEST_DEVICE_SET_STAGE: DmConsumerSetStage.
 * - OSIOCTLREQUEST_DEVICE_RESET: DmConsumerReset.
 * - OSIOCTLREQUEST_CLOCK_RATE and OSIOCTLREQUEST_CLOCK_MIN_RATE.
 * - OSIOCTLREQUEST_SUPPLY_CONTROL.
 * - OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE:
 *   DmControllerControl. After an enable, the waiting devices of every bus
 *   are checked again.
 * - OSIOCTLREQUEST_GPIO_LINE: DmConsumerGpioLine.
 * - OSIOCTLREQUEST_DEVICE_CONNECTIONS: DmConsumerConnections. It needs no
 *   prepared device.
 * - OSIOCTLREQUEST_FIRMWARE_NODE: FdtNodeDescriptionRead, for the device's
 *   own node. It needs no prepared device.
 *
 * Call with the device busy (DmConsumerRequestBegin), and without the bus
 * lock and the dependency lock. The requests to owners and drivers run
 * without the dependency lock, which is taken only for short sections.
 * Afterwards, controllers that ended and that nothing uses any more are
 * freed (DmControllerCollect) in one more short section. The waiting
 * devices are released after it is given back, because their release takes
 * the bus lock.
 *
 * @param consumer The device.
 * @param deviceId Registry ID of the device.
 * @param principal Verified process identity, already checked as the
 *                  device's driver.
 * @param request One of the requests above.
 * @param buffer The request's buffer. Each request checks its own size.
 * @param length Size of buffer in bytes.
 * @param rules What the device's bus adds.
 * @return The result of the request, OS_EBUSY while the bus shuts down for
 *         a request that would set something up, or
 *         OS_ENOTSUPPORTED for any other request and for a controller kind
 *         that the bus does not allow.
 */
__EXTERN oserr_t
DmConsumerRequest(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    enum OSIOCtlRequest                  request,
    _InOut_ void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules);

/**
 * @brief Undo what the driver of a device set up, because its process has
 * ended. The DriverLost operation of a bus whose devices have a dependency
 * record calls this (include/device-bus.h). The device stays registered with
 * its resources. The steps:
 * 1. Mark the device busy, as a request does, so the cleanup can change it
 *    without the bus lock while the removal of the bus sees it as in use. The
 *    bus is not asked, so the cleanup also runs while the bus is removed.
 * 2. End its controller, so no more requests go to the ended driver.
 * 3. Release its interrupts (rules->ReleaseInterrupts). The kernel has already
 *    removed the interrupt groups of the ended process.
 * 4. End its preparation (DmConsumerPreparationEnd). The interrupts go first,
 *    because the dependencies are kept while one still uses the device. The
 *    device manager has released the DMA lease of the driver already.
 * 5. Mark the device idle again.
 * A step that fails is logged by the code that runs it, and the next step
 * still runs.
 *
 * Call without any lock. Takes the bus lock and the dependency lock itself for
 * short sections, one after the other. Steps 3 and 4 may send requests to
 * controller drivers, so neither lock is held for them.
 *
 * @param consumer The device.
 * @param rules What the device's bus adds.
 */
__EXTERN void
DmConsumerDriverLost(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    const struct DmConsumerRequestRules* rules);

/**
 * GPIO lines of a driver (gpio-line.c).
 *
 * A driver sets and reads the GPIO lines that its device's own node, or a
 * node below it, names in a "gpios" or "-gpios" property, such as the reset
 * line of a PHY. The plan holds a GPIO line entry for each such line
 * (FdtPlatformGpio), so a prepared device is a GPIO user of every controller
 * whose lines it may set, and its requests need no accounting of their own.
 * The driver does its own timing. A line keeps the last level it was set to
 * after the device stops, as the GPIO contract has no call that gives a line
 * back.
 */

/**
 * @brief Check that a device is prepared by one process and holds the GPIO
 * line entry of its plan that one property entry names: node and property
 * name the entry, controller and line the decoded line. A line without an
 * entry, because its controller is the device or a node below it, or because
 * it is the "gpios" of a "gpio-hog" node, is not the device's to set.
 *
 * @param consumer The device. Busy, and called without the dependency lock.
 * @return OS_EOK. The errors of DmConsumerRequirePreparedBy. OS_EPERMISSIONS
 *         for a line without an entry, with one log line.
 */
__EXTERN oserr_t
DmConsumerPreparedGpioLine(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       principal,
    _In_ uint32_t                     node,
    _In_ const char*                  property,
    _In_ uint32_t                     controller,
    _In_ uint32_t                     line);

/**
 * @brief Handle OSIOCTLREQUEST_GPIO_LINE: make a line an output at a level,
 * set its level, or read it. Levels are asserted and released, and the
 * active-low flag of the line's reference is applied here.
 *
 * Call with the device busy and without the bus lock and the dependency
 * lock, as DmConsumerRequest is called. The request to the GPIO controller
 * holds only that controller's operation lock (controller/gpio.h).
 *
 * @param consumer The device.
 * @param deviceId Registry ID of the device, for the log.
 * @param principal Verified process identity, already checked as the
 *                  device's driver.
 * @param buffer DeviceGpioLineRequest from ddk/devices/gpio-line.h. The level
 *               of a read is written back into it.
 * @param length Exact wire size.
 * @param rules What the device's bus adds. A bus that shuts down refuses the
 *              request with OS_EBUSY.
 * @return See ddk/devices/gpio-line.h.
 */
__EXTERN oserr_t
DmConsumerGpioLine(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _InOut_ void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules);

/**
 * @brief Handle OSIOCTLREQUEST_DEVICE_CONNECTIONS (connections.c): tell a
 * driver which I2C controllers its device's own node names. deviced forwards
 * no transfer. The driver sends its transfers to the controller's driver
 * itself, with the two IDs of the answer.
 *
 * Works before the device is prepared. A prepared device is a user of the
 * controller, which then cannot disable its I2C kind. The controller can still
 * end, when its driver does. Both IDs are UUID_INVALID then.
 *
 * Call with the device busy, and without the bus lock and the dependency
 * lock. Takes the dependency lock for a short section.
 *
 * @param consumer The device.
 * @param buffer DeviceConnectionsRequest from ddk/devices/connections.h. The
 *               answer is written back into it. Unchanged on failure.
 * @param length Exact wire size.
 * @return OS_EOK, also for a device without connections. OS_EINVALPARAMS for a
 *         bad buffer or version, OS_ENOENT for an index past the last
 *         connection, or the decoding error of the dependency plan.
 */
__EXTERN oserr_t
DmConsumerConnections(
    _In_    const struct DmDependencyConsumer* consumer,
    _InOut_ void*                              buffer,
    _In_    size_t                             length);

/**
 * @brief Callback invoked by cross-bus waiting notifications to check and
 * release waiting devices on a bus. Called from a job that holds the waiting
 * lock (g_waitingLock in waiting.c) and no other lock. That lock keeps the
 * listener registered while the callback runs. The callback takes the lock of
 * its bus and then the dependency lock itself, and must not register or
 * unregister a listener.
 */
typedef void (*DmWaitingBusReleaseFn)(
    _In_ void* context);

/**
 * @brief Listener record embedded in a bus so controller enables on another
 * bus can schedule a release pass for this bus's waiting devices.
 */
struct DmWaitingBusListener {
    struct DmWaitingBusListener* Next;
    DmWaitingBusReleaseFn        Release;
    void*                        Context;
};

/**
 * @brief Initialize the waiting-bus listener lock. Called once from
 * DmDependencyInitialize before any bus starts. Needs no lock.
 */
__EXTERN void
DmWaitingInitialize(void);

/**
 * @brief Register a bus listener for cross-bus waiting-device notifications.
 * Must be called without holding any bus lock or the dependency lock.
 * Lock order: waiting lock -> bus lock -> dependency lock.
 */
__EXTERN void
DmWaitingRegisterBus(
    _InOut_ struct DmWaitingBusListener* listener,
    _In_    DmWaitingBusReleaseFn        release,
    _In_    void*                        context);

/**
 * @brief Unregister a bus listener previously passed to DmWaitingRegisterBus.
 * Safe to call if the listener was never registered. Must be called without
 * holding any bus lock or the dependency lock.
 */
__EXTERN void
DmWaitingUnregisterBus(
    _InOut_ struct DmWaitingBusListener* listener);

/**
 * @brief Schedule an asynchronous release pass on all registered buses other
 * than excludeContext. Does nothing when at most one bus is registered. Safe
 * to call while holding a bus lock and the dependency lock.
 *
 * @param excludeContext Context pointer of the bus that already ran its own
 *                       release pass, or NULL to notify every registered bus.
 */
__EXTERN void
DmWaitingNotifyOtherBuses(
    _In_ void* excludeContext);

#endif //!__DEVICED_DEPENDENCY_CONSUMER_H__
