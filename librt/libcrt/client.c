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
 * Reads the messages of the runtime's own client, GetGrachtClient(). Most
 * calls of the C library and libos send their request with this client and
 * then sleep until another job has read the answer.
 */

#include <errno.h>
#include <gracht/client.h>
#include <internal/_utils.h>
#include <os/syslog.h>
#include <os/usched/job.h>

/**
 * Handles one event of the runtime's client: reads one message, if there is
 * one, and wakes the job that waits for it. Must be called from a job that
 * waits for the client in an ioset. It never waits for a message.
 */
void
__crt_client_read_message(void)
{
    if (gracht_client_wait_message(GetGrachtClient(), NULL, 0) == 0) {
        return;
    }

    if (errno == EBUSY) {
        // Another job waits for its answer without GRACHT_AWAIT_ASYNC. It reads
        // the client itself, and keeps the client locked while it sleeps. The
        // program has one execution unit, so that job can only go on when this
        // one gives the unit away. ioset_wait does not do that here. The set is
        // level-triggered and returns at once while the message is unread.
        usched_job_yield();
    } else if (errno == ENOMEM) {
        // Every receive buffer of the client holds an answer that its job has not
        // read yet, so the next message stays unread. Those jobs are ready to run
        // and free the buffers, but they also need the execution unit. This is
        // no error, and the message is read at a later event.
        usched_job_yield();
    } else if (errno != ENODATA && errno != ENOENT) {
        // ENODATA means that the other job has read the message already. ENOENT
        // is the answer to a request that the program gave up, which is dropped.
        // Any other error is a broken message, or a client that failed.
        ERROR("__crt_client_read_message failed to read a message: errno %i", errno);
    }
}
