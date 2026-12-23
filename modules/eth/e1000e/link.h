/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * PHY setup, link reads and link changes. The link comes from the MAC's STATUS
 * register, which follows what the PHY negotiated. One read tells everything,
 * where a read through the PHY would take several slow MDIO transactions.
 */

#ifndef __E1000E_LINK_H__
#define __E1000E_LINK_H__

#include <os/osdefs.h>
#include <stdint.h>

#include "../common/netadapter.h"

DECL_STRUCT(E1000eController);

// Time between two link reads, and the longer time once the card has stopped
// answering.
#define E1000E_LINK_POLL_INTERVAL_MS      1000U
#define E1000E_LINK_POLL_LOST_INTERVAL_MS 10000U

enum E1000eLinkState {
    // The link has not been read yet.
    E1000E_LINK_UNREAD,
    // The last read gave a link, up or down.
    E1000E_LINK_KNOWN,
    // The card did not answer the last read.
    E1000E_LINK_LOST
};

/**
 * @brief What the last link read found, protected by the adapter lock.
 * Current is the link that was last reported. It is only valid with
 * E1000E_LINK_KNOWN. NextPoll is the monotonic time in milliseconds
 * (DDKGetTimeMs) of the next read.
 */
typedef struct E1000eLink {
    enum E1000eLinkState State;
    struct PhyLink       Current;
    uint64_t             NextPoll;
} E1000eLink_t;

/**
 * @brief Find the PHY over MDIO, set what it advertises and start the
 * negotiation of a link. The MDIO port is part of the MAC, so the MAC must have
 * been reset and set up. The call can be repeated.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK once the negotiation has started, OS_ENOENT if no PHY answers at
 *         the address of the family, or the error of the PHY setup.
 */
__EXTERN oserr_t
E1000eLinkStartPhy(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Forget the last link, because a reset has undone what the family did for
 * it. The next pass reads the link again, runs the family's step for it and logs
 * it. Nothing changes for a card that has stopped answering.
 * @param controller State protected by the adapter lock.
 */
__EXTERN void
E1000eLinkForget(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Read the link from the STATUS register.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @param link Receives the link. All zero when the link is down or the read
 *             fails.
 * @return OS_EOK, or OS_EDEVFAULT when the register reads as all ones, which
 *         means the card is gone or its window is no longer decoded.
 */
__EXTERN oserr_t
E1000eLinkRead(
    _In_  E1000eController_t* controller,
    _Out_ struct PhyLink*     link);

/**
 * @brief Read the link, and handle and log a change. The first read is always
 * logged. A change runs the family's step for it before it is logged. If the
 * step fails, the change is handled again on the next call. This is the
 * ReadLink operation of the common adapter code, which reports the link to
 * the client and faults the session when this fails.
 * @param device Adapter protected by the adapter lock.
 * @param link Receives the link. Only valid on success.
 * @return OS_EOK, OS_EDEVFAULT when the card does not answer, or the error of
 *         the family's step.
 */
__EXTERN oserr_t
E1000eLinkUpdate(
    _In_  EthernetDevice_t* device,
    _Out_ struct PhyLink*   link);

/**
 * @brief Check whether the last link read found a link.
 * @param controller State protected by the adapter lock.
 * @return true for a link that is up, false for one that is down or not known.
 */
__EXTERN bool
E1000eLinkIsUp(
    _In_ const E1000eController_t* controller);

/**
 * @brief Say how long to wait before the next link read.
 * @param controller State protected by the adapter lock.
 * @return E1000E_LINK_POLL_LOST_INTERVAL_MS once the card has stopped
 *         answering, else E1000E_LINK_POLL_INTERVAL_MS.
 */
__EXTERN uint32_t
E1000eLinkPollInterval(
    _In_ const E1000eController_t* controller);

#endif //!__E1000E_LINK_H__
