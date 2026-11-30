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
 *
 * The packet context: its configuration, creation and destruction, its
 * statistics and its fault state. See packet.h.
 */

#include "packet-private.h"
#include <ddk/utils.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// Context IDs are handed out once per process and are never reused.
static atomic_uint_least32_t g_nextContextId = 1;

void
NetPacketFault(
    _In_ NetPacketContext_t* context,
    _In_ const char*         operation)
{
    context->Faulted = true;
    context->Stats.Faults++;
    ERROR("NET-PACKET: packet context %u is inconsistent in %s", context->Id, operation);
}

void
NetPacketConfigDefault(
    _Out_ NetPacketConfig_t* config)
{
    memset(config, 0, sizeof(NetPacketConfig_t));
    config->MaxPackets = 1024;
    config->MaxExternal = 256;
    config->MaxPacketBytes = NET_PACKET_DEFAULT_MAX_BYTES;
    config->BlockPoolCount = 3;
    config->BlockPools[0] = (NetStorageBlockPoolConfig_t) { 256, 512 };
    config->BlockPools[1] = (NetStorageBlockPoolConfig_t) { 2048, 512 };
    config->BlockPools[2] = (NetStorageBlockPoolConfig_t) { 16384, 32 };

    // Control frames are small, so the 16 KiB block pool sets no blocks aside
    // for control packets.
    config->ControlPackets = 64;
    config->ControlBlocks[0] = 64;
    config->ControlBlocks[1] = 16;
}

// Checks the rules of a configuration (see NetPacketConfig_t). The rule that
// a configuration breaks is logged, since the caller only gets
// OS_EINVALPARAMS for all of them.
static oserr_t
__ValidateConfig(
    _In_ const NetPacketConfig_t* config)
{
    uint32_t i;

    if (config->MaxPackets == 0 || config->MaxPackets >= NET_SLOT_NONE) {
        ERROR("NET-PACKET: %u packet descriptors are not between 1 and %u",
              config->MaxPackets, NET_SLOT_NONE - 1);
        return OS_EINVALPARAMS;
    }
    if (config->MaxPacketBytes == 0) {
        ERROR("NET-PACKET: the largest packet must have a size");
        return OS_EINVALPARAMS;
    }
    if (config->BlockPoolCount == 0 || config->BlockPoolCount > NET_STORAGE_MAX_BLOCK_POOLS) {
        ERROR("NET-PACKET: %u block pools are not between 1 and %u",
              config->BlockPoolCount, NET_STORAGE_MAX_BLOCK_POOLS);
        return OS_EINVALPARAMS;
    }
    if (config->ControlPackets >= config->MaxPackets) {
        ERROR("NET-PACKET: the reserve of %u control descriptors leaves none of the %u for data",
              config->ControlPackets, config->MaxPackets);
        return OS_EINVALPARAMS;
    }

    for (i = config->BlockPoolCount; i < NET_STORAGE_MAX_BLOCK_POOLS; i++) {
        if (config->ControlBlocks[i] != 0) {
            ERROR("NET-PACKET: block pool %u is not used but has a control reserve", i);
            return OS_EINVALPARAMS;
        }
    }
    for (i = 0; i < config->BlockPoolCount; i++) {
        if (config->BlockPools[i].BlockSize == 0 || config->BlockPools[i].BlockCount == 0) {
            ERROR("NET-PACKET: block pool %u needs a block size and a block count", i);
            return OS_EINVALPARAMS;
        }
        if (config->ControlBlocks[i] >= config->BlockPools[i].BlockCount) {
            ERROR("NET-PACKET: the reserve of %u control blocks leaves none of the %u of block pool %u for data",
                  config->ControlBlocks[i], config->BlockPools[i].BlockCount, i);
            return OS_EINVALPARAMS;
        }
        if (i > 0 && config->BlockPools[i].BlockSize <= config->BlockPools[i - 1].BlockSize) {
            ERROR("NET-PACKET: the blocks of block pool %u must be larger than those of block pool %u", i, i - 1);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Hands out the next context ID without ever wrapping around to a used one.
static oserr_t
__NextContextId(
    _Out_ uint32_t* idOut)
{
    uint_least32_t id = atomic_load(&g_nextContextId);

    do {
        if (id == UINT32_MAX) {
            return OS_EOVERFLOW;
        }
    } while (!atomic_compare_exchange_weak(&g_nextContextId, &id, id + 1));
    *idOut = (uint32_t)id;
    return OS_EOK;
}

oserr_t
NetPacketContextCreate(
    _In_  const NetPacketConfig_t* config,
    _Out_ NetPacketContext_t**     contextOut)
{
    NetPacketContext_t* context;
    oserr_t             oserr;
    uint32_t            i;

    if (config == NULL || contextOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = __ValidateConfig(config);
    if (oserr != OS_EOK) {
        return oserr;
    }

    context = calloc(1, sizeof(NetPacketContext_t));
    if (context == NULL) {
        ERROR("NET-PACKET: failed to allocate a packet context");
        return OS_EOOM;
    }
    context->Config = *config;

    oserr = __NextContextId(&context->Id);
    if (oserr != OS_EOK) {
        ERROR("NET-PACKET: packet context IDs are used up");
        free(context);
        return oserr;
    }

    context->Packets = calloc(config->MaxPackets, sizeof(NetPacket_t));
    if (context->Packets == NULL) {
        ERROR("NET-PACKET: failed to allocate %u packet descriptors", config->MaxPackets);
        free(context);
        return OS_EOOM;
    }

    // Generation zero is the invalid reference, so every descriptor starts at
    // the first valid generation. The free list is built so the lowest slot is
    // handed out first.
    NET_SLOT_FREE_LIST_INIT(&context->FreePackets, "packet descriptor", context->Packets, NextFree);
    for (i = config->MaxPackets; i > 0; i--) {
        context->Packets[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(&context->FreePackets, i - 1);
    }

    oserr = NetStorageInit(context);
    if (oserr != OS_EOK) {
        NetStorageDestroy(context);
        free(context->Packets);
        free(context);
        return oserr;
    }

    *contextOut = context;
    return OS_EOK;
}

oserr_t
NetPacketContextDestroy(
    _In_ NetPacketContext_t* context)
{
    if (context == NULL) {
        return OS_EINVALPARAMS;
    }

    // External memory may still be read through a packet, or may still have
    // to be returned to its backend, and freeing the context would lose both.
    if (context->Stats.PacketsInUse != 0 ||
        context->Stats.InternalBlocksInUse != 0 ||
        context->Stats.ExternalInUse != 0) {
        WARNING("NET-PACKET: refusing to destroy packet context %u with live resources", context->Id);
        return OS_EBUSY;
    }

    NetStorageDestroy(context);
    free(context->Packets);
    free(context);
    return OS_EOK;
}

void
NetPacketGetStats(
    _In_  NetPacketContext_t* context,
    _Out_ NetPacketStats_t*   statsOut)
{
    *statsOut = context->Stats;
}

bool
NetPacketContextIsFaulted(
    _In_ NetPacketContext_t* context)
{
    return context->Faulted;
}
