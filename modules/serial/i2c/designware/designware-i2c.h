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
 * The DesignWare I2C driver (stage T3 of docs/x86-i2c-touchpad-design.md): the controller
 * record and the functions that main.c calls.
 *
 * controller.c starts and stops controllers and runs transfers. engine.c does the register
 * work, transfer.c holds the rules of a transfer, timing.c the timing of the clock line and
 * interrupt.c the fast handler. The shared I2C library (modules/serial/i2c/common) answers
 * the I2C contract and lets one transfer at a time through to a controller.
 *
 * Locking: one module lock protects the list of controllers and, in every controller,
 * State, Activities, Logged, Run and the registers of a running transfer. No job holds it
 * while it waits for deviced, as the answers of deviced reach the module through its event
 * loop, which takes the lock for every interrupt. The start job and the teardown job write
 * Resources, Registers, Engine and Interrupt without the lock. No other job uses them then,
 * as State is STARTING or RELEASING. The event loop only compares the event descriptor, which
 * is safe as all jobs of a module run on one execution unit. The I2C library has a lock of its own. It may be
 * taken while the module lock is held, and never the other way round.
 */

#ifndef __DESIGNWARE_I2C_H__
#define __DESIGNWARE_I2C_H__

#include <ddk/devices/bus.h>
#include <ds/list.h>
#include <ddk/i2c/i2c-controller.h>
#include <os/osdefs.h>
#include <os/usched/cond.h>

#include "engine.h"
#include "interrupt.h"
#include "transfer.h"

// Bytes of a controller's name with the terminating zero: "segment:bus:slot.function".
#define DESIGNWARE_NAME_LENGTH 32U

/**
 * @brief Where a controller is in its life.
 */
enum DesignwareControllerState {
    // The start job sets the controller up. Transfers are refused.
    DESIGNWARE_CONTROLLER_STARTING,
    // Transfers are served.
    DESIGNWARE_CONTROLLER_READY,
    // No new transfer starts, and a running one is aborted.
    DESIGNWARE_CONTROLLER_STOPPING,
    // Nothing uses the controller but the teardown job, which gives its resources back.
    DESIGNWARE_CONTROLLER_RELEASING,
    // A step of the teardown failed. The controller stays listed with what it holds.
    DESIGNWARE_CONTROLLER_KEPT
};

/**
 * @brief What a controller holds, in the order in which the start takes it. The teardown
 * goes the other way, one step each.
 */
enum DesignwareResourceStep {
    DESIGNWARE_RESOURCES_NONE = 0,
    // DevicePrepare was called. It may have failed half way, which DeviceStop undoes.
    DESIGNWARE_RESOURCES_PREPARED,
    // BAR0 is mapped.
    DESIGNWARE_RESOURCES_MAPPED,
    // The interrupt is set up, perhaps in part.
    DESIGNWARE_RESOURCES_INTERRUPT,
    // deviced knows the device as an I2C controller.
    DESIGNWARE_RESOURCES_CONTROLLER_KIND
};

/**
 * @brief One controller. Header is keyed by DeviceId. Device is the description from
 * deviced, which the controller frees. Contract is its record in the I2C library.
 * Activities counts the start job and the jobs that wait for it. Changed is signaled
 * whenever State, Run or Activities changes. Logged holds one bit for each
 * DesignwareResult and the DESIGNWARE_LOGGED_* bits below, for lines that are logged once.
 */
typedef struct DesignwareController {
    element_t                      Header;
    uuid_t                         DeviceId;
    char                           Name[DESIGNWARE_NAME_LENGTH];
    BusDevice_t*                   Device;
    enum DesignwareControllerState State;
    enum DesignwareResourceStep    Resources;
    uint32_t                       Activities;
    uint32_t                       Logged;
    DeviceIo_t                     Registers;
    DesignwareEngine_t             Engine;
    DesignwareInterrupt_t          Interrupt;
    DesignwareRun_t                Run;
    I2CController_t                Contract;
    struct usched_cnd              Changed;
} DesignwareController_t;

// Bits of DesignwareController_t.Logged, past those of DesignwareResult.
#define DESIGNWARE_LOGGED_CLOCK   0x00010000U
#define DESIGNWARE_LOGGED_WAIT    0x00020000U
#define DESIGNWARE_LOGGED_REFUSED 0x00040000U

/**
 * @brief Set up the module lock. Call once, before anything else.
 */
__EXTERN void
DesignwareControllersInitialize(void);

/**
 * @brief Start a controller for a PCI function: prepare it, map BAR0, set up the core and
 * the interrupt, and tell deviced that the function works as an I2C controller. A step that
 * fails logs one line, and the controller is taken down again.
 *
 * @param device Description of the function. Belongs to the driver afterwards.
 */
__EXTERN void
DesignwareControllerRegister(
    _In_ BusDevice_t* device);

/**
 * @brief Stop every controller, for the unload of the module. A running transfer is aborted
 * and answered with OS_ECANCELLED. A controller that can't be taken down stays listed, and
 * the step that failed is logged.
 */
__EXTERN void
DesignwareControllersReleaseAll(void);

/**
 * @brief Handle an event of the module's I/O set, if it belongs to the interrupt of a
 * controller.
 *
 * @return OS_EOK, or OS_ENOENT when the descriptor is not one of this driver.
 */
__EXTERN oserr_t
DesignwareControllersHandleEvent(
    _In_ int descriptor);

/**
 * @brief Wait until the start of a controller is over, at most a few seconds. deviced asks
 * for the protocols of a device while its start still runs.
 *
 * @return true when the controller serves transfers.
 */
__EXTERN bool
DesignwareControllerWaitReady(
    _In_ uuid_t deviceId);

/**
 * @brief Free a device description that from_sys_device made.
 */
__EXTERN void
DesignwareFreeDevice(
    _In_ BusDevice_t* device);

#endif //!__DESIGNWARE_I2C_H__
