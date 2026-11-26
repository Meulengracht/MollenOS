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
 * The record of one controller's device, shared by the three files that work
 * on it: controller.c (enabling, disabling and ending a controller),
 * clock-owner.c (its clock owner) and gpio.c (its GPIO lines).
 */

#ifndef __DEVICED_PLATFORM_CONTROLLER_RECORD_H__
#define __DEVICED_PLATFORM_CONTROLLER_RECORD_H__

#include <firmware/bindings/controllers.h>

#include <bus/platform/records.h>
#include <bus/platform/controller/calls.h>

// Clock controller nodes of one device: its clock node plus routes.
#define PLATFORM_CONTROLLER_MAX_CLOCK_NODES (1 + FDT_CONTROLLER_MAX_ROUTES)

// Distinct clocks of one clock controller that can be in use at the same time.
#define PLATFORM_CONTROLLER_MAX_CLOCKS      16

/**
 * @brief Context of one clock dependency owner registration.
 * Node is the clock controller node that consumers name. For a manifest route,
 * only SourceClock of that node is handled, and it is sent to the driver as
 * ControllerClock. Without a route, the consumer's clock cell is sent as is.
 */
struct PlatformControllerClockNode {
    struct PlatformController* Controller;
    uint32_t                   Node;
    int                        Routed;
    uint32_t                   SourceClock;
    uint32_t                   ControllerClock;
};

/**
 * @brief Whether a clock slot is in use, and who started the clock.
 */
enum PlatformControllerClockSlot {
    // No user. Users is zero. A zeroed controller has only free slots. The
    // first acquire of a clock takes a free slot, and the last release
    // returns it here.
    PlatformControllerClockFree = 0,
    // In use. The clock was already running when its first user came, so the
    // last user leaves it running.
    PlatformControllerClockFoundRunning,
    // In use. deviced started the clock for its first user, so the last user
    // stops it again.
    PlatformControllerClockStarted
};

/**
 * @brief Use count of one driver clock, shared by every consumer token.
 * Users is zero exactly when State is PlatformControllerClockFree.
 */
struct PlatformControllerClockState {
    uint32_t                         Clock;
    uint32_t                         Users;
    enum PlatformControllerClockSlot State;
};

/**
 * @brief Whether a controller's device still takes requests.
 */
enum PlatformControllerState {
    // The driver answers the requests sent for the controller.
    PlatformControllerWorking,
    // The device was removed, or its driver was found gone. No more requests
    // are sent, and the record is freed once no consumer uses it.
    PlatformControllerEnded
};

/**
 * @brief Record of a device that works as a GPIO and or clock controller.
 * Kinds holds the enabled DEVICE_CONTROLLER_* bits. State starts as
 * PlatformControllerWorking and only ever changes to PlatformControllerEnded.
 * The record stays at one address, because owner registrations point into it.
 */
struct PlatformController {
    struct PlatformEntry*               Entry;
    struct PlatformControllerTarget     Target;
    uuid_t                              Principal;
    uint32_t                            Kinds;
    enum PlatformControllerState        State;
    uint32_t                            GpioNode;
    uint32_t                            GpioUsers;
    uint32_t                            ClockNodeCount;
    struct PlatformControllerClockNode  ClockNodes[PLATFORM_CONTROLLER_MAX_CLOCK_NODES];
    struct PlatformControllerClockState Clocks[PLATFORM_CONTROLLER_MAX_CLOCKS];
};

/**
 * @brief Pass on the result of a request to the controller driver.
 * OS_ECONNABORTED means the request could not reach the driver, so the
 * driver is gone. The controller ends then, and later requests fail without
 * being sent. The caller must hold Bus->Lock.
 *
 * @param controller Controller the request was sent for.
 * @param status Result of a PlatformControllerGpio or PlatformControllerClock call.
 * @return status, unchanged.
 */
__EXTERN oserr_t
PlatformControllerCheckResult(
    _In_ struct PlatformController* controller,
    _In_ oserr_t                    status);

/**
 * @brief Find the controller that has GPIO enabled for a node. A controller
 * that has ended is found as well, since its users may still have to leave.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose devices are searched.
 * @param gpioNode Firmware node offset of the GPIO controller.
 * @return The controller, or NULL when no device has enabled GPIO for the node.
 */
__EXTERN struct PlatformController*
PlatformGpioFindController(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            gpioNode);

/**
 * @brief Register a clock owner for the clock node and for every clock route
 * of a controller. Either all of them are registered or none.
 * The caller must hold Bus->Lock.
 *
 * @param controller Controller without registered clock nodes.
 * @param nodes Controller nodes found in the firmware tree.
 * @return OS_EOK, or the error of the registration that failed.
 */
__EXTERN oserr_t
PlatformControllerClocksRegister(
    _In_ struct PlatformController*       controller,
    _In_ const struct FdtControllerNodes* nodes);

/**
 * @brief Unregister every clock owner of a controller. The caller must hold
 * Bus->Lock.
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
PlatformControllerClocksUnregister(
    _In_ struct PlatformController* controller);

#endif //!__DEVICED_PLATFORM_CONTROLLER_RECORD_H__
