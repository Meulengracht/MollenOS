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
 * - The use of the reset line of its PHY, for an Ethernet MAC (phy-reset.c).
 *
 * The requests of a device's driver that reach these reach them through
 * DmConsumerRequest (requests.c), on every bus.
 *
 * The lock of the device's bus protects the record. The functions that also
 * reach an owner need the dependency lock as well, see the locking rule in
 * dependency/owners.h. Each function below says which locks it needs.
 */

#ifndef __DEVICED_DEPENDENCY_CONSUMER_H__
#define __DEVICED_DEPENDENCY_CONSUMER_H__

#include <ddk/devices/ethernet.h>
#include <ddk/devices/resources.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/tree/tree.h>
#include <os/types/device.h>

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
 * @brief How far a device has used the reset line of its PHY since it was
 * last stopped. The PHY is the chip that drives the Ethernet cable.
 */
enum DmPhyResetState {
    // The device is not a user of the line's GPIO controller. A zeroed
    // record starts here. The first pulse leaves it, and DmPhyResetRelease
    // returns here.
    DmPhyResetIdle = 0,
    // The device is a user of the line's GPIO controller, and every pulse
    // since the first one completed. The line is an output at the released
    // level.
    DmPhyResetPulsed,
    // The device is a user of the line's GPIO controller, and the last pulse
    // stopped part way. The PHY may still be held in reset. The device
    // counts as not prepared until its driver stops it.
    DmPhyResetFailed
};

/**
 * @brief What deviced keeps about the reset line of one device's PHY.
 * Controller is the firmware node of the line's GPIO controller, and is
 * valid in every state except DmPhyResetIdle.
 */
struct DmPhyResetLine {
    enum DmPhyResetState State;
    uint32_t             Controller;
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

