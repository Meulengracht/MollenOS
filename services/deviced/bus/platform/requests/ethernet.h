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
 * Ethernet MAC rules of the platform bus.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_ETHERNET_H__
#define __DEVICED_PLATFORM_REQUESTS_ETHERNET_H__

#include <bus/platform/records.h>

/**
 * @brief Check that the bus can bring up a device before it is prepared.
 * Only the native GENET MAC ("brcm,bcm2711-genet-v5") is checked. The bus
 * does not hold a MAC back until the GPIO controller of its PHY reset line
 * works, so a MAC whose firmware node names such a line is refused. Its PHY
 * could otherwise stay in reset. Every other device passes.
 *
 * @param entry Device that is about to be prepared.
 * @return OS_EOK, OS_ENOTSUPPORTED for a MAC with a PHY reset GPIO, or the
 *         error of decoding the MAC's firmware description.
 */
__EXTERN oserr_t
PlatformEthernetCheckPrepare(
    _In_ const struct PlatformEntry* entry);

#endif //!__DEVICED_PLATFORM_REQUESTS_ETHERNET_H__
