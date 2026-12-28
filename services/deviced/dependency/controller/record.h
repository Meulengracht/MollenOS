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
 * The record of one controller's device, shared by the files that work
 * on it: controller.c (enabling, disabling and ending a controller),
 * clock-owner.c (its clock owner), pins-owner.c (its pin-state owner),
 * switch-owner.c with reset-owner.c and power-domain-owner.c (its reset and
 * power domain owners), gpio.c (its GPIO lines), i2c-owner.c (its I2C owner)
 * and firmware.c (its requests to the platform firmware).
 *
 * Locking rule of a record:
 * - OperationLock is held across one operation on the controller: an owner
 *   operation (acquire, release, rate, switch), one GPIO line request, one
 *   interrupt route request or the display stop. Every request to the
 *   controller's driver is made with it held, and with no dependency lock
 *   and no bus lock held. It protects the state that the owners of the
 *   controller keep: the clock slots, the reset and power domain switch
 *   sets and the pin states. Two devices that acquire the same clock at
 *   the same time therefore cause one probe and one switch-on.
 * - The dependency lock protects the list of records, State, Kinds, the
 *   registrations, GpioUsers and CallsInFlight. Code that holds
 *   OperationLock takes it only for short sections, so the lock order is
 *   OperationLock before the dependency lock. State only ever moves from
 *   DmControllerWorking to DmControllerEnded. An operation reads it with
 *   DmControllerIsWorking, so a controller that ends while a request is
 *   out is seen at the next check.
 * - A record is freed only when nothing uses it and no call is in flight:
 *   no owner of its nodes has users or reservations (DmDependencyUsers),
 *   GpioUsers is zero and CallsInFlight is zero. DmControllerCollect and a
 *   new enable free an ended record by this rule. A disable of the last
 *   kinds frees a working record, and refuses with OS_EBUSY while any of
 *   these counts is nonzero. Code that calls the driver gives up the
 *   dependency lock for the call, so it must be counted first. A device
 *   that holds a token or a GPIO user is counted already. Every other
 *   caller raises CallsInFlight (DmControllerCallBegin) in the dependency
 *   lock section that finds the record, and lowers it again afterwards
 *   (DmControllerCallEnd).
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_RECORD_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_RECORD_H__

#include <firmware/bindings/controllers.h>
#include <firmware/bindings/pins.h>
#include <os/usched/mutex.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/calls.h>

// Clock controller nodes of one device: its clock node plus routes.
#define DM_CONTROLLER_MAX_CLOCK_NODES (1 + FDT_CONTROLLER_MAX_ROUTES)

// Distinct clocks of one clock controller that can be in use at the same time.
#define DM_CONTROLLER_MAX_CLOCKS      16

// Distinct reset lines, or distinct power domains, of one controller that can
// be in use at the same time.
#define DM_CONTROLLER_MAX_SWITCHES    16

/**
 * @brief Context of one clock dependency owner registration.
 * Node is the clock controller node that consumers name. For a manifest route,
 * only SourceClock of that node is handled, and it is sent to the driver as
 * ControllerClock. Without a route, the consumer's clock cell is sent as is.
 */
struct DmControllerClockNode {
    struct DmController* Controller;
    uint32_t             Node;
    int                  Routed;
    uint32_t             SourceClock;
    uint32_t             ControllerClock;
};

/**
 * @brief Whether a clock slot is in use, and who started the clock.
 */
enum DmControllerClockSlot {
    // No user. Users is zero. A zeroed controller has only free slots. The
    // first acquire of a clock takes a free slot, and the last release
    // returns it here.
    DmControllerClockFree = 0,
    // In use. The clock was already running when its first user came, so the
    // last user leaves it running.
    DmControllerClockFoundRunning,
    // In use. deviced started the clock for its first user, so the last user
    // stops it again.
    DmControllerClockStarted
};

/**
 * @brief Use count of one driver clock, shared by every consumer token.
 * Users is zero exactly when State is DmControllerClockFree.
 */
struct DmControllerClockState {
    uint32_t                   Clock;
    uint32_t                   Users;
    enum DmControllerClockSlot State;
};

/**
 * @brief Whether the slot of one reset line or power domain is in use.
 */
