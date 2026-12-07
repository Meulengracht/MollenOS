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
 *
 * The system shutdown that powerd runs: filed, then deviced, then the power
 * system call. See shutdown.c and docs/system-shutdown-design.md.
 */

#ifndef __POWERD_SHUTDOWN_H__
#define __POWERD_SHUTDOWN_H__

#include <os/osdefs.h>

// Longest time filed has to unmount every filesystem (step 1).
#define POWERD_FILED_LIMIT_MS   60000

// Longest time deviced has to stop every driver (step 2). deviced keeps its
// own limits of 30 s per driver and 120 s for all of them.
#define POWERD_DEVICED_LIMIT_MS 120000

// How often the answer of filed or deviced is checked while waiting.
#define POWERD_POLL_MS          10

/**
 * @brief Where powerd is with a shutdown.
 */
enum PowerShutdownState {
    // No shutdown runs. A request starts one.
    PowerShutdownIdle = 0,
    // A shutdown runs. Another request is refused with OS_EBUSY.
    PowerShutdownRunning
};

/**
 * @brief Set up the state of the shutdown. Call once, before the protocol is
 * registered.
 */
__EXTERN void
PowerShutdownInitialize(void);

/**
 * @brief Run a system shutdown.
 *
 * 1. Ask filed to unmount every filesystem (sys_file shutdown), and wait up
 *    to POWERD_FILED_LIMIT_MS for the answer.
 * 2. Ask deviced to stop every driver (sys_device shutdown), and wait up to
 *    POWERD_DEVICED_LIMIT_MS for the answer.
 * 3. Make the power system call (SystemPower).
 * A step that fails or does not answer in time is logged, and the next step
 * runs anyway, so a stuck service cannot keep the machine on.
 *
 * @param kind The wire value of sys_shutdown_kind: 1 turns the machine off,
 *             2 resets it.
 * @param principal The caller, for the log line.
 * @return Does not return when the shutdown works. OS_EINVALPARAMS for
 *         another kind, OS_EBUSY while a shutdown runs, or the error of the
 *         power system call when the kernel refused it. The state is idle
 *         again then, so a later request runs every step again.
 */
__EXTERN oserr_t
PowerShutdown(
    _In_ unsigned int kind,
    _In_ uint64_t     principal);

#endif //!__POWERD_SHUTDOWN_H__
