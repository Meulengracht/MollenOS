/**
 * Copyright 2026, Philip Meulengracht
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
 * Qualcomm GENI I2C driver (stage N5 of docs/acpi-input-design.md): the
 * controller record and the functions the module's files call on each other.
 * controller.c starts and stops controllers and runs transfers. engine.c
 * does the register work, interrupt.c the fast handler, and timing.c gives the
 * bus speed. The shared I2C library (modules/serial/i2c/common) answers the
 * I2C contract (contracts/i2c.gr) and lets one transfer at a time through to a
 * controller.
 *
 * Locking: one module lock protects the controller list and these fields of
 * every controller: State, EngineState, Activities, EventDescriptor, Logged,
 * Engine and the event work of Interrupt (GeniInterruptTakeEvents). Contract
 * belongs to the I2C library and its lock, which may be taken while this one
 * is held, never the other way round. No job holds the lock while it waits for
 * another process, as the answers of deviced reach the module through its
 * event loop, which takes the lock for every interrupt event. Three jobs
 * write a controller without the lock, each while it is the only job that
 * uses those fields:
 * - the start job: Resources, Registers, Timing and Interrupt, while State
 *   is GENI_CONTROLLER_STARTING,
 * - the interrupt setup job: Interrupt, while EngineState is
 *   GENI_ENGINE_CONNECTING,
 * - the teardown job: Resources, Registers, Interrupt and the engine's
 *   registers, while State is GENI_CONTROLLER_RELEASING.
 * Each of them counts as an activity until it is done, except the teardown
 * job, which waits until every activity has ended before it starts. Waits on
 * Changed let go of the lock. A transfer holds the lock but for its waits. The
 * I2C library counts it, and the teardown waits for the library as well.
 */

#ifndef __GENI_I2C_H__
#define __GENI_I2C_H__

#include <ddk/devices/acpi.h>
#include <ds/list.h>
#include <os/osdefs.h>
#include <os/usched/cond.h>

#include <ddk/i2c/i2c-controller.h>

#include "engine.h"
#include "interrupt.h"

/**
 * @brief Where a controller is in its life.
 */
enum GeniControllerState {
    // The start job asks deviced for the device's resources, without the
    // module lock. Transfers are refused.
    GENI_CONTROLLER_STARTING,
    // deviced knows the device as an I2C controller. Transfers are served.
    GENI_CONTROLLER_READY,
    // No new transfer starts, and running ones stop their command. Teardown
    // waits for every activity to end.
    GENI_CONTROLLER_STOPPING,
    // The teardown job gives the resources back, without the module lock.
    // A teardown step that failed leaves the controller here, with Resources
    // at that step, so a later teardown goes on from it.
    GENI_CONTROLLER_RELEASING
};

/**
 * @brief The resources a controller holds, in the order the start takes
 * them. Teardown gives them back in the opposite order, one step each.
 */
enum GeniResourceStep {
    // Nothing is held.
    GENI_RESOURCES_NONE,
    // DevicePrepare failed. deviced may keep part of it to undo, and only a
    // DeviceStop from this process retries that.
    GENI_RESOURCES_PREPARE_FAILED,
    // DevicePrepare succeeded.
    GENI_RESOURCES_PREPARED,
    // The register range is mapped.
    GENI_RESOURCES_MAPPED,
    // The interrupt is reserved with the bus, perhaps only in part, and
    // perhaps turned on.
    GENI_RESOURCES_INTERRUPT,
    // deviced knows the device as an I2C controller (DEVICE_CONTROLLER_I2C).
    GENI_RESOURCES_CONTROLLER_KIND
};

/**
 * @brief What the driver knows about the engine. Nothing is read from it
 * before the first transfer.
 */
enum GeniEngineState {
    // No register has been read.
    GENI_ENGINE_UNTOUCHED,
    // The identity was usable and the engine is set up. A job turns its
    // interrupt on through the bus.
    GENI_ENGINE_CONNECTING,
    // The engine is set up and its interrupt is on.
    GENI_ENGINE_READY,
    // The identity showed an engine the driver can't use. Logged once.
    GENI_ENGINE_REFUSED,
    // Setup or its interrupt failed, or a command did not stop. Logged once.
    GENI_ENGINE_FAULTED
};

/**
 * @brief Whether a job tears the controller down. Only one may: a second
 * teardown that comes while the first waits or gives resources back is
 * refused.
 */
enum GeniTeardownState {
    GENI_TEARDOWN_NONE,
    GENI_TEARDOWN_RUNNING
};

