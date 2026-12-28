/**
 * MollenOS
 *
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

#ifndef __VALI_ARCH_IRQSTATE_H__
#define __VALI_ARCH_IRQSTATE_H__

#include <os/osdefs.h>

/**
 * @brief Enables interrupts on the calling CPU. Does nothing if they are enabled
 * already.
 *
 * @return The state from before the call, to pass to ArchIrqStateRestore.
 */
KERNELAPI irqstate_t KERNELABI
ArchIrqStateEnable(void);

/**
 * @brief Disables interrupts on the calling CPU. Does nothing if they are disabled
 * already.
 *
 * @return The state from before the call, to pass to ArchIrqStateRestore.
 */
KERNELAPI irqstate_t KERNELABI
ArchIrqStateDisable(void);

/**
 * @brief Enables or disables interrupts on the calling CPU, as they were when
 * State was saved.
 *
 * @param State Value previously returned by ArchIrqStateDisable, ArchIrqStateEnable,
 *              or ArchIrqStateSave.
 * @return The state from before the call. It can be passed to
 *         ArchIrqStateRestore as well.
 */
KERNELAPI irqstate_t KERNELABI
ArchIrqStateRestore(
    _In_ irqstate_t State);

/**
 * @brief Saves the current interrupt state of the calling CPU without changing it.
 *
 * @return The current state, to pass to ArchIrqStateRestore. It does not tell
 *         the caller whether interrupts are enabled. ArchIrqStateIsDisabled does.
 */
KERNELAPI irqstate_t KERNELABI
ArchIrqStateSave(void);

/**
 * @brief Checks whether interrupts are currently disabled on the calling CPU.
 *
 * @return 1 if interrupts are disabled, or 0 if enabled.
 */
KERNELAPI int KERNELABI
ArchIrqStateIsDisabled(void);

#endif //!__VALI_ARCH_IRQSTATE_H__
