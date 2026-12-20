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
 * clock-owner.c (its clock owner), gpio.c (its GPIO lines) and firmware.c
 * (its requests to the platform firmware).
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_RECORD_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_RECORD_H__

#include <firmware/bindings/controllers.h>
#include <firmware/bindings/pins.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/calls.h>

// Clock controller nodes of one device: its clock node plus routes.
#define DM_CONTROLLER_MAX_CLOCK_NODES (1 + FDT_CONTROLLER_MAX_ROUTES)

// Distinct clocks of one clock controller that can be in use at the same time.
#define DM_CONTROLLER_MAX_CLOCKS      16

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
 * @brief Record of a device that works as a GPIO controller, a clock
 * controller or the way to the platform firmware, or any mix of them.
 * Next links every record of the machine (controller.c). Consumer is the
 * controller's device, whose record points back here while this one exists.
 * Kinds holds the enabled DEVICE_CONTROLLER_* bits. State starts as
 * DmControllerWorking and only ever changes to DmControllerEnded.
 * AcpiPath is the namespace path of a device of the ACPI device bus, which
 * keys its record (DmControllerFindAcpi), and NULL for a Device Tree device.
 * The ACPI bus keeps the string for the lifetime of deviced.
 * The record stays at one address, because owner registrations point into it.
 */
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

struct DmController {
    struct DmController*          Next;
    struct DmDependencyConsumer*  Consumer;
    const char*                   AcpiPath;
    struct DmControllerTarget     Target;
    uuid_t                        Principal;
    uint32_t                      Kinds;
    enum DmControllerState        State;
    uint32_t                      GpioNode;
    uint32_t                      GpioUsers;
    uint32_t                      PinsNode;
    struct DmControllerPinState*  PinStates;
    uint32_t                      ClockNodeCount;
    struct DmControllerClockNode  ClockNodes[DM_CONTROLLER_MAX_CLOCK_NODES];
    struct DmControllerClockState Clocks[DM_CONTROLLER_MAX_CLOCKS];
};

/**
 * @brief End a controller when a request to it found its driver gone.
 * OS_ECONNABORTED means the request could not reach the driver. The
 * controller ends then, and later requests fail without being sent. Only
 * the request layer in calls.c calls this.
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
 * @brief Unregister the pin-state owner of a controller.
 * Refuses with OS_EBUSY while any consumer still holds a pin state.
 * Restores and frees any pending states with zero users before unregistering.
 *
 * @param controller Controller whose pin node is unregistered.
 * @return OS_EOK, OS_EBUSY, or the restore/unregister error.
 */
__EXTERN oserr_t
DmControllerPinsUnregister(
    _In_ struct DmController* controller);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_RECORD_H__
