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
 * bcm-display module: the futex calls on the Changes word of a progress
 * record (record_futex.c). They use nothing else of the module, so the host
 * test of two processes in testing/graphics builds them with the graphics
 * core.
 */

#ifndef __BCM_DISPLAY_MODULE_RECORD_FUTEX_H__
#define __BCM_DISPLAY_MODULE_RECORD_FUTEX_H__

#include <ddk/graphics/progress_record_layout.h>
#include <os/osdefs.h>
#include <os/types/async.h>

/**
 * @brief Waits until the Changes word of a record no longer holds seen, or
 * until the word is woken, or until the deadline.
 * The kernel compares the word with seen under the futex lock before it
 * queues the wait, so a change stored after seen was read returns at once
 * and its wake is not lost. seen must therefore be the value of the reading
 * the caller acts on, never a new load of the word.
 * @param record The read-only mapping of the record. Only the address of
 *               Changes is used here: the kernel loads the word.
 * @param seen The Changes value of the caller's last reading.
 * @param deadline Absolute time on the monotonic clock, in nanoseconds.
 * @param async The async context of the calling usched job, so the job waits
 *              without blocking its execution unit. NULL blocks the thread.
 * @return OS_EOK when the word was woken, OS_EINTERRUPTED when the word did
 *         not hold seen or the wait was interrupted, OS_ETIMEOUT at the
 *         deadline, or another error of the futex call.
 */
__EXTERN oserr_t
BcmDisplayRecordWait(
    _In_ const GraphicsProgressRecord_t* record,
    _In_ uint32_t                        seen,
    _In_ uint64_t                        deadline,
    _In_ OSAsyncContext_t*               async);

/**
 * @brief Wakes every waiter on the Changes word of a record. A wake needs no
 * write access and does not touch the word.
 * @return OS_EOK when a waiter was woken, OS_ENOENT when none was queued, or
 *         another error of the futex call.
 */
__EXTERN oserr_t
BcmDisplayRecordWake(
    _In_ const GraphicsProgressRecord_t* record);

#endif //!__BCM_DISPLAY_MODULE_RECORD_FUTEX_H__