enum DmControllerSwitchSlot {
    // No user. Users is zero. A zeroed controller has only free slots. The
    // first acquire of a number takes a free slot, and the last release
    // returns it here.
    DmControllerSwitchFree = 0,
    // In use. deviced switched the number on for its first user (a reset line
    // deasserted, a power domain enabled), and switches it off again after
    // its last.
    DmControllerSwitchOn
};

/**
 * @brief Use count of one reset line or power domain of the driver, shared
 * by every consumer token. Users is zero exactly when State is
 * DmControllerSwitchFree.
 */
struct DmControllerSwitch {
    uint32_t                    Number;
    uint32_t                    Users;
    enum DmControllerSwitchSlot State;
};

struct DmController;

/**
 * @brief The reset lines or the power domains of one controller, and the
 * owner that counts their users (switch-owner.c). Kind is the dependency
 * kind the owner registers for, Name names a number in log lines, such as
 * "reset line", and Switch sends one number on or off to the driver. Node is
 * the registered controller node, or FDT_CONTROLLER_NONE while the kind is
 * not enabled.
 */
struct DmControllerSwitchSet {
    struct DmController*           Controller;
    enum FdtPlatformDependencyKind Kind;
    const char*                    Name;
    oserr_t                      (*Switch)(struct DmController* controller, uint32_t number, int on);
    uint32_t                       Node;
    struct DmControllerSwitch      Switches[DM_CONTROLLER_MAX_SWITCHES];
};

/**
 * @brief Whether a controller's device still takes requests.
 */
enum DmControllerState {
    // The driver answers the requests sent for the controller.
    DmControllerWorking,
    // The device was removed, or its driver was found gone. No more requests
    // are sent, and the record is freed once no consumer uses it.
    DmControllerEnded
};

/**
 * @brief One applied or partially restored pin-state token of a controller.
 * AppliedCount tracks how many entries from State.Pins[0] are still applied
 * on the driver. A record with Users == 0 and AppliedCount != 0 is waiting
 * to finish restoring.
 */
struct DmControllerPinState {
    struct DmControllerPinState* Next;
    uint32_t                     Node;
    uint32_t                     Users;
    uint32_t                     AppliedCount;
    struct FdtPinState           State;
};

/**
 * @brief Record of a device that works as a GPIO controller, a clock
 * controller, a pin controller, a reset controller, a power domain
 * controller, an I2C controller or the way to the platform firmware, or any
 * mix of them.
 * Next links every record of the machine (controller.c). Consumer is the
 * controller's device, whose record points back here while this one exists.
 * Kinds holds the enabled DEVICE_CONTROLLER_* bits. State starts as
 * DmControllerWorking and only ever changes to DmControllerEnded.
 * AcpiPath is the namespace path of a device of the ACPI device bus, or of the
 * ACPI node of a PCI function. It keys the record (DmControllerFindAcpi), and is
 * NULL for a Device Tree device. The string stays valid for the lifetime of deviced.
 * GpioNode, PinsNode, I2cNode, Resets.Node and PowerDomains.Node are
 * FDT_CONTROLLER_NONE while their kind is not enabled. ClockNodeCount is zero
 * then. A device of the ACPI device bus has no nodes, so they stay
 * FDT_CONTROLLER_NONE there, also with the GPIO or I2C kind enabled.
 * GpioUsers counts the devices that use GPIO lines of the controller: a
 * prepared device whose plan names a line of it (the GPIO line owner of
 * gpio.c), a regulator, a connected
 * interrupt pin of the ACPI bus. CallsInFlight counts the requests to the driver that are out
 * and that no user covers (see the locking rule at the top of this file).
 * OperationLock is held across one operation on the controller.
 * The record stays at one address, because owner registrations point into it.
 */
struct DmController {
    struct DmController*          Next;
    struct DmDependencyConsumer*  Consumer;
    const char*                   AcpiPath;
    struct DmControllerTarget     Target;
    uuid_t                        Principal;
    uint32_t                      Kinds;
    enum DmControllerState        State;
    struct usched_mtx             OperationLock;
    uint32_t                      CallsInFlight;
    uint32_t                      GpioNode;
    uint32_t                      GpioUsers;
    uint32_t                      PinsNode;
    uint32_t                      I2cNode;
    struct DmControllerPinState*  PinStates;
    uint32_t                      ClockNodeCount;
    struct DmControllerClockNode  ClockNodes[DM_CONTROLLER_MAX_CLOCK_NODES];
    struct DmControllerClockState Clocks[DM_CONTROLLER_MAX_CLOCKS];
    struct DmControllerSwitchSet  Resets;
    struct DmControllerSwitchSet  PowerDomains;
};

