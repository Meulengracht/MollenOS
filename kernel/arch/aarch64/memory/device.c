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
 * AArch64 physical range checks and Device mappings:
 * - Arm64GetRangeContent tells what a physical range holds (no RAM, cached
 *   RAM, uncached RAM or a mix) from the system space page tables.
 * - Arm64MapDevice maps device registers, and only where that check finds
 *   no RAM.
 * The code only uses the public page table interface, so host tests can link
 * this file against a fake page map.
 */

#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <machine.h>
#include <arch/mmu.h>
#include <memoryspace.h>
#include <debug.h>
#include <arm64/memory.h>

/**
 * @brief Tells what one page of physical memory holds, from the system space
 * page tables.
 *
 * The boot map identity maps every page of RAM, and leaves out Reserved and
 * NO_MAP entries. So the page is looked up at the kernel address
 * Arm64RamKernelAddress gives for it. A page with no mapping is not RAM, and
 * a mapped page is RAM with the cache setting of its mapping. A Device
 * mapping should never appear there, and gives Arm64RangeOther. All RAM ends
 * at or below ARM64_BOOT_IDENTITY_LIMIT (Arm64ValidateBootMemory), so a page
 * from there up is not RAM. Its address would be a user address, so it is not
 * looked up.
 */
static oserr_t
__PageContent(
    _In_  uint64_t                physical,
    _Out_ enum Arm64RangeContent* contentOut)
{
    unsigned int attributes;
    int          retrieved;
    oserr_t      status;

    if (physical >= ARM64_BOOT_IDENTITY_LIMIT) {
        *contentOut = Arm64RangeNoRam;
        return OS_EOK;
    }

    status = ArchMmuGetPageAttributes(
        &GetMachine()->SystemSpace,
        Arm64RamKernelAddress(physical),
        1,
        &attributes,
        &retrieved
    );
    if (status != OS_EOK || retrieved != 1) {
        ERROR("Arm64GetRangeContent: reading the mapping of 0x%llx failed: %u (%i pages)",
              physical, status, retrieved);
        return status != OS_EOK ? status : OS_EUNKNOWN;
    }

    if (!(attributes & MAPPING_COMMIT)) {
        *contentOut = Arm64RangeNoRam;
    } else if (attributes & MAPPING_DEVICE) {
        *contentOut = Arm64RangeOther;
    } else if (attributes & MAPPING_NOCACHE) {
        *contentOut = Arm64RangeUncachedRam;
    } else {
        *contentOut = Arm64RangeCachedRam;
    }
    return OS_EOK;
}

oserr_t
Arm64GetRangeContent(
    _In_  uint64_t                physical,
    _In_  uint64_t                length,
    _Out_ enum Arm64RangeContent* contentOut)
{
    enum Arm64RangeContent content = Arm64RangeNoRam;
    enum Arm64RangeContent pageContent;
    uint64_t               end;
    oserr_t                status;

    if (!length || ((physical | length) & (ARM64_PAGE_SIZE - 1)) || length > UINT64_MAX - physical) {
        return OS_EINVALPARAMS;
    }
    end = physical + length;

    for (uint64_t current = physical; current < end; current += ARM64_PAGE_SIZE) {
        status = __PageContent(current, &pageContent);
        if (status != OS_EOK) {
            return status;
        }

        // Every page must hold the same kind of memory. The first page that
        // differs makes the whole range Arm64RangeOther.
        if (current == physical) {
            content = pageContent;
        }
        if (pageContent != content || pageContent == Arm64RangeOther) {
            content = Arm64RangeOther;
            break;
        }
    }

    *contentOut = content;
    return OS_EOK;
}

uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    uintptr_t              offset = physical & (ARM64_PAGE_SIZE - 1);
    uintptr_t              virtual;
    uint64_t               base = physical - offset;
    uint64_t               mappedLength;
    enum Arm64RangeContent content;
    oserr_t                status;

    // Our page table entries can only hold physical address bits 47:12. So
    // before we round the range to pages, reject a zero length and any range
    // that reaches past bit 47, as it would spill over into the attribute bits.
    if (!length || physical >= (1ULL << 48) || length > (1ULL << 48) - physical) {
        return 0;
    }
    mappedLength = (length + offset + ARM64_PAGE_SIZE - 1) & ~(ARM64_PAGE_SIZE - 1ULL);

    // Firmware tables can be wrong, so we can't be sure the address really
    // holds device registers. If any page is RAM, a Device mapping of it
    // would conflict with the Normal memory settings the kernel uses for that
    // RAM, now or once it is allocated. So the whole range is checked in the
    // page tables before we map anything. Their identity window holds all
    // RAM. Only a range without any RAM is mapped.
    status = Arm64GetRangeContent(base, mappedLength, &content);
    if (status != OS_EOK) {
        ERROR("Arm64MapDevice: checking 0x%llx (0x%llx bytes) failed: %u", base, mappedLength, status);
        return 0;
    }
    if (content != Arm64RangeNoRam) {
        return 0;
    }

    status = MemorySpaceMap(
        GetDomainMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .PhysicalStart = base,
            .Length = mappedLength,
            .Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,
            .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL
        },
        &virtual
    );
    if (status != OS_EOK) {
        return 0;
    }

    return virtual + offset;
}
