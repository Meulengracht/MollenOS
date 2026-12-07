/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <string.h>

_Static_assert(GRAPHICS_V3D_KEY_BYTES <= GRAPHICS_JOB_KEY_BYTES,
    "the command list does not fit in the retry key of the core");

/**
 * @brief Write a value into the key in little-endian byte order.
 * @return The position right after the value.
 */
static uint32_t
__PutKey(
    _InOut_ uint8_t* key,
    _In_    uint32_t position,
    _In_    uint64_t value,
    _In_    uint32_t bytes)
{
    uint32_t i;

    for (i = 0; i < bytes; i++) {
        key[position + i] = (uint8_t)(value >> (i * 8));
    }
    return position + bytes;
}

/** Write a mapping reference: slot 4, generation 8 and type 4 bytes. */
static uint32_t
__PutReference(
    _InOut_ uint8_t*                        key,
    _In_    uint32_t                        position,
    _In_    const struct GraphicsObjectRef* reference)
{
    position = __PutKey(key, position, reference->Slot, 4);
    position = __PutKey(key, position, reference->Generation, 8);
    return __PutKey(key, position, reference->Type, 4);
}

/** Write a list position: the reference and the offset, 24 bytes. */
static uint32_t
__PutPosition(
    _InOut_ uint8_t*                          key,
    _In_    uint32_t                          position,
    _In_    const struct GraphicsV3dPosition* listPosition)
{
    position = __PutReference(key, position, &listPosition->Mapping);
    return __PutKey(key, position, listPosition->Offset, 8);
}

/** Write a range: the reference, the offset and the length, 32 bytes. */
static uint32_t
__PutRange(
    _InOut_ uint8_t*                       key,
    _In_    uint32_t                       position,
    _In_    const struct GraphicsV3dRange* range)
{
    position = __PutReference(key, position, &range->Mapping);
    position = __PutKey(key, position, range->Offset, 8);
    return __PutKey(key, position, range->Length, 8);
}

void
GraphicsV3dWriteKey(
    _In_    const struct GraphicsV3dCommandList* commands,
    _In_    uint32_t                             binningDependencyCount,
    _Out_   uint8_t*                             key)
{
    uint32_t position = 0;

    // Mapping references are written out in full, so a list or a range that
    // moves to another mapping changes the key.
    memset(key, 0, GRAPHICS_JOB_KEY_BYTES);
    position = __PutPosition(key, position, &commands->Binning.Start);
    position = __PutPosition(key, position, &commands->Binning.End);
    position = __PutPosition(key, position, &commands->Rendering.Start);
    position = __PutPosition(key, position, &commands->Rendering.End);
    position = __PutRange(key, position, &commands->TileAllocation);
    position = __PutRange(key, position, &commands->TileState);

    // The core compares the joined dependency list. This count tells where
    // the binning list ends in it, so moving a completion from one list to
    // the other changes the key.
    position = __PutKey(key, position, binningDependencyCount, 4);
    (void)__PutKey(key, position, commands->Flags, 4);
}