/**
 * @brief End a controller when a request to it found its driver gone.
 * OS_ECONNABORTED means the request could not reach the driver. The
 * controller ends then, and later requests fail without being sent. Only
 * the request layer in calls.c calls this, with OperationLock held. Takes
 * the dependency lock itself to change State.
 *
 * @param controller Controller the request was sent for.
 * @param status Result of the request.
 * @return status, unchanged.
 */
__EXTERN oserr_t
DmControllerEndIfDriverLost(
    _In_ struct DmController* controller,
    _In_ oserr_t              status);

/**
 * @brief Tell whether a controller still takes requests. Takes the dependency
 * lock itself, so call it without that lock, for example with OperationLock
 * held.
 *
 * @param controller Controller to check, kept alive by the caller.
 * @return Nonzero while State is DmControllerWorking.
 */
__EXTERN int
DmControllerIsWorking(
    _In_ struct DmController* controller);

/**
 * @brief Count a request to the driver that no user covers, so the record is
 * not freed while it is out. Needs the dependency lock: call it in the same
 * section that found the record. The caller gives the dependency lock back,
 * takes OperationLock for the request, and calls DmControllerCallEnd once
 * the request has returned.
 *
 * @param controller Controller the request goes to.
 * @return OS_EOK, or OS_EOVERFLOW when the count is full. Nothing is counted
 *         then.
 */
__EXTERN oserr_t
DmControllerCallBegin(
    _In_ struct DmController* controller);

/**
 * @brief Take back what DmControllerCallBegin counted. Needs the dependency
 * lock. The record may be freed once the lock is given back, so the caller
 * must not touch it afterwards.
 *
 * @param controller Controller the request went to.
 */
__EXTERN void
DmControllerCallEnd(
    _In_ struct DmController* controller);

/**
 * @brief Find the controller that has GPIO enabled for a node. A controller
 * that has ended is found as well, since its users may still have to leave.
 *
 * @param gpioNode Firmware node offset of the GPIO controller.
 * @return The controller, or NULL when no device has enabled GPIO for the node.
 */
__EXTERN struct DmController*
DmGpioFindController(
    _In_ uint32_t gpioNode);

/**
 * @brief Register the GPIO line owner of a controller for its GPIO node, the
 * owner of the FdtPlatformGpio entries of dependency plans that name lines of
 * the node. Its Acquire makes the device a GPIO user of the controller and
 * its Release takes that back. Neither changes hardware or calls the driver.
 *
 * @param controller Controller whose GPIO kind is being enabled.
 * @param gpioNode   GPIO node found in the firmware tree.
 * @return OS_EOK, or the registration error.
 */
__EXTERN oserr_t
DmGpioLinesRegister(
    _In_ struct DmController* controller,
    _In_ uint32_t             gpioNode);

/**
 * @brief Unregister the GPIO line owner of a controller. Refuses with OS_EBUSY
 * while a device holds or reserves a line entry of the node, and changes
 * nothing then. Nothing happens for a controller without a GPIO node.
 *
 * @param controller Controller whose GPIO kind is being disabled or freed.
 * @return OS_EOK, OS_EBUSY, or the unregistration error.
 */
__EXTERN oserr_t
DmGpioLinesUnregister(
    _In_ struct DmController* controller);

/**
 * @brief The users of the GPIO line owner of a controller: the tokens of
 * devices that are prepared and the reservations of prepares that are still
 * running. Zero for a controller without a GPIO node.
 */
__EXTERN uint32_t
DmGpioLinesUsers(
    _In_ const struct DmController* controller);

/**
 * @brief Register the I2C owner of a controller for nodes->I2cNode, the owner
 * of the FdtPlatformI2c entries of dependency plans that name the node. Its
 * Acquire and Release change no hardware and send no request to the driver.
 * A device that is prepared counts as a user of the registration.
 *
 * @param controller Controller without a registered I2C node.
 * @param nodes      Controller nodes found in the firmware tree.
 * @return OS_EOK, or the registration error.
 */
