/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Shared I2C library: the side of the I2C contract (contracts/i2c.gr) that is
 * the same for every controller. Each driver of an I2C controller links it and
 * keeps only the work on its hardware.
 *
 * The library answers both calls of the contract (i2c-service.c). It turns the
 * arguments into a list of messages and checks them, maps the client's read
 * buffer, lets one call at a time through to the controller, and sends the
 * answer. It also keeps the rules for callers that wait (i2c-controller.c): at
 * most I2C_WAITING_LIMIT calls for one controller, at most
 * I2C_WAITING_PER_CALLER of them from one caller, and at most 4 seconds.
 *
 * A driver does four things:
 * 1. I2CServiceRegister, before deviced learns of the first controller.
 * 2. I2CControllerAdd for each controller that can run transfers. The
 *    I2CController_t is part of the driver's own record.
 * 3. It runs the transfers it gets through its I2CTransferFunction_t.
 * 4. I2CControllerRemove before it gives up what a transfer needs.
 *
 * Locking: one lock of the library protects the list of controllers and every
 * I2CController_t. It is never held while the driver's transfer function runs,
 * and the library calls nothing else of the driver. So a driver may hold a
 * lock of its own when it calls I2CControllerAdd. I2CControllerRemove waits for
 * running transfers, so a driver must not hold a lock then that its transfer
 * function takes.
 */

#ifndef __I2C_CONTROLLER_H__
#define __I2C_CONTROLLER_H__

#include <ctt_i2c_service.h>
#include <ds/list.h>
#include <os/osdefs.h>
#include <os/usched/cond.h>
#include <time.h>

// How many calls may wait for the bus of one controller, and how many of
// them may come from one caller. The call that holds the bus is not one of
// them. See contracts/i2c.gr.
#define I2C_WAITING_LIMIT      8U
#define I2C_WAITING_PER_CALLER 4U

/**
 * @brief One message of a transfer. The library fills everything but Moved.
 * Length is at least 1. Source holds the bytes of a write and Target takes
 * those of a read, the other one is NULL. The driver sets Moved. For a read it
 * is the number of bytes in Target. For a write it is Length when the write
 * went through, the bytes the controller reports it sent when the device
 * refused one of them, and 0 otherwise.
 */
typedef struct I2CMessage {
    uint32_t               Address;
    enum ctt_i2c_direction Direction;
    const uint8_t*         Source;
    uint8_t*               Target;
    uint32_t               Length;
    uint32_t               Moved;
} I2CMessage_t;

/**
 * @brief One transaction on the bus: Count messages in order, joined by
 * repeated STARTs, with one STOP at the end. The first message that fails
 * ends it. Caller is the principal of the process that sent the call, or 0
 * when its message carried no credentials. WriteLength and ReadLength are the
 * sums over the messages of each direction. The driver sets Status, the way the
 * last message it ran has ended, and Completed, the number of messages that ran
 * to their end.
 */
typedef struct I2CTransfer {
    uint64_t            Caller;
    I2CMessage_t        Messages[CTT_I2C_LIMIT_MESSAGES];
    uint32_t            Count;
    uint32_t            WriteLength;
    uint32_t            ReadLength;
    enum ctt_i2c_status Status;
    uint32_t            Completed;
} I2CTransfer_t;

/**
 * @brief Runs one transfer on a controller and waits for its end. The driver
 * gives this function to I2CControllerAdd. The library calls it for one
 * transfer of a controller at a time. Status is SUCCESS, and Completed and
 * every Moved are 0, when it is called.
 *
 * @param context  The context of I2CControllerAdd. Valid until
 *                 I2CControllerRemove has succeeded.
 * @param transfer The messages, already checked against the contract.
 * @return OS_EOK when the transfer ran to its end on the bus, and Status says
 *         how it ended. Any other result goes to the client as it is, so it
 *         must be one that contracts/i2c.gr lists.
 */
typedef oserr_t (*I2CTransferFunction_t)(
    _In_    void*          context,
    _InOut_ I2CTransfer_t* transfer);

/**
 * @brief Where a controller is for the library. Zeroed memory is a controller
 * that was not added.
 */
