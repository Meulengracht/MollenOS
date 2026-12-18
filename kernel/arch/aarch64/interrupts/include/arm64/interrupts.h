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
 */

#ifndef __VALI_ARM64_INTERRUPTS_H__
#define __VALI_ARM64_INTERRUPTS_H__

#include <os/context.h>
#include <os/osdefs.h>

/**
 * @brief Prepares the current CPU to receive interrupts from the GIC.
 *
 * Call on each secondary CPU after mapping the GIC registers. Records routing
 * state, initializes the CPU interface, enables the timer PPI configured by
 * firmware, and marks the core ready for inter-processor interrupts.
 *
 * @return OS_EOK when the interface is ready. If this fails, the CPU must not
 *         be marked as online or used as an IPI target.
 */
__EXTERN oserr_t
Arm64InterruptsInitializeCore(void);

/**
 * @brief Handles an IRQ exception entered from the vector table.
 *
 * Acknowledges the highest-priority pending interrupt, dispatches either the
 * scheduling SGI or the shared interrupt dispatcher, and completes handling.
 *
 * @param context Saved register frame of the interrupted thread.
 * @return Context to restore upon return from the exception.
 */
__EXTERN Context_t*
Arm64HandleInterrupt(
    _In_ Context_t* context);

#endif //!__VALI_ARM64_INTERRUPTS_H__
