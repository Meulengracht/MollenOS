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
 * Register steps of the RP1 clock and pin setup. A step is one
 * read-modify-write of one 32-bit register: the bits in Clear are cleared, the
 * bits in Set are set, and the value read before the write is saved. A
 * register can appear in more than one step. Restoring writes the saved values
 * back in reverse order, so every register ends with the value it had before
 * the first step. For the files in bus/rp1 only.
 */

#ifndef __DEVICED_RP1_STEPS_H__
#define __DEVICED_RP1_STEPS_H__

#include <ddk/io.h>
#include <firmware/boards/rp1.h>

/**
 * @brief One read-modify-write of a register. Io is the mapping the register
 * is reached through. The step owns the bits in Clear and Set: it clears
 * those in Clear, then sets those in Set. Only owned bits are checked after
 * a write, since other bits can be read-only status that the write changes
 * (bit 28 of a clock CTRL register). Original holds the value read just
 * before the write, and is valid once the step has been counted as changed.
 */
struct Rp1RegisterStep {
    DeviceIo_t* Io;
    uint32_t    Offset;
    uint32_t    Clear;
    uint32_t    Set;
    uint32_t    Original;
};

/**
 * @brief Register and map one register range of an RP1 block, such as the
 * clock block. A range that is mapped already only has its length checked,
 * so every user of the block can call this before it touches a register. A
 * registration that could not be mapped is kept in io, and Rp1BlockUnmap or
 * the next call takes it away again.
 *
 * @param io Zeroed slot that receives the mapping, or the slot of an earlier
 *           call.
 * @param mapped Set to nonzero once the range is mapped.
 * @param block Firmware description of the block, or NULL when the tree has
 *              none.
 * @param range Index of the register range of the block.
 * @param minimum Length in bytes that the range must at least have.
 * @return OS_EOK, OS_ENOENT without the block or the range, OS_EINVALPARAMS
 *         for a range that is too short, or a mapping error.
 */
oserr_t
Rp1BlockMap(
    _InOut_ DeviceIo_t*                io,
    _InOut_ int*                       mapped,
    _In_    const struct FdtRp1Device* block,
    _In_    unsigned int               range,
    _In_    uint64_t                   minimum);

/**
 * @brief Release the mapping and the registration that Rp1BlockMap made.
 * Nothing happens for an empty slot.
 *
 * @param io Slot given to Rp1BlockMap.
 * @param mapped The flag given to Rp1BlockMap.
 * @return OS_EOK, or a cleanup error. Keep both and retry on error.
 */
oserr_t
Rp1BlockUnmap(
    _InOut_ DeviceIo_t* io,
    _InOut_ int*        mapped);

/**
 * @brief Run steps in order. Each step is counted in changed before its
 * write, because a failed readback can follow a write that did land.
 *
 * @param steps Planned steps, with Io, Offset, Clear and Set filled in.
 * @param count Number of steps.
 * @param changed Receives the number of steps from the start that may need
 *                restoring. Zero on entry.
 * @return OS_EOK, or the error of the step that failed. The caller restores.
 */
oserr_t
Rp1StepsApply(
    _InOut_ struct Rp1RegisterStep* steps,
    _In_    uint32_t                count,
    _InOut_ uint32_t*               changed);

/**
 * @brief Write the saved values back in reverse order.
 *
 * @param steps The steps given to Rp1StepsApply.
 * @param changed The count Rp1StepsApply left. Zero when this returns OS_EOK.
 *                On failure it names the steps that are still to restore, so
 *                a later call continues from there.
 * @return OS_EOK, or the error of the write that failed.
 */
oserr_t
Rp1StepsRestore(
    _InOut_ struct Rp1RegisterStep* steps,
    _InOut_ uint32_t*               changed);

#endif //!__DEVICED_RP1_STEPS_H__
