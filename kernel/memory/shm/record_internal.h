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
 * Internal definition of SHMRecord and its state enum, kept private to
 * kernel/memory/shm/record.c and host tests that construct records directly.
 */

#ifndef __SHM_RECORD_INTERNAL_H__
#define __SHM_RECORD_INTERNAL_H__

#include <shm/record.h>
#include <stdatomic.h>

/**
 * @brief Serializes system calls on one SHMRecord.
 *
 * Only one caller moves a record from Idle to Updating at a time, so concurrent
 * syscalls on the same handle fail fast with OS_EBUSY instead of racing.
 */
enum SHMRecordState {
    // No system call or teardown holds the record right now.
    SHMRecordIdle,
    // Setup, teardown, or an active system call holds the record exclusively.
    SHMRecordUpdating,
    // The handle has been removed and can no longer be looked up.
    SHMRecordClosed
};

/**
 * @brief Wraps a CPU access session, DMA context, or DMA mapping in a kernel handle.
 *
 * The kernel handle table controls which process can look up this record and
 * when it gets freed. State makes sure only one system call touches the record
 * at a time, returning OS_EBUSY right away when another call is already running
 * on it. PendingOperation points to any mid-flight wait or region call so
 * process-exit cleanup can cancel or finish it before running Cleanup.
 */
struct SHMRecord {
    uuid_t                       Handle;
    _Atomic(enum SHMRecordState) State;
    const SHMRecordOps_t*        Ops;
    void*                        Object;
    void*                        PendingOperation;
};

#endif //!__SHM_RECORD_INTERNAL_H__