__EXTERN oserr_t
DmI2cRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes);

/**
 * @brief Unregister the I2C owner of a controller. Refuses with OS_EBUSY while
 * a device holds or reserves an entry of the node, and changes nothing then.
 * Nothing happens for a controller without an I2C node, which includes every
 * controller of the ACPI device bus.
 *
 * @param controller Controller whose I2C kind is being disabled or freed.
 * @return OS_EOK, OS_EBUSY, or the unregistration error.
 */
__EXTERN oserr_t
DmI2cUnregister(
    _In_ struct DmController* controller);

/**
 * @brief The users of the I2C owner of a controller: the tokens of devices
 * that are prepared and the reservations of prepares that are still running.
 * Zero for a controller without an I2C node.
 */
__EXTERN uint32_t
DmI2cUsers(
    _In_ const struct DmController* controller);

/**
 * @brief Find the controller that serves requests to the platform firmware:
 * the one working controller with DEVICE_CONTROLLER_FIRMWARE enabled. An
 * ended controller is skipped. It has no users that must leave, and a new
 * device may take the kind over while the ended record is still kept for its
 * clock users.
 *
 * @return The controller, or NULL when no working controller has the kind.
 */
__EXTERN struct DmController*
DmFirmwareFindController(void);

/**
 * @brief Find the controller of an ACPI device that has one of kinds
 * enabled. An ended controller is found as well.
 *
 * @param path Namespace path with padded segments.
 * @param kind Any mix of DEVICE_CONTROLLER_GPIO and DEVICE_CONTROLLER_I2C.
 * @return The controller, or NULL when no device of that path enabled it.
 */
__EXTERN struct DmController*
DmControllerFindAcpi(
    _In_ const char* path,
    _In_ uint32_t    kind);

/**
 * @brief Walk the controller records of every bus.
 *
 * @param previous NULL for the first record, or the record returned last.
 * @return The next record, or NULL after the last one.
 */
__EXTERN struct DmController*
DmControllerNext(
    _In_ struct DmController* previous);

/**
 * @brief Register a clock owner for the clock node and for every clock route
 * of a controller. Either all of them are registered or none.
 *
 * @param controller Controller without registered clock nodes.
 * @param nodes Controller nodes found in the firmware tree.
 * @return OS_EOK, or the error of the registration that failed.
 */
__EXTERN oserr_t
DmControllerClocksRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes);

/**
 * @brief Unregister every clock owner of a controller.
 *
 * Each registration points into the controller record. A clock node that
 * stays registered therefore stays in ClockNodes, and the record must not be
 * freed while ClockNodeCount is not zero.
 *
 * @param controller Controller whose clock nodes are unregistered.
 * @return OS_EOK when no clock node of the controller is registered any more.
 *         OS_EBUSY when a device still holds one of its clocks. Nothing is
 *         unregistered then.
 *         Another error when a node could not be unregistered. The nodes
 *         before it in ClockNodes stay registered.
 */
__EXTERN oserr_t
DmControllerClocksUnregister(
    _In_ struct DmController* controller);

/**
 * @brief Register a pin-state owner for nodes->PinsNode.
 *
 * @param controller Controller without a registered pin node.
 * @param nodes      Controller nodes found in the firmware tree.
 * @return OS_EOK, or the registration error.
 */
__EXTERN oserr_t
DmControllerPinsRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes);

/**
 * @brief Unregister the pin-state owner of a controller. Needs the
 * dependency lock. Refuses with OS_EBUSY while any consumer still holds or
 * has reserved a pin state, and while a working controller still has pins
 * applied by a state that a failed rollback left behind
 * (DmControllerPinsRestorePending restores those). The states of an ended
 * controller are freed without a request.
 *
 * @param controller Controller whose pin node is unregistered.
 * @return OS_EOK, OS_EBUSY, or the unregister error.
 */
__EXTERN oserr_t
DmControllerPinsUnregister(
    _In_ struct DmController* controller);

