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
 * A gate in front of a shared object.
 *
 * Threads enter the gate before they use the object and leave it when they are
 * done. The thread that shuts the object down closes the gate and waits until
 * nobody is inside. From then on no thread can get in, so the object can be
 * freed.
 *
 * Entering and closing are single steps on one atomic value: a count of the
 * threads inside, plus one bit that says the gate is closed. A thread that
 * enters is therefore either counted when the shutdown looks, or it sees the
 * closed bit and stays out. There is no moment in between.
 *
 * netd has two gates: the receive gate of the bridge and the submit gate of
 * the stack. docs/threading.md describes how they fit into a shutdown.
 */

#ifndef __NETD_UTIL_GATE_H__
#define __NETD_UTIL_GATE_H__

#include <os/osdefs.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

// The top bit says the gate is closed. The other bits count the threads inside.
#define NET_GATE_CLOSED 0x80000000u

typedef struct NetGate {
    atomic_uint_least32_t State;
} NetGate_t;

/**
 * @brief Sets up an open gate with nobody inside.
 */
static inline void
NetGateInit(
    _Out_ NetGate_t* gate)
{
    atomic_init(&gate->State, 0);
}

/**
 * @brief Enters the gate.
 *
 * @return true if the caller is inside and must call NetGateLeave. false if
 *         the gate is closed, in which case the caller must not touch what the
 *         gate protects.
 */
static inline bool
NetGateEnter(
    _In_ NetGate_t* gate)
{
    if ((atomic_fetch_add(&gate->State, 1) & NET_GATE_CLOSED) != 0) {
        atomic_fetch_sub(&gate->State, 1);
        return false;
    }
    return true;
}

/**
 * @brief Leaves the gate. This must be the last access of the caller to what
 * the gate protects, since the object may be freed as soon as the gate is
 * closed and empty.
 */
static inline void
NetGateLeave(
    _In_ NetGate_t* gate)
{
    atomic_fetch_sub_explicit(&gate->State, 1, memory_order_release);
}

/**
 * @brief Closes the gate. Threads that are inside stay inside until they
 * leave. Closing a closed gate changes nothing, and a gate is never opened
 * again.
 */
static inline void
NetGateClose(
    _In_ NetGate_t* gate)
{
    atomic_fetch_or(&gate->State, NET_GATE_CLOSED);
}

/**
 * @return true once the gate has been closed. A closed gate stays closed.
 */
static inline bool
NetGateIsClosed(
    _In_ NetGate_t* gate)
{
    return (atomic_load(&gate->State) & NET_GATE_CLOSED) != 0;
}

/**
 * @return true if no thread is inside the gate right now. Only a closed gate
 *         stays that way.
 */
static inline bool
NetGateIsEmpty(
    _In_ NetGate_t* gate)
{
    return (atomic_load_explicit(&gate->State, memory_order_acquire) & ~NET_GATE_CLOSED) == 0;
}

/**
 * @return true if the gate is closed and nobody is inside, so no thread uses
 *         the protected object and none can start to.
 */
static inline bool
NetGateIsDrained(
    _In_ NetGate_t* gate)
{
    return atomic_load_explicit(&gate->State, memory_order_acquire) == NET_GATE_CLOSED;
}

#endif //!__NETD_UTIL_GATE_H__
