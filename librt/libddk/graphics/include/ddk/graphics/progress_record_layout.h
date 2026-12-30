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
 * The progress record of a graphics session, as a reader sees it. The
 * graphics service (modules/graphics/common) makes one record for each
 * session that imports a buffer (import_buffer in graphics.gr). A reader
 * gets a read-only grant token for it with open_progress, attaches the
 * token and maps the record. The record is plain shared memory between two
 * drivers, not a wire type, so it is described here and not in a contract.
 */

#ifndef __DDK_GRAPHICS_PROGRESS_RECORD_LAYOUT_H__
#define __DDK_GRAPHICS_PROGRESS_RECORD_LAYOUT_H__

#include <os/osdefs.h>
#include <stdatomic.h>
#include <stddef.h>

// The layout version that Version holds.
#define GRAPHICS_PROGRESS_RECORD_VERSION 1U

/**
 * The state of the session that a progress record follows.
 * Open: The session takes jobs.
 * Closed: The session closed after every one of its jobs ended. The values
 *         do not change any more.
 * Stopped: The graphics service stopped. Jobs that were pending may never
 *          end, so a reader must not wait for them.
 */
enum GraphicsProgressState {
    GraphicsProgressOpen = 1,
    GraphicsProgressClosed = 2,
    GraphicsProgressStopped = 3
};

/**
 * The progress record of one graphics session. Only the graphics service
 * writes it. The token a reader gets allows reading only.
 *
 * Version: GRAPHICS_PROGRESS_RECORD_VERSION. Set before the first token is
 *          handed out and never changed.
 * Changes: Grows by one after each change of State, AcceptedThrough or
 *          EndedThrough. It is 32 bits wide, so a futex can wait on it (see
 *          "Waiting" below). It wraps around after 2^32 changes.
 * State: A value of enum GraphicsProgressState.
 * Reserved: Zero.
 * SessionGeneration: The generation of the session that the record follows.
 *                    open_progress returns the same value. Never changed.
 * AcceptedThrough: The request ID of the newest job the session accepted, or
 *                  zero before the first one. The service stores it before it
 *                  answers the submit of that job.
 * EndedThrough: No job of the session with a request ID at or below this
 *               value is pending. It is the request ID just below the lowest
 *               pending job, or AcceptedThrough when no job is pending. A
 *               failed job has ended too. The value only grows. wait_jobs in
 *               graphics.gr answers EOK for a request ID exactly when it is
 *               at or below this value.
 *
 * Order: the service stores a value with release order and then increments
 * Changes with release order. A reader loads Changes with acquire order and
 * then the values. When the service stores both values in one change, it
 * stores AcceptedThrough first. A reader that loads them at another moment
 * than the service stores them may see EndedThrough above the
 * AcceptedThrough it loaded earlier. That only tells it that more jobs ended.
 *
 * Waiting: after a change in which EndedThrough or State moved, the service
 * wakes every futex waiter on Changes, once Changes is stored. A change of
 * AcceptedThrough alone is counted and wakes nobody. The futex is shared
 * (no FUTEX_FLAG_PRIVATE), which the kernel finds by the physical address of
 * the page, so a reader waits on its own read-only mapping. A reader waits
 * with the Changes value of the reading it acts on as the expected value, so
 * a change after that reading ends the wait at once. The service cannot see
 * whether anyone waits and always wakes, and a failed wake leaves the reader
 * to find the change at its own deadline.
 *
 * The atomic fields must be lock free on every target that maps the record,
 * because the service and the reader are separate processes. A reader makes
 * no CPU access calls on its view: the service keeps write access open for
 * the whole life of the record.
 */
typedef struct GraphicsProgressRecord {
    uint32_t           Version;
    _Atomic(uint32_t)  Changes;
    _Atomic(uint32_t)  State;
    uint32_t           Reserved;
    uint64_t           SessionGeneration;
    _Atomic(uint64_t)  AcceptedThrough;
    _Atomic(uint64_t)  EndedThrough;
} GraphicsProgressRecord_t;

// The layout is shared between processes, so it must be the same on every
// target, i386 included.
_Static_assert(offsetof(GraphicsProgressRecord_t, Changes) == 4, "Changes must be at byte 4");
_Static_assert(offsetof(GraphicsProgressRecord_t, SessionGeneration) == 16, "SessionGeneration must be at byte 16");
_Static_assert(offsetof(GraphicsProgressRecord_t, AcceptedThrough) == 24, "AcceptedThrough must be at byte 24");
_Static_assert(offsetof(GraphicsProgressRecord_t, EndedThrough) == 32, "EndedThrough must be at byte 32");
_Static_assert(sizeof(GraphicsProgressRecord_t) == 40, "the record must be 40 bytes");

#endif //!__DDK_GRAPHICS_PROGRESS_RECORD_LAYOUT_H__
