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
 * A bus handler is a callback of a bus driver. It runs after the device handler
 * and acknowledges upstream hardware. Each group vector holds a reference while
 * it uses the bus handler. Create, bind and release bus handlers outside
 * interrupt handlers.
 */

#ifndef __INTERRUPTS_BUS_HANDLER_H__
#define __INTERRUPTS_BUS_HANDLER_H__

#include <os/types/interrupt.h>

/**
 * @brief Create an empty bus handler for the current process.
 *
 * @param handleOut Receives the bus handler handle.
 * @return OS_EOK on success, or an allocation error.
 */
KERNELAPI oserr_t KERNELABI
InterruptBusHandlerCreate(
    _Out_ uuid_t* handleOut);

/**
 * @brief Map the function of a bus handler and its resources.
 *
 * @param handle    Empty bus handler created by the calling process.
 * @param resources Function and resources in the bus process. The function must
 *                  follow the fast interrupt handler rules. It can only use mapped
 *                  resources and the supplied function table.
 * @return OS_EOK on success. If binding fails, call InterruptBusHandlerRelease
 *         before discarding the handle. Keep the handle if cleanup needs a retry.
 */
KERNELAPI oserr_t KERNELABI
InterruptBusHandlerBind(
    _In_ uuid_t                    handle,
    _In_ InterruptResourceTable_t* resources);

/**
 * @brief Release a bus handler that no group is using.
 *
 * @param handle Bus handler created by the calling process.
 * @return OS_EBUSY while a group is using it, OS_ENOENT if it does not exist,
 *         or a cleanup status. Keep the handle and retry if cleanup fails.
 */
KERNELAPI oserr_t KERNELABI
InterruptBusHandlerRelease(
    _In_ uuid_t handle);

#endif //!__INTERRUPTS_BUS_HANDLER_H__