    // phy-reset.c: the device's use of the reset line of its PHY. Only an
    // Ethernet MAC whose firmware node names such a line ever leaves
    // DmPhyResetIdle.
    struct DmPhyResetLine         PhyReset;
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
 * The five functions below share these rules:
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

/**
 * The PHY reset line (phy-reset.c).
 *
 * The firmware node of an Ethernet MAC may name the reset line of its PHY as
 * a line of a GPIO controller (struct DeviceEthernetReset). deviced sends
 * the reset pulse as GPIO requests to the driver of that controller
 * (dependency/controller/gpio.h), so it writes no register of the line
 * itself. Nothing here depends on the bus of the MAC.
 */

/**
 * @brief Pulse the reset line of a device's PHY: set the line to an output
 * at the asserted level, wait reset->AssertUs, set the released level, and
 * wait reset->DeassertUs so the PHY is ready for MDIO, the management bus of
 * the PHY. Bit 0 of reset->Flags tells that the line is active low, so the
 * asserted level is 0.
 *
 * The first pulse makes the device a user of the line's GPIO controller
 * (DmGpioAddUser), so the controller cannot be disabled under it. It stays a
 * user until DmPhyResetRelease.
 *
 * Takes the dependency lock for each GPIO request and gives it back before
 * each wait, so other devices are not held up for the length of the pulse.
 * Call with the lock of the device's bus held and the dependency lock not
 * held.
 *
 * @param consumer Device whose PHY is reset. Its PhyReset must not be in
 *                 DmPhyResetFailed.
 * @param reset    Reset line from the firmware node of the MAC, with
 *                 GpioPresent set. Every call for a device must name the same
 *                 line.
 * @return OS_EOK. The error of DmGpioAddUser when the first pulse found no
 *         working GPIO controller, with nothing changed. The error of a GPIO
 *         request (OS_ENOTSUPPORTED from the driver becomes OS_EDEVFAULT) or
 *         of a wait, with the line in DmPhyResetFailed.
 */
__EXTERN oserr_t
DmPhyResetPulse(
    _InOut_ struct DmDependencyConsumer*      consumer,
    _In_    const struct DeviceEthernetReset* reset);

/**
 * @brief End a device's use of its PHY reset line: it stops being a user of
 * the line's GPIO controller (DmGpioRemoveUser), which works after the
 * controller has ended as well. The line itself is left as it is. The GPIO
 * contract has no call that gives a line back, so the line stays an output
 * at the released level. Nothing happens in DmPhyResetIdle.
 *
 * @param consumer Device whose use of the line ends. Its PhyReset ends in
 *                 DmPhyResetIdle.
 */
__EXTERN void
DmPhyResetRelease(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief Tell whether the last PHY reset pulse of a device failed.
 * Needs only the lock of the consumer's bus.
 *
 * @param consumer Device to check.
 * @return Nonzero in DmPhyResetFailed.
 */
__EXTERN int
DmPhyResetHasFailed(
    _In_ const struct DmDependencyConsumer* consumer);

/**
 * @brief Decide whether an Ethernet MAC must wait before it is given to a
 * driver, because the GPIO controller of its PHY reset line does not work
 * yet. Its driver would fail the first PHY reset otherwise. The bus calls
 * this for a MAC only, next to DmConsumerWaitingCheck.
 *
 * The Ethernet description of the node is decoded quietly. A MAC whose
 * description does not decode, or names no reset line, does not wait. Its
 * driver gets the decoding error when it asks for the reset.
 *
 * @param consumer The MAC. Its Tree, Node, Name and BusName are used.
 * @param log DmWaitingLogNone, or the level of one line that names the
 *            controller.
 * @return Nonzero when the MAC must wait.
 */
__EXTERN int
DmPhyResetWaits(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ enum DmWaitingLog                  log);

/**
 * @brief What a bus adds to the dependency requests of its devices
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
     * still stop, disable their controllers, read a clock rate and run a
     * supply request. Every other request answers OS_EBUSY. Optional, NULL
     * for a bus that refuses the requests of its devices itself while it
     * goes away.
     *
     * @param bus The Bus entry below.
     * @return Nonzero while the bus shuts down.
     */
    int (*IsShuttingDown)(
        _In_ void* bus);

    /**
     * @brief Check the waiting devices of the bus, and give the ones that
     * wait for nothing any more to their drivers from a job. Called with the
     * lock of the bus and the dependency lock held, after a device of the
     * bus has become a controller. Required.
     *
     * @param bus The Bus entry below.
     */
    void (*ReleaseWaiting)(
        _In_ void* bus);

    // The bus of the device, as it was given to DmWaitingRegisterBus. The
    // other buses are told about a new controller, this one is not.
    void*                        Bus;
};

/**
 * @brief Handle a request of a device's driver that reaches the device's
 * dependencies. Every bus whose devices have a dependency plan passes these
 * requests here, so a device answers them the same way on each bus:
 *
 * - OSIOCTLREQUEST_DEVICE_SET_STAGE: DmConsumerSetStage. A stop also ends
 *   the device's use of its PHY reset line.
 * - OSIOCTLREQUEST_DEVICE_RESET: DmConsumerReset.
 * - OSIOCTLREQUEST_CLOCK_RATE and OSIOCTLREQUEST_CLOCK_MIN_RATE.
 * - OSIOCTLREQUEST_SUPPLY_CONTROL.
 * - OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE:
 *   DmControllerControl. After an enable, the waiting devices of every bus
 *   are checked again.
 * - OSIOCTLREQUEST_ETHERNET_PHY_RESET: one pulse on the reset line that the
 *   device's firmware node names (DmPhyResetPulse). OS_EOK without a pulse
 *   for a MAC that names no line. The bus passes this on for a MAC only.
 *
 * A device whose last PHY reset failed answers OS_EBUSY to every request
 * but a stop, a prepare (which stops it first) and the controller requests.
 *
 * Call with the lock of the device's bus held, and the dependency lock not
 * held. The dependency lock is taken here. Controllers that ended and have
 * no users left are freed before it is given back (DmControllerCollect).
 *
 * @param consumer The device.
 * @param deviceId Registry ID of the device.
 * @param principal Verified process identity, already checked as the
 *                  device's driver.
 * @param request One of the requests above.
 * @param buffer The request's buffer. Each request checks its own size.
 * @param length Size of buffer in bytes.
 * @param rules What the device's bus adds.
 * @return The result of the request, OS_EBUSY as described above, or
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
 * @brief Callback invoked by cross-bus waiting notifications to check and
 * release waiting devices on a bus. Called with no locks held.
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
 * @brief Queue a job that enables driver binding for a waiting device and log
 * the release. Binding runs without locks in the queued job.
 *
 * @param deviceId Registry ID of the device to bind.
 * @param busName Bus label for the log line (e.g. "Platform" or "RP1").
 * @param deviceName Device name for the log line.
 * @return OS_EOK when the job was queued, or OS_EUNKNOWN if queueing failed.
 */
__EXTERN oserr_t
DmWaitingBindDevice(
    _In_ uuid_t      deviceId,
    _In_ const char* busName,
    _In_ const char* deviceName);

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
