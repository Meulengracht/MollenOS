/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The allocator of GPU addresses. One address space serves every session. It
 * is a bitmap with one bit for each 128 KiB granule of the 4 GiB space, and a
 * mapping takes the first run of free granules that is long enough. Granule 0
 * is never handed out, because the GPU treats address zero as special.
 */
#include "private.h"

static bool
__IsTaken(
    _In_ const struct GraphicsV3dAddressSpace* space,
    _In_ uint32_t                              granule)
{
    return (space->Taken[granule / 32U] & (1U << (granule % 32U))) != 0;
}

static void
__SetRun(
    _InOut_ struct GraphicsV3dAddressSpace* space,
    _In_    uint32_t                        first,
    _In_    uint32_t                        count,
    _In_    bool                            taken)
{
    uint32_t i;

    for (i = first; i < first + count; i++) {
        if (taken) {
            space->Taken[i / 32U] |= 1U << (i % 32U);
        } else {
            space->Taken[i / 32U] &= ~(1U << (i % 32U));
        }
    }
}

oserr_t
GraphicsV3dAddressTake(
    _InOut_ struct GraphicsV3dAddressSpace* space,
    _In_    uint32_t                        count,
    _Out_   uint32_t*                       firstOut)
{
    uint32_t runStart = 1;
    uint32_t runLength = 0;
    uint32_t granule;

    // Granule 0 is skipped, so address zero never names a mapping. A count of
    // zero, or of more granules than there are, finds no run.
    for (granule = 1; granule < GRAPHICS_V3D_GRANULES; granule++) {
        if (__IsTaken(space, granule)) {
            runLength = 0;
            runStart = granule + 1;
            continue;
        }
        runLength++;
        if (runLength == count) {
            __SetRun(space, runStart, count, true);
            *firstOut = runStart;
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

void
GraphicsV3dAddressFree(
    _InOut_ struct GraphicsV3dAddressSpace* space,
    _In_    uint32_t                        first,
    _In_    uint32_t                        count)
{
    __SetRun(space, first, count, false);
}
