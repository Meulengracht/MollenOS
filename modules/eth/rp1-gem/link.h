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
 * Link handling. The PHY (the chip that talks to the cable) reports whether
 * there is a link and at what speed. This file reads that result, tolerates a
 * few failed reads, and sets the GEM to the same speed and duplex mode.
 */

#ifndef __RP1_GEM_LINK_H__
#define __RP1_GEM_LINK_H__

#include "../common/netadapter.h"

DECL_STRUCT(Rp1GemController);

// Time between PHY link reads.
#define RP1_GEM_LINK_POLL_INTERVAL_MS        1000U
// Failed PHY reads in a row that are reported as a down link before the read
// error is passed on. A single MDIO timeout must not close the session.
#define RP1_GEM_LINK_READ_FAILURE_LIMIT      3U
// Time between PHY link reads once the failure limit is reached. Each failed
// read can wait out the full MDIO timeout, so a dead PHY is read less often.
#define RP1_GEM_LINK_POLL_FAILED_INTERVAL_MS 10000U

/**
 * @brief Link state of one controller, protected by the adapter lock.
 * Applied is the link the GEM was last set to. It is all zero (down) after
 * Rp1GemMacInitialize. NextPoll is the monotonic time in milliseconds
 * (DDKGetTimeMs) of the next PHY link read. ReadFailures counts failed PHY
 * link reads in a row. A successful read sets it back to zero.
 */
typedef struct Rp1GemLink {
    struct PhyLink Applied;
    uint64_t       NextPoll;
    uint32_t       ReadFailures;
} Rp1GemLink_t;

/**
 * @brief Set the GEM to the PHY's link. A down link pauses running queues
 * and leaves the mode bits as they are. An up link writes the speed and
 * duplex bits while the transmitter and receiver are off, then resumes
 * started queues. Stopped queues are left stopped.
 * @param controller State with an initialized PHY, protected by the adapter lock.
 * @param link PHY link state.
 * @return OS_EOK, OS_ENOTSUPPORTED for a speed the GEM cannot run,
 *         OS_EDEVFAULT if NCFGR does not read back, or a pause, resume or
 *         register error. Applied is only updated on success.
 */
__EXTERN oserr_t
Rp1GemLinkApply(
    _In_ Rp1GemController_t*   controller,
    _In_ const struct PhyLink* link);

/**
 * @brief Read the PHY link, allowing a few failed reads in a row. While fewer
 * than RP1_GEM_LINK_READ_FAILURE_LIMIT reads in a row have failed, a failed
 * read is logged and reported as a down link with OS_EOK. The GEM is not
 * changed by this function.
 * @param controller State protected by the adapter lock.
 * @param link Receives the link. Zeroed (down) on any failure.
 * @return OS_EOK, or the PHY read error once the limit is reached.
 */
__EXTERN oserr_t
Rp1GemLinkReadPhy(
    _In_  Rp1GemController_t* controller,
    _Out_ struct PhyLink*     link);

/**
 * @brief Read the PHY link state and apply any change to the GEM. A failed
 * read is handled as Rp1GemLinkReadPhy describes, and leaves the GEM as it is.
 * This is the ReadLink operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @param link Receives the PHY link state. Zeroed (down) on any failure.
 * @return OS_EOK, the PHY read error once the failure limit is reached, or the
 *         error from applying the link to the GEM.
 */
__EXTERN oserr_t
Rp1GemLinkRead(
    _In_  EthernetDevice_t* device,
    _Out_ struct PhyLink*   link);

/**
 * @brief Say how long to wait before the next PHY link read.
 * @param controller State protected by the adapter lock.
 * @return RP1_GEM_LINK_POLL_FAILED_INTERVAL_MS once the failure limit is
 *         reached, otherwise RP1_GEM_LINK_POLL_INTERVAL_MS.
 */
__EXTERN uint32_t
Rp1GemLinkPollInterval(
    _In_ const Rp1GemController_t* controller);

#endif //!__RP1_GEM_LINK_H__
