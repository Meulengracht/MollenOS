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
 * cannot drive a PHY reset GPIO, so a MAC whose firmware node names one is
 * refused. Its PHY could otherwise stay in reset. Every other device passes.
 *
 * @param entry Device that is about to be prepared. The caller must hold Bus->Lock.
 * @return OS_EOK, OS_ENOTSUPPORTED for a MAC with a PHY reset GPIO, or the
 *         error of decoding the MAC's firmware description.
 */
__EXTERN oserr_t
PlatformEthernetCheckPrepare(
    _In_ const struct PlatformEntry* entry);

/**
 * @brief Validate a prepared MAC's PHY reset request.
 *
 * @param entry Prepared native MAC. The caller must hold Bus->Lock.
 * @param principal Verified process that prepared the device.
 * @param buffer Reserved uint32_t, which must be zero.
 * @param length Exact buffer size.
 * @return OS_EOK for a MAC without a reset GPIO, otherwise a support or state error.
 */
__EXTERN oserr_t
PlatformEthernetReset(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length);

#endif //!__DEVICED_PLATFORM_REQUESTS_ETHERNET_H__
