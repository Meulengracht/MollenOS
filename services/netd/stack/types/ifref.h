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
 * The small interface values that other layers carry: references to a logical
 * interface and to its adapter binding.
 *
 * These are plain values. They can be stored, copied and compared without the
 * interface table, which is why the packet code can carry them without knowing
 * anything else about interfaces. The table that issues and checks the
 * references is in tables/interface.h. The hardware address size and the link
 * framing are in linkdefs.h. This header includes nothing else from netd.
 */

#ifndef __NETD_TYPES_IFREF_H__
#define __NETD_TYPES_IFREF_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Identifies one logical interface. A logical interface is the host's
 * view of a network interface: its administrative state, and later its
 * addresses and routes. It survives driver replacement and is removed by an
 * explicit command or physical device removal.
 */
typedef struct NetInterfaceRef {
    uint32_t Slot;
    // Makes the reference stale when the interface is removed, so a queued
    // route can never be matched against a later interface that reuses the
    // same slot. Zero is invalid.
    uint64_t Generation;
} NetInterfaceRef_t;

/**
 * @return true if the reference has a generation. It may still be stale,
 *         which only a lookup in its table can tell.
 */
static inline bool
NetInterfaceRefIsValid(
    _In_ const NetInterfaceRef_t* ref)
{
    return ref->Generation != 0;
}

/**
 * @return true if both references name the same logical interface. The slot
 *         and the generation must both match, so a reference to a removed
 *         interface never equals one to the interface that reuses its slot.
 */
static inline bool
NetInterfaceRefEquals(
    _In_ const NetInterfaceRef_t* a,
    _In_ const NetInterfaceRef_t* b)
{
    return a->Slot == b->Slot && a->Generation == b->Generation;
}

/**
 * @brief Identifies one attachment of an adapter instance to a logical
 * interface. Every attach and every detach gives the interface a new binding
 * generation, so a frame, a packet or a transmit slot that was prepared for one
 * binding never reaches the adapter of the next. Anything that touches an
 * adapter keeps a binding reference, and anything that is configuration keeps
 * an interface reference.
 */
typedef struct NetBindingRef {
    NetInterfaceRef_t Interface;
    uint64_t          Generation;
} NetBindingRef_t;

#endif //!__NETD_TYPES_IFREF_H__
