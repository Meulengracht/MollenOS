/**
 * MollenOS
 *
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
 */

#ifndef __RP1_ETHERNET_H__
#define __RP1_ETHERNET_H__

#include <os/osdefs.h>

// Forward declarations
struct Rp1Child;

/**
 * @brief Check whether the firmware compatible list identifies RP1's GEM MAC.
 *
 * @param child RP1 inventory entry with a validated compatible list.
 * @return Nonzero for GEM.
 */
int
Rp1EthernetIsDevice(
    _In_ const struct Rp1Child* child);

/**
 * @brief Check the firmware description of the MAC before it is prepared.
 * The MAC must name the four C0 clocks, by name, order and ID, all from one
 * clock controller. Its PHY reset line, when it has one, must be active-low
 * GPIO32 of the RP1 GPIO block. Changes nothing.
 *
 * @param child GEM child whose dependency plan decoded. The caller holds the
 *              bus lock.
 * @return OS_EOK, or the error that DevicePrepare fails with.
 */
oserr_t
Rp1EthernetCheckPrepare(
    _In_ const struct Rp1Child* child);

/**
 * @brief Pulse the PHY reset line of a prepared MAC. The first pulse saves
 * the pad and control register of the line, and Rp1EthernetResetRelease
 * writes them back. A MAC without a reset line has nothing to pulse. A pulse
 * that fails leaves the PHY in an unknown state: Rp1EthernetResetFailed
 * reports it until the line is released.
 *
 * @param child Prepared GEM child. The caller holds the bus lock.
 * @return OS_EOK, or a mapping, register or timer error.
 */
oserr_t
Rp1EthernetResetPhy(
    _InOut_ struct Rp1Child* child);

/**
 * @brief Tell whether the last PHY reset pulse of a child failed. Such a MAC
 * must not get DMA or interrupts until its driver has prepared it again.
 *
 * @param child Inventory entry. The caller holds the bus lock.
 * @return Nonzero after a failed pulse, until the line is released.
 */
int
Rp1EthernetResetFailed(
    _In_ const struct Rp1Child* child);

/**
 * @brief Write the saved registers of the PHY reset line back and release
 * their mappings. Nothing happens for a child whose line was never pulsed.
 * The caller has stopped the MAC and released its clocks.
 *
 * @param child GEM child, with the bus lock held.
 * @return OS_EOK or a cleanup error. Keep the child and retry on error.
 */
oserr_t
Rp1EthernetResetRelease(
    _InOut_ struct Rp1Child* child);

#endif //!__RP1_ETHERNET_H__