enum I2CControllerState {
    // The library does not know the controller. Calls get OS_ENOENT.
    I2C_CONTROLLER_REMOVED = 0,
    // Calls are served.
    I2C_CONTROLLER_SERVING,
    // I2CControllerRemove waits for the calls inside the library. New calls
    // get OS_ENOENT, and calls that wait for the bus get OS_ECANCELLED.
    I2C_CONTROLLER_STOPPING
};

/**
 * @brief Whether a call holds the bus of a controller.
 */
enum I2CBusState {
    I2C_BUS_FREE = 0,
    I2C_BUS_BUSY
};

/**
 * @brief What the library keeps for one controller. The driver puts it, zeroed,
 * into its own record, and only the library uses the fields. Header is keyed
 * by DeviceId. Name is the driver's name for the controller in the log. Users
 * counts the calls that wait for the bus or hold it. Waiting counts those that
 * wait, and the first Waiting entries of WaitingCallers hold the caller of each
 * of them, in no order. Changed is signaled whenever State, Bus or Users
 * changes. Logged holds one bit for each line that is logged once.
 */
typedef struct I2CController {
    element_t               Header;
    uuid_t                  DeviceId;
    const char*             Name;
    I2CTransferFunction_t   Transfer;
    void*                   Context;
    enum I2CControllerState State;
    enum I2CBusState        Bus;
    uint32_t                Users;
    uint32_t                Waiting;
    uint64_t                WaitingCallers[I2C_WAITING_LIMIT];
    uint32_t                Logged;
    struct usched_cnd       Changed;
} I2CController_t;

/**
 * @brief Register the I2C contract with the module's IPC server. A later call
 * of the same module does nothing. Two calls must not run at the same time.
 *
 * @param logTag Prefix of the library's log lines, for example "geni-i2c".
 *               Must stay valid while the module runs.
 * @return OS_EOK, or OS_EUNKNOWN when gracht refused the protocol.
 */
__EXTERN oserr_t
I2CServiceRegister(
    _In_ const char* logTag);

/**
 * @brief Serve a controller. Calls that name deviceId can come at once.
 *
 * @param controller Zeroed record, or one that was removed. Must stay valid
 *                   until I2CControllerRemove has succeeded.
 * @param deviceId   Device of the controller. No other controller of the
 *                   module may have it.
 * @param name       Name for the log. Must stay valid as long as controller.
 * @param transfer   Runs a transfer.
 * @param context    Handed to transfer.
 */
__EXTERN void
I2CControllerAdd(
    _InOut_ I2CController_t*      controller,
    _In_    uuid_t                deviceId,
    _In_    const char*           name,
    _In_    I2CTransferFunction_t transfer,
    _In_    void*                 context);

/**
 * @brief Stop serving a controller. New calls are refused, calls that wait for
 * the bus are answered with OS_ECANCELLED, and the function waits until a
 * running transfer has returned. A driver that wants a running transfer to end
 * early tells it so before this call.
 *
 * @param controller Controller to remove. Nothing happens when it was never
 *                   added or is already removed.
 * @param deadline   When to give up (usched_deadline_after_us).
 * @return OS_EOK when no call uses the controller any more. OS_ETIMEOUT when
 *         one still did at the deadline. The controller then stays known and
 *         refuses calls, its record must stay, and a later call goes on.
 */
__EXTERN oserr_t
I2CControllerRemove(
    _InOut_ I2CController_t*       controller,
    _In_    const struct timespec* deadline);

/**
 * @brief Wait for the bus of a controller and run a transfer on it. Used by
 * the handlers of the contract.
 *
 * @param deviceId Device the call names.
 * @param transfer The checked messages, with Caller set.
 * @return The result of the driver, or OS_ENOENT for a controller that is not
 *         served, OS_EBUSY when too many calls wait or the bus stayed busy,
 *         OS_ECANCELLED when the controller stopped while the call waited,
 *         and OS_EUNKNOWN when the monotonic clock can't be read.
 */
__EXTERN oserr_t
I2CControllerRun(
    _In_    uuid_t         deviceId,
    _InOut_ I2CTransfer_t* transfer);

/**
 * @brief Set up the library's lock. I2CServiceRegister calls it once.
 */
__EXTERN void
I2CControllersInitialize(void);

/**
 * @brief The prefix of the library's log lines, set by I2CServiceRegister.
 */
__EXTERN const char*
I2CLogTag(void);

#endif //!__I2C_CONTROLLER_H__