// Lines of a controller that are logged once, as bits of
// GeniController_t.Logged. Each of them could repeat with every transfer.
#define GENI_LOGGED_FAILED_TRANSFER  0x01U
#define GENI_LOGGED_MISSED_INTERRUPT 0x02U
#define GENI_LOGGED_SLOW_SETUP       0x04U
#define GENI_LOGGED_COMMAND_START    0x08U
#define GENI_LOGGED_COMMAND_END      0x10U
#define GENI_LOGGED_CLOCK            0x20U
#define GENI_LOGGED_WAIT             0x40U
#define GENI_LOGGED_RESTORE          0x80U

/**
 * @brief One I2C controller. Header is keyed by the deviced device ID. Path is
 * the ACPI path for the log. Registers is the mapped range that
 * Engine.Registers points to. Timing is the SCL timing from timing.c.
 * Contract is the controller's record in the shared I2C library. Activities
 * counts the jobs that use the controller, besides the transfers: the start,
 * a wait for the start and the interrupt setup job. EventDescriptor is the
 * interrupt's event descriptor for the event work, or -1. Teardown says whether
 * a job tears the controller down. TeardownPass marks the controllers
 * GeniControllersReleaseAll has tried. Changed is signaled whenever the state,
 * a message or an activity changes. Logged holds GENI_LOGGED_* bits.
 */
typedef struct GeniController {
    element_t                Header;
    uuid_t                   DeviceId;
    char                     Path[ACPI_DEVICE_MAX_PATH];
    enum GeniControllerState State;
    enum GeniResourceStep    Resources;
    enum GeniEngineState     EngineState;
    I2CController_t          Contract;
    uint32_t                 Activities;
    int                      EventDescriptor;
    enum GeniTeardownState   Teardown;
    uint32_t                 TeardownPass;
    uint32_t                 Logged;
    DeviceIo_t               Registers;
    GeniEngine_t             Engine;
    GeniTiming_t             Timing;
    GeniInterrupt_t          Interrupt;
    struct usched_cnd        Changed;
} GeniController_t;

/**
 * @brief Set up the module lock. Call once, before anything else.
 */
__EXTERN void
GeniControllersInitialize(void);

/**
 * @brief Start a controller for a device that deviced gave to the driver:
 * prepare it, map its registers, reserve its interrupt, take the bus speed
 * and tell deviced that the device works as an I2C controller. No register
 * is read. A failed step is logged with one line, and the controller is torn
 * down at once.
 * @param deviceId ACPI device of the engine.
 * @param path     Its ACPI path, for the log. Copied.
 */
__EXTERN void
GeniControllerRegister(
    _In_ uuid_t      deviceId,
    _In_ const char* path);

/**
 * @brief Stop a controller and free it. A running transfer is stopped on the
 * bus and answered with OS_ECANCELLED. The teardown waits a bounded time for
 * the jobs that use the controller.
 * @return OS_EOK, OS_ENOENT for an unknown device, OS_EBUSY while another
 *         job tears it down, OS_ETIMEOUT when a job
 *         still used the controller after the time limit, or the error of
 *         the teardown step that failed. In both last cases the controller
 *         stays listed with what it holds, and a later call goes on.
 */
__EXTERN oserr_t
GeniControllerUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Stop every controller, for module unload. Each controller gets one
 * teardown. One that can't finish stays listed with what it holds, and its
 * step has been logged.
 */
__EXTERN void
GeniControllersReleaseAll(void);

/**
 * @brief Handle an I/O set event if it belongs to a controller's interrupt.
 * @param descriptor Descriptor of the event.
 * @return OS_EOK when it belongs to a controller, OS_ENOENT when it is not
 *         ours.
 */
__EXTERN oserr_t
GeniControllersHandleEvent(
    _In_ int descriptor);

/**
 * @brief Wait until the start of a controller has finished, at most a few
 * seconds, and tell whether it serves transfers. deviced asks a driver for
 * its protocols right after it gives it the device, while the start still
 * runs.
 * @return true when the controller is ready.
 */
__EXTERN bool
GeniControllerWaitReady(
    _In_ uuid_t deviceId);

/**
 * @brief Give the SCL timing of a controller: the 400 kHz row of its CLKD
 * package (decision I11), which the driver evaluates through deviced, or
 * the 400 kHz row of system's table for a 19.2 MHz source clock when the
 * device has no CLKD, CLKD fails, times out or has another form, or has no
 * usable row. Each such case gives one debug line. May wait up to the
 * deadline of an evaluation (5 seconds), so it runs in the start only.
 *
 * @param deviceId Device of the controller.
 * @param path     Its ACPI path, for the log.
 * @param timing   Receives the timing.
 * @return OS_EOK, OS_EOOM, or the error of the request when deviced or the
 *         transport refused it (OS_EPERMISSIONS, OS_EPROTOCOL and the like).
 */
__EXTERN oserr_t
GeniTimingQuery(
    _In_  uuid_t        deviceId,
    _In_  const char*   path,
    _Out_ GeniTiming_t* timing);

#endif //!__GENI_I2C_H__
