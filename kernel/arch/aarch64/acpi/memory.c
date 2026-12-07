/**
 * Copyright 2017, Philip Meulengracht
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

#include <arch/acpi.h>
#include <debug.h>
#include <memoryspace.h>
#include "../common/private.h"

oserr_t
ArchAcpiGetMappingFlags(
    _In_  uint64_t      physical,
    _In_  size_t        length,
    _Out_ unsigned int* flags)
{
    enum Arm64RangeContent content;
    oserr_t                status;

    // The page tables tell what the range holds. The boot identity window
    // holds all RAM (Arm64GetRangeContent).
    status = Arm64GetRangeContent(physical, length, &content);
    if (status != OS_EOK) {
        ERROR("ArchAcpiGetMappingFlags: checking 0x%llx (0x%llx bytes) failed: %u",
              physical, (uint64_t)length, status);
        return status;
    }

    // The new mapping must use the same cache settings as the kernel uses for
    // the same RAM. The device pool is uncached Normal RAM, while firmware
    // tables are usually in cached (write-back) Normal RAM. One OSL mapping
    // can't be both, so a range that mixes them is refused, as is anything
    // that is not wholly RAM (Arm64RangeNoRam and Arm64RangeOther).
    switch (content) {
        case Arm64RangeCachedRam:
            *flags = 0;
            return OS_EOK;
        case Arm64RangeUncachedRam:
            *flags = MAPPING_NOCACHE;
            return OS_EOK;
        case Arm64RangeNoRam:
        case Arm64RangeOther:
            return OS_ENOTSUPPORTED;
    }

    // Not reached for any value of enum Arm64RangeContent.
    return OS_ENOTSUPPORTED;
}
