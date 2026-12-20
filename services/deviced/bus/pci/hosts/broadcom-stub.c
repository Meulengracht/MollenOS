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
 * Stub for Broadcom PCI host creation in builds without Raspberry Pi support.
 */

#include <ddk/utils.h>
#include <bus/pci/hosts/broadcom/bcm.h>

oserr_t
BcmPciHostCreate(
    _In_  const struct FdtPciHost* firmware,
    _Out_ PciHost_t**              hostOut)
{
    *hostOut = NULL;
    WARNING("BcmPciHostCreate: Broadcom PCI host support is disabled in this build (node %u, domain %u)",
            firmware->NodeOffset, firmware->Segment);
    return OS_ENOTSUPPORTED;
}
