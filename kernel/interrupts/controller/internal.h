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
 * Private definitions shared only among files in kernel/interrupts/controller/.
 */

#ifndef __VALI_INTERRUPTS_CONTROLLER_PRIVATE_H__
#define __VALI_INTERRUPTS_CONTROLLER_PRIVATE_H__

#include <component/cpu.h>
#include <interrupts/controller.h>
#include <interrupts_controller/controller.h>
#include <spinlock.h>

extern Spinlock_t                   g_controllerLock;
extern SystemInterruptController_t* g_interruptControllers;

/**
 * @brief Returns nonzero when the calling CPU is currently executing inside an
 * interrupt handler. Avoids depending on kernel/interrupts/core.
 */
static inline int
__ControllerInInterruptContext(void)
{
    return (CpuCoreState(CpuCoreCurrent()) & CpuStateInterruptActive) != 0;
}

void
__AppendInterruptController(
    _In_ SystemInterruptController_t* controller);

#endif //!__VALI_INTERRUPTS_CONTROLLER_PRIVATE_H__
