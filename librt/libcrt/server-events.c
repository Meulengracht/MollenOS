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
 * Waits for the events of a service or a driver, and hands requests to its
 * Gracht server. The event loops of service.c and module.c use it.
 *
 * The server has a fixed number of receive buffers, and a request keeps one
 * until its handler is done with it. When none is free, the next request stays
 * unread. ioset_wait then returns at once every time, as the set is
 * level-triggered, and the handlers never get to run and free a buffer. The
 * loop must therefore stop listening for requests until a buffer is free. It
 * keeps listening to everything else, such as interrupts.
 */

#include <errno.h>
#include <gracht/server.h>
#include <ioset.h>
#include <os/syslog.h>
#include <os/usched/usched.h>
#include <stdbool.h>
#include <time.h>

/**
 * How long one wait lasts while no receive buffer is free. Nothing wakes the
 * loop when a buffer is freed, so it has to look again after a short time.
 */
#define __PAUSE_WAIT_MICROSECONDS 1000

/**
 * Whether the event loop listens for requests. A program has one server and one
 * event loop, and only that loop uses the state.
 */
enum __ServerState {
    // Requests are read when they arrive. The loop waits without a deadline.
    __SERVER_LISTENING = 0,
    // No receive buffer was free. The next wait leaves requests out and has a
    // deadline.
    __SERVER_PAUSED,
    // The loop listens again after a wait in the pause. The pause goes on if
    // there is still no buffer, and is over once no request is left unread.
    __SERVER_RETRYING
};

static enum __ServerState g_serverState = __SERVER_LISTENING;

// Sets which events of the server's descriptor the set reports. 0 is none.
static int
__SetServerEvents(
        _In_ int          setDescriptor,
        _In_ int          serverDescriptor,
        _In_ unsigned int events)
{
    int status;

    status = ioset_ctrl(
            setDescriptor, IOSET_MOD,
            serverDescriptor,
            &(struct ioset_event) {
                .data.iod = serverDescriptor,
                .events   = events
            }
    );
    if (status) {
        ERROR("__SetServerEvents failed to set events 0x%x of descriptor %i: errno %i",
              events, serverDescriptor, errno);
    }
    return status;
}

static bool
__HasServerEvent(
        _In_ int                       serverDescriptor,
        _In_ const struct ioset_event* events,
        _In_ int                       count)
{
    for (int i = 0; i < count; i++) {
        if (events[i].data.iod == serverDescriptor) {
            return true;
        }
    }
    return false;
}

/**
 * Waits for the next events of the program, like ioset_wait. While no receive
 * buffer is free the wait ends after 1 ms at the latest, and the loop then
 * listens for requests again. Returns the number of events, or -1 when the wait
 * failed or ended without an event.
 */
int
__crt_server_wait(
        _In_  int                 setDescriptor,
        _In_  int                 serverDescriptor,
        _Out_ struct ioset_event* events,
        _In_  int                 maxEvents)
{
    struct timespec until = { 0 };
    int             count;

    if (g_serverState == __SERVER_LISTENING) {
        return ioset_wait(setDescriptor, events, maxEvents, NULL);
    }

    // Without a clock the deadline stays at zero, which has always passed. The
    // wait must never be without a deadline here.
    if (usched_deadline_after_us(__PAUSE_WAIT_MICROSECONDS, &until) != 0) {
        ERROR("__crt_server_wait failed to read the clock: errno %i", errno);
    }

    count = ioset_wait(setDescriptor, events, maxEvents, &until);
    if (count < 0 && errno != ETIME) {
        ERROR("__crt_server_wait failed to wait for events: errno %i", errno);
    }

    if (g_serverState == __SERVER_PAUSED) {
        // These are the events that the server's link listens to (vali_link_setup).
        // The next wait reports the requests that are unread already. If this
        // fails, the loop stays paused and tries again after the next wait.
        if (__SetServerEvents(setDescriptor, serverDescriptor, IOSETIN | IOSETCTL | IOSETLVT) == 0) {
            g_serverState = __SERVER_RETRYING;
        }
    } else if (!__HasServerEvent(serverDescriptor, events, count)) {
        // Every request has been read. Ending the pause only now gives one log
        // line for a long pause, and not one for each buffer that is freed.
        g_serverState = __SERVER_LISTENING;
        WARNING("__crt_server_wait every waiting request has been read, the pause is over");
    }
    return count;
}

/**
 * Hands one event to the Gracht server. If the server has no free receive
 * buffer, the request stays unread and the loop stops listening for requests.
 */
void
__crt_server_handle_event(
        _In_ gracht_server_t*          server,
        _In_ int                       setDescriptor,
        _In_ int                       serverDescriptor,
        _In_ const struct ioset_event* event)
{
    int status;

    status = gracht_server_handle_event(server, event->data.iod, event->events);
    if (status == 0) {
        return;
    }

    // ENOMEM from the descriptor of the requests means that no buffer was free.
    // The server logs its other errors itself.
    if (errno != ENOMEM || event->data.iod != serverDescriptor) {
        return;
    }

    if (__SetServerEvents(setDescriptor, serverDescriptor, 0) != 0) {
        return;
    }

    if (g_serverState == __SERVER_LISTENING) {
        WARNING("__crt_server_handle_event no receive buffer is free, requests wait until a handler ends");
    }
    g_serverState = __SERVER_PAUSED;
}
