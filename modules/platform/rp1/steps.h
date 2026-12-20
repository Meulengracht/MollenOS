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
 * Register steps (steps.c). A step is one read-modify-write of one 32-bit
 * register: the bits in Clear are cleared, the bits in Set are set, and the
 * value read before the write is saved. A register can appear in more than
 * one step. Restoring writes the saved values back in reverse order, so every
 * register ends with the value it had before the first step.
 *
 * The clock block uses them to start a clock and to put it back. The same
 * work will serve the pins of the GPIO block.
 */

#ifndef __RP1_STEPS_H__
#define __RP1_STEPS_H__

#include <ddk/io.h>
#include <os/osdefs.h>

/**
 * @brief One read-modify-write of a register.
 * Io is the acquired register range and Offset the register inside it. The
 * step owns the bits in Clear and Set: it clears those in Clear, then sets
 * those in Set. Only owned bits are checked after a write, because other bits
 * can be read-only status that changes with the write (bit 28 of a clock
 * CTRL register). Original holds the value read just before the write, and is
 * valid once the step is counted as changed.
 */
typedef struct Rp1RegisterStep {
    DeviceIo_t* Io;
    uint32_t    Offset;
    uint32_t    Clear;
    uint32_t    Set;
    uint32_t    Original;
} Rp1RegisterStep_t;

/**
 * @brief Run steps in order. Each step is counted in changed before its
 * write, because a write can land and still fail its readback.
 *
 * @param steps Planned steps with Io, Offset, Clear and Set filled in.
 * @param count Number of steps.
 * @param changed Must be zero on entry. Receives the number of steps from
 *                the start that may need restoring.
 * @return OS_EOK, or the error of the step that failed. The caller restores.
 */
__EXTERN oserr_t
Rp1StepsApply(
    _InOut_ Rp1RegisterStep_t* steps,
    _In_    uint32_t           count,
    _InOut_ uint32_t*          changed);

/**
 * @brief Write the saved values back in reverse order.
 *
 * @param steps The steps given to Rp1StepsApply.
 * @param changed The count Rp1StepsApply left. Zero when this returns OS_EOK.
 *                On failure it names the steps that are still to restore, so
 *                a later call continues from there.
 * @return OS_EOK, or the error of the write that failed.
 */
__EXTERN oserr_t
Rp1StepsRestore(
    _InOut_ Rp1RegisterStep_t* steps,
    _InOut_ uint32_t*          changed);

#endif //!__RP1_STEPS_H__