/**
 * @brief Tell whether a controller has pin states that a failed rollback
 * left applied. Needs the dependency lock. Answers 0 while the pin node has
 * users or reservations, because their operations own the list then.
 *
 * @param controller Controller to check.
 * @return Nonzero when DmControllerPinsRestorePending has work to do.
 */
__EXTERN int
DmControllerPinsHasPending(
    _In_ struct DmController* controller);

/**
 * @brief Restore and free the pin states without users that a failed
 * rollback left applied. Sends requests to the driver: hold OperationLock,
 * not the dependency lock, and keep the record counted
 * (DmControllerCallBegin).
 *
 * @param controller Controller whose states are restored.
 * @return OS_EOK, or the error of a restore. The state stays then.
 */
__EXTERN oserr_t
DmControllerPinsRestorePending(
    _In_ struct DmController* controller);

/**
 * @brief Set up the switch set of a new controller record. Nothing is
 * registered.
 *
 * @param set        Switch set inside controller.
 * @param controller Controller the set belongs to.
 * @param kind       Dependency kind the owner registers for.
 * @param name       Name of one number in log lines, such as "reset line".
 * @param switchOn   Sends one number on (nonzero) or off (zero) to the driver.
 */
__EXTERN void
DmControllerSwitchesInitialize(
    _Out_ struct DmControllerSwitchSet* set,
    _In_  struct DmController*          controller,
    _In_  enum FdtPlatformDependencyKind kind,
    _In_  const char*                   name,
    _In_  oserr_t                     (*switchOn)(struct DmController* controller, uint32_t number, int on));

/**
 * @brief Register the owner of a switch set for a controller node.
 *
 * @param set  Switch set without a registered node.
 * @param node Controller node found in the firmware tree.
 * @return OS_EOK, or the registration error.
 */
__EXTERN oserr_t
DmControllerSwitchesRegister(
    _In_ struct DmControllerSwitchSet* set,
    _In_ uint32_t                      node);

/**
 * @brief Unregister the owner of a switch set. Refuses with OS_EBUSY while
 * any consumer still holds one of its numbers, and changes nothing then. The
 * registration points into the controller record, so the record must not be
 * freed while Node is not FDT_CONTROLLER_NONE.
 *
 * @param set Switch set whose node is unregistered.
 * @return OS_EOK when the set has no registered node any more, OS_EBUSY, or
 *         the unregister error.
 */
__EXTERN oserr_t
DmControllerSwitchesUnregister(
    _In_ struct DmControllerSwitchSet* set);

/**
 * @brief Count the tokens of a switch set that are not released yet.
 *
 * @param set Switch set of a controller.
 * @return The number of tokens, or 0 when the set has no registered node.
 */
__EXTERN uint32_t
DmControllerSwitchesUsers(
    _In_ const struct DmControllerSwitchSet* set);

/**
 * @brief Set up the reset lines of a new controller record (reset-owner.c).
 */
__EXTERN void
DmControllerResetsInitialize(
    _In_ struct DmController* controller);

/**
 * @brief Register a reset owner for nodes->ResetNode.
 *
 * @param controller Controller without a registered reset node.
 * @param nodes      Controller nodes found in the firmware tree.
 * @return OS_EOK, or the registration error.
 */
__EXTERN oserr_t
DmControllerResetsRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes);

/**
 * @brief Unregister the reset owner of a controller, see
 * DmControllerSwitchesUnregister.
 */
__EXTERN oserr_t
DmControllerResetsUnregister(
    _In_ struct DmController* controller);

/**
 * @brief Set up the power domains of a new controller record
 * (power-domain-owner.c).
 */
__EXTERN void
DmControllerPowerDomainsInitialize(
    _In_ struct DmController* controller);

/**
 * @brief Register a power domain owner for nodes->PowerDomainNode.
 *
 * @param controller Controller without a registered power domain node.
 * @param nodes      Controller nodes found in the firmware tree.
 * @return OS_EOK, or the registration error.
 */
__EXTERN oserr_t
DmControllerPowerDomainsRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes);

/**
 * @brief Unregister the power domain owner of a controller, see
 * DmControllerSwitchesUnregister.
 */
__EXTERN oserr_t
DmControllerPowerDomainsUnregister(
    _In_ struct DmController* controller);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_RECORD_H__
