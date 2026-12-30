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
 * Internal bus handler interface used by kernel/interrupts/core and
 * kernel/interrupts/group.
 */

#ifndef __VALI_INTERRUPTS_BUS_HANDLER_INTERNAL_H__
#define __VALI_INTERRUPTS_BUS_HANDLER_INTERNAL_H__

#include <os/types/interrupt.h>

struct InterruptBusHandler;

/**
 * @brief Release every bus handler that a process created, after it ended.
 * Only InterruptReleaseProcess calls this, after it has detached the bus handlers
 * from every group. Each bus handler loses its kernel mappings, and its record is
 * freed. A bus handler that a group still references (a detach that could not
 * change the reservation) keeps its record without mappings. That group is
 * disabled and refuses enable, so the bus handler is never called again. Each
 * failure is logged with the handle.
 *
 * @param process     Process context ID (MSContextSecurity_t GlobalHandleID).
 * @param releasedOut Receives the number of bus handlers released.
 * @param failedOut   Receives the number of bus handlers that could not be released.
 */
void
InterruptBusHandlerReleaseProcess(
    _In_  uuid_t        process,
    _Out_ unsigned int* releasedOut,
    _Out_ unsigned int* failedOut);

/**
 * @brief Take a reference to a ready bus handler for the current bus process.
 *
 * @param handle     Nonzero bus handler handle created by the calling process.
 * @param handlerOut Receives the bus handler. Call InterruptBusHandlerPut
 *                   after the group's vector has stopped using it.
 * @return OS_EOK, OS_EPERMISSIONS, OS_ENOENT or OS_EBUSY.
 */
oserr_t
InterruptBusHandlerAcquire(
    _In_  uuid_t                       handle,
    _Out_ struct InterruptBusHandler** handlerOut);

/**
 * @brief Drop a group's reference after its device handler and bus handler have finished.
 *
 * @param handler Referenced bus handler, or NULL if none is used.
 */
void
InterruptBusHandlerPut(
    _In_Opt_ struct InterruptBusHandler* handler);

/**
 * @brief Run the bus handler after the device handler and before dispatch returns.
 *
 * The group must hold a reference. Call between InterruptReadEnter and
 * InterruptReadExit so unbinding waits for the bus handler to finish.
 *
 * @param handler Bus handler referenced by the group, or NULL if none is used.
 * @param table   Fast interrupt function table passed to the bus handler.
 */
void
InterruptBusHandlerInvoke(
    _In_Opt_ struct InterruptBusHandler* handler,
    _In_     InterruptFunctionTable_t*   table);

#endif //!__VALI_INTERRUPTS_BUS_HANDLER_INTERNAL_H__
