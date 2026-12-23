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
 *
 * The query for the configuration of an interface. The interface table and the
 * DHCP leases belong to the stack worker, so another job cannot read them. It
 * submits a command that copies them into a request, and waits.
 *
 * Exactly one side frees a request. g_queryLock protects its state, which
 * decides who that is:
 *
 *   PENDING    the worker has not answered yet
 *   DONE       the worker has answered, and the waiting job frees the request
 *   ABANDONED  the waiting job gave up, and the worker frees the request
 *
 * NetCoreSubmit promises that every accepted command runs, also during a
 * shutdown. An abandoned request is therefore always freed.
 */

#include "runtime-private.h"
#include <ddk/utils.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <time.h>

// How long a query waits for the worker. A worker that needs this long has
// stopped serving the network, so the caller gets an error and not a hang.
#ifndef __QUERY_TIMEOUT_MICROSECONDS
#define __QUERY_TIMEOUT_MICROSECONDS 5000000ULL
#endif

enum __QueryState {
    __QUERY_PENDING = 0,
    __QUERY_DONE,
    __QUERY_ABANDONED
};

/**
 * @brief One query. The worker writes Status and Info while the state is
 * PENDING or ABANDONED. The waiting job reads them once the state is DONE.
 */
struct __InterfaceQuery {
    NetworkRuntime_t*      Runtime;
    uint32_t               AfterZone;
    enum __QueryState      State;
    oserr_t                Status;
    NetworkInterfaceInfo_t Info;
};

// The lock and the condition are shared by all queries and always exist. A lock
// inside the request could be freed by the waiting job while the worker is
// still releasing it. All zero is an unlocked plain mutex and a condition
// without waiters.
static struct usched_mtx g_queryLock = { .type = USCHED_MUTEX_PLAIN };
static struct usched_cnd g_queryDone;

// Reads the interface and hands the answer over. This runs on the stack worker
// as the function of a NET_COMMAND_CALL. The lock is only held to change the
// state, never while the values are read.
static oserr_t
__AnswerQuery(
    _In_ NetCore_t* core,
    _In_ void*      context)
{
    struct __InterfaceQuery* query = context;
    enum __QueryState        state;
    oserr_t                  oserr;

    (void)core;
    oserr = NetIfconfigNextInterface(
        query->Runtime->Ifconfig,
        query->AfterZone,
        &query->Info.Interface,
        &query->Info.Config
    );
    query->Info.Time = NetworkRuntimeReadClock(query->Runtime);
    query->Status = oserr;

    // Once the state is DONE and the lock is released, the waiting job may
    // free the request. It is not used after that.
    usched_mtx_lock(&g_queryLock);
    state = query->State;
    if (state == __QUERY_PENDING) {
        query->State = __QUERY_DONE;
        usched_cnd_notify_all(&g_queryDone);
    }
    usched_mtx_unlock(&g_queryLock);

    if (state == __QUERY_ABANDONED) {
        free(query);
    }
    return oserr;
}

// Waits until the worker has answered or the deadline has passed. A query that
// is still pending then is abandoned. Returns the state that was reached.
static enum __QueryState
__WaitForAnswer(
    _In_ struct __InterfaceQuery* query,
    _In_ const struct timespec*   deadline)
{
    enum __QueryState state;

    // The condition is shared, so a wake-up can be meant for another query. The
    // state is also checked after a timeout, as the answer may have come just
    // then.
    usched_mtx_lock(&g_queryLock);
    while (query->State == __QUERY_PENDING) {
        if (usched_cnd_timedwait(&g_queryDone, &g_queryLock, deadline) != 0 &&
            query->State == __QUERY_PENDING) {
            query->State = __QUERY_ABANDONED;
        }
    }
    state = query->State;
    usched_mtx_unlock(&g_queryLock);
    return state;
}

oserr_t
NetworkRuntimeQueryInterface(
    _In_  NetworkRuntime_t*       runtime,
    _In_  uint32_t                afterZone,
    _Out_ NetworkInterfaceInfo_t* infoOut)
{
    NetCommand_t             command = { .Type = NET_COMMAND_CALL };
    struct __InterfaceQuery* query;
    struct timespec          deadline;
    oserr_t                  oserr;

    // The deadline is a time on the monotonic clock, as every wait of usched
    // takes it.
    if (usched_deadline_after_us(__QUERY_TIMEOUT_MICROSECONDS, &deadline) != 0) {
        ERROR("NET-RUNTIME: reading the clock for the query after interface %u failed", afterZone);
        return OS_EUNKNOWN;
    }

    query = calloc(1, sizeof(struct __InterfaceQuery));
    if (query == NULL) {
        ERROR("NET-RUNTIME: failed to allocate the query after interface %u", afterZone);
        return OS_EOOM;
    }
    query->Runtime = runtime;
    query->AfterZone = afterZone;
    query->State = __QUERY_PENDING;

    command.Function = __AnswerQuery;
    command.FunctionContext = query;
    oserr = NetCoreSubmit(runtime->Core, &command);
    if (oserr != OS_EOK) {
        // The worker never sees a refused command, so the request is freed here.
        WARNING("NET-RUNTIME: the stack refused the query after interface %u: %u", afterZone, oserr);
        free(query);
        return oserr;
    }

    if (__WaitForAnswer(query, &deadline) == __QUERY_ABANDONED) {
        // The worker frees the request from here on, so it is not used again.
        WARNING("NET-RUNTIME: gave up the query after interface %u, the stack worker did not answer in %llu ms",
                afterZone, (unsigned long long)(__QUERY_TIMEOUT_MICROSECONDS / 1000));
        return OS_ETIMEOUT;
    }

    oserr = query->Status;
    if (oserr == OS_EOK) {
        *infoOut = query->Info;
    }
    free(query);
    return oserr;
}
