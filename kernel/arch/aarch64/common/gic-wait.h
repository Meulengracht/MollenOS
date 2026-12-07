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
 * Time limit for polling GIC registers (GICv3 and ITS)
 * The GIC is set up before the system timer runs, so a poll cannot use the
 * scheduler or the timer code for its time limit. These functions measure
 * one second with the CPU's physical counter (CNTPCT_EL0) instead. The
 * counter runs before the GIC is set up and keeps counting with IRQs masked.
 */

#ifndef __VALI_ARM64_GIC_WAIT_H__
#define __VALI_ARM64_GIC_WAIT_H__

#include <os/osdefs.h>

/**
 * @brief One poll with a time limit of one second.
 *
 * Start:     Counter value when the poll started.
 * Frequency: Counter ticks per second (CNTFRQ_EL0), which is also the
 *            length of the time limit in ticks.
 */
struct Arm64GicWait {
    uint64_t Start;
    uint64_t Frequency;
};

/**
 * @brief Start the time limit of a poll.
 *
 * Can be called on any CPU, with interrupts on or off.
 *
 * @param wait Receives the start of the poll.
 * @return OS_EOK on success. OS_ENOTSUPPORTED if firmware did not set the
 *         counter frequency, as the time limit cannot be measured then.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicWaitStart(
    _Out_ struct Arm64GicWait* wait);

/**
 * @brief Tell whether one second has passed since Arm64GicWaitStart.
 *
 * When the time is not up, the CPU is paused briefly (the YIELD
 * instruction) before this returns, so the caller can read its register
 * again right away. The check works when the counter wraps.
 *
 * @param wait A poll started with Arm64GicWaitStart.
 * @return True when the time is up, false otherwise.
 */
KERNELAPI bool KERNELABI
Arm64GicWaitExpired(
    _In_ const struct Arm64GicWait* wait);

#endif //!__VALI_ARM64_GIC_WAIT_H__
