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
 * Session pool registration and physical alias validation.
 *
 */

#include <ddk/utils.h>
#include <os/convert/grants.h>
#include <os/memory.h>
#include <stdlib.h>
#include <string.h>

#include "netadapter-private.h"

// Bound the pairwise alias checks to a number of physical ranges per pool.
// The pages of a pool need not be adjacent, so the largest pool can have one
// range per 4 KiB page. The bound leaves room for twice that, for ranges that
// do not start on a page boundary.
#define ETHERNET_POOL_SEGMENTS (2 * ETHERNET_POOL_BYTES / 4096)

// A repeated registration must use the same buffer and layout. Check every
// field so the key cannot refer to different packet memory on a retry.
static bool
__SamePool(
    _In_ const struct ctt_netadapter_pool* left,
    _In_ const struct ctt_netadapter_pool* right)
{
    return left->direction == right->direction &&
           __SameSysSHMTransfer(&left->buffer, &right->buffer) &&
           left->slot_size == right->slot_size && left->slot_count == right->slot_count;
}

// Different shared-memory handles can still refer to the same physical bytes.
// Treating those bytes as separate pools could let one packet overwrite another.
static bool
__Overlaps(
    _In_ const SHMSG_t* left,
    _In_ const SHMSG_t* right)
{
    // Both range ends must have been checked for overflow before calling this.
    // Otherwise, an overlapping range could appear to end before the other starts.
    return left->Address < right->Address + right->Length &&
           right->Address < left->Address + left->Length;
}

// Check the adapter's layout limits before attaching shared memory.
static oserr_t
__ValidateDescription(
    _In_ const struct ctt_netadapter_pool* description)
{
    SHMTransfer_t transfer;
    size_t        length;
    unsigned int  scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    oserr_t       status;

    status = __FromSysSHMTransfer(&description->buffer, &transfer);
    if (status != OS_EOK) {
        return status;
    }

    // Both directions need write access. The card writes received frames, and
    // a MAC may write its own header, padding or a checksum into a TX slot.
    length = __SHMTransferLength(&transfer);
    if ((transfer.Token.Options.Scope & scope) != scope) {
        return OS_EPERMISSIONS;
    }

    if (description->direction != CTT_NETADAPTER_DIRECTION_TX &&
        description->direction != CTT_NETADAPTER_DIRECTION_RX) {
        return OS_EINVALPARAMS;
    }

    if (!description->slot_count || description->slot_count > ETHERNET_SLOTS) {
        return OS_EINVALPARAMS;
    }

    if (description->slot_size < ETHERNET_FRAME_SIZE) {
        return OS_EINVALPARAMS;
    }

    if (length > ETHERNET_POOL_BYTES) {
        return OS_EINVALPARAMS;
    }

    // Widen before multiplying the client-supplied fields. The resulting slot
    // array must fit within the selected token range, including every full slot.
    if ((uint64_t)description->slot_count * description->slot_size > length) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static oserr_t
__ValidateGeometry(
    _In_ EthernetDevice_t* device,
    _In_ EthernetPool_t*   candidate)
{
    SHMSGTable_t* table = &candidate->AliasGeometry;
    size_t        total = 0;

    // Packet slots must use separate physical memory, both within this pool
    // and across pools already in use.
    if (table->Count <= 0 || table->Count > ETHERNET_POOL_SEGMENTS || table->Entries == NULL) {
        return OS_ENOTSUPPORTED;
    }

    for (int i = 0; i < table->Count; ++i) {
        SHMSG_t* segment = &table->Entries[i];
        if (!segment->Length || segment->Address > UINTPTR_MAX - segment->Length ||
            segment->Length > SIZE_MAX - total) {
            return OS_EINVALPARAMS;
        }

        total += segment->Length;

        for (int j = 0; j < i; ++j) {
            if (__Overlaps(segment, &table->Entries[j])) {
                return OS_EINVALPARAMS;
            }
        }

        // Check the whole buffer. Bytes outside the packet slots must also be
        // separate from every registered pool's memory.
        for (uint32_t p = 0; p < device->Common->Session.PoolCount; ++p) {
            EthernetPool_t* pool = &device->Common->Session.Pools[p];
            if (!pool->Mapped) {
                continue;
            }

            for (int j = 0; j < pool->AliasGeometry.Count; ++j) {
                if (__Overlaps(segment, &pool->AliasGeometry.Entries[j])) {
                    return OS_EINVALPARAMS;
                }
            }
        }
    }

    if (total < SHMBufferCapacity(&candidate->Memory)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Take every slot of the pool back from the MAC's device. The card has
// stopped, so a range that is still open is ended without keeping received
// bytes. The slot keeps its sequence history, which outlives the pool.
static oserr_t
__UnmapSlots(
    _InOut_ EthernetPool_t* pool)
{
    oserr_t status;

    for (uint32_t i = 0; i < ETHERNET_SLOTS; ++i) {
        EthernetSlot_t* slot = &pool->Slots[i];

        if (slot->DmaState == ETHERNET_SLOT_DMA_OPEN) {
            status = DMAEndTransfer(slot->Mapping, 0);
            if (status != OS_EOK) {
                WARNING_ONCE(ethernet_slot_end,
                    "__UnmapSlots: ending the transfer of slot %u failed (%u)", i, status);
                return status;
            }
            slot->DmaState = ETHERNET_SLOT_DMA_IDLE;
        }

        status = DMAUnmap(&slot->Mapping);
        if (status != OS_EOK) {
            WARNING_ONCE(ethernet_slot_unmap,
                "__UnmapSlots: unmapping slot %u failed (%u)", i, status);
            return status;
        }
        slot->DmaAddress = 0;
        slot->DmaState = ETHERNET_SLOT_DMA_NONE;
    }
    return OS_EOK;
}

/**
 * Map every slot of a pool for the MAC's device, so the card reads and writes
 * client frames without a copy. Each slot gets its own mapping, because a
 * mapping holds one open transfer at a time and every slot is used on its
 * own. The kernel uses the client's pages when the card can reach them and
 * the slot covers whole cache lines. Otherwise it gives the slot a bounce
 * buffer, which still works but copies each frame.
 *
 * The card takes a frame as one memory range. The pages of a buffer need not
 * be next to each other in physical memory, so a slot must lie within one page.
 */
static oserr_t
__MapSlots(
    _In_    EthernetDevice_t* device,
    _InOut_ EthernetPool_t*   pool)
{
    const struct DMASegment* segments;
    enum DMADirection        direction;
    size_t                   pageSize = MemoryPageSize();
    size_t                   slotSize = pool->Description.slot_size;
    size_t                   offset;
    uint32_t                 count;
    oserr_t                  status;

    direction = pool->Description.direction == CTT_NETADAPTER_DIRECTION_RX ? DMAFromDevice : DMAToDevice;
    for (uint32_t i = 0; i < pool->Description.slot_count; ++i) {
        EthernetSlot_t* slot = &pool->Slots[i];

        offset = pool->BufferOffset + (size_t)i * slotSize;
        if (offset / pageSize != (offset + slotSize - 1) / pageSize) {
            TRACE("__MapSlots: device %u slot %u crosses a page boundary", device->Common->DeviceId, i);
            return OS_EINVALPARAMS;
        }

        status = DMAMapSHM(device->Dma, &pool->Memory, offset, slotSize, direction, NULL, &slot->Mapping);
        if (status != OS_EOK) {
            WARNING("__MapSlots: device %u mapping slot %u failed (%u)", device->Common->DeviceId, i, status);
            return status;
        }

        // A slot within one page is one range for the card. More segments
        // would mean the kernel split it, which the MAC cannot describe.
        segments = DMAMappingSegments(slot->Mapping, &count);
        if (segments == NULL || count != 1 || segments[0].Length != slotSize) {
            ERROR("__MapSlots: device %u slot %u maps to %u device ranges", device->Common->DeviceId, i, count);
            return OS_ENOTSUPPORTED;
        }
        slot->DmaAddress = segments[0].Address;
        slot->DmaState = ETHERNET_SLOT_DMA_IDLE;
    }
    return OS_EOK;
}

static oserr_t
__ReleasePool(
    _InOut_ EthernetPool_t* pool)
{
    oserr_t status;

    // Disable packet access before release. A failed release may have removed
    // part of the mapping, so the pool must stay unavailable until cleanup ends.
    pool->Mapped = false;

    // Device mappings hold the shared memory, so they go first.
    status = __UnmapSlots(pool);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMRelease(&pool->Memory);
    if (status != OS_EOK) {
        // Failed module teardown retries this call from its polling loop.
        WARNING_ONCE(ethernet_pool_release,
            "__ReleasePool: shared memory release failed (%u)", status);
        return status;
    }

    free(pool->AliasGeometry.Entries);
    pool->AliasGeometry = (SHMSGTable_t){0};
    return OS_EOK;
}

// Prepare mappings before registering the pool. If setup and cleanup both fail,
// keep the remaining resources in this pool slot for another cleanup attempt.
static oserr_t
__PreparePool(
    _In_    EthernetDevice_t*                 device,
    _In_    const struct ctt_netadapter_pool* description,
    _InOut_ EthernetPool_t*                   pool)
{
    SHMTransfer_t transfer;
    size_t        capacity;
    oserr_t       status;
    oserr_t       cleanupStatus;

    // A failed registration may have left resources in this slot without
    // increasing PoolCount. Finish releasing them before reusing the slot.
    status = __ReleasePool(pool);
    if (status != OS_EOK) {
        return status;
    }

    status = __FromSysSHMTransfer(&description->buffer, &transfer);
    if (status != OS_EOK) {
        return status;
    }

    pool->BufferOffset = transfer.RelativeOffset;

    status = SHMAttachToken(&transfer.Token, &pool->Memory);
    if (status != OS_EOK) {
        TRACE("__PreparePool: device %u token attach failed (%u)", device->Common->DeviceId, status);
        return status;
    }

    capacity = SHMBufferCapacity(&pool->Memory);
    if (capacity > ETHERNET_POOL_BYTES) {
        status = OS_EINVALPARAMS;
        goto error;
    }

    // RX memory must allow writes for received data and reads for destination
    // filtering. TX memory is writable for the MAC's header, padding and
    // checksum. Map from offset zero of the imported range. BufferOffset
    // selects the client's packet region later, and the alias check covers
    // the whole range.
    status = SHMMap(&pool->Memory, 0, capacity, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    if (status != OS_EOK) {
        WARNING("__PreparePool: device %u mapping failed (%u)", device->Common->DeviceId, status);
        goto error;
    }

    // Use physical addresses to check whether SHM handles share memory. DMA
    // addresses may be translated or point to staging buffers, which would hide
    // an overlap. This table is only used for that check, never for descriptors.
    // A count of -1 asks SHMGetSGTable to allocate and retrieve the entire table.
    status = SHMGetSGTable(&pool->Memory, &pool->AliasGeometry, -1);
    if (status != OS_EOK) {
        WARNING("__PreparePool: device %u physical range query failed (%u)", device->Common->DeviceId, status);
        goto error;
    }

    status = __ValidateGeometry(device, pool);
    if (status != OS_EOK) {
        TRACE("__PreparePool: device %u invalid physical ranges (%u)", device->Common->DeviceId, status);
        goto error;
    }

    // The slot layout is needed to map each slot for the card.
    pool->Description = *description;
    if (device->Dma != NULL) {
        status = __MapSlots(device, pool);
        if (status != OS_EOK) {
            goto error;
        }
    }
    return OS_EOK;

error:
    cleanupStatus = __ReleasePool(pool);
    if (cleanupStatus != OS_EOK) {
        WARNING("ethernet pool rollback deferred: %u", cleanupStatus);
    }
    return status;
}

oserr_t
EthernetPoolRegister(
    _InOut_ EthernetDevice_t*                 device,
    _In_    uint64_t                          key,
    _In_    const struct ctt_netadapter_pool* description,
    _Out_   uint32_t*                         idOut)
{
    EthernetSession_t* session = &device->Common->Session;
    EthernetPool_t*    pool;
    oserr_t            status;

    *idOut = 0;

    // Allow registration retries only while the pool is mapped and its
    // description is unchanged.
    for (uint32_t i = 0; i < session->PoolCount; ++i) {
        pool = &session->Pools[i];
        if (pool->Registration == key) {
            if (!pool->Mapped || !__SamePool(&pool->Description, description)) {
                return OS_EPROTOCOL;
            }
            *idOut = i + 1;
            return OS_EOK;
        }
    }

    // The session must be idle before changing its pools. Pending packets and
    // completions still refer to slots in the current layout.
    if (!key || session->PoolCount == ETHERNET_POOLS || !EthernetIsIdle(device)) {
        return OS_EBUSY;
    }

    status = __ValidateDescription(description);
    if (status != OS_EOK) {
        return status;
    }

    // Allow one pool per direction. A shared buffer already in use cannot be
    // registered again under another key.
    for (uint32_t i = 0; i < session->PoolCount; ++i) {
        pool = &session->Pools[i];
        if (!pool->Mapped) {
            continue;
        }
        if (pool->Description.direction == description->direction ||
            pool->Description.buffer.token.export_id == description->buffer.token.export_id) {
            return OS_EINVALPARAMS;
        }
    }

    pool = &session->Pools[session->PoolCount];
    status = __PreparePool(device, description, pool);
    if (status != OS_EOK) {
        return status;
    }

    pool->Description = *description;
    pool->Registration = key;
    pool->Mapped = true;

    for (uint32_t i = 0; i < description->slot_count; ++i) {
        pool->Slots[i].Pool = pool;
    }

    // Pool IDs start at one. Never reuse an old ID or registration key within
    // the session, since delayed packets still carry those identifiers.
    *idOut = ++session->PoolCount;
    return OS_EOK;
}

oserr_t
EthernetPoolUnregister(
    _InOut_ EthernetDevice_t* device,
    _In_    uint32_t          id)
{
    EthernetPool_t* pool;

    if (!id || id > device->Common->Session.PoolCount) {
        return OS_EINVALPARAMS;
    }

    pool = &device->Common->Session.Pools[id - 1];
    if (!pool->Mapped) {
        // Retry any resources left after a failed release.
        return __ReleasePool(pool);
    }

    // Packets and their completion records must be finished before we release
    // the memory they refer to.
    if (!EthernetIsIdle(device)) {
        return OS_EBUSY;
    }

    return __ReleasePool(pool);
}

oserr_t
EthernetPoolsDetach(
    _InOut_ EthernetDevice_t* device)
{
    // Include failed registrations that left resources outside PoolCount.
    // All mappings and SHM attachments must be released before clearing the session.
    for (uint32_t i = 0; i < ETHERNET_POOLS; i++) {
        oserr_t status = __ReleasePool(&device->Common->Session.Pools[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

void*
EthernetPacketBytes(
    _In_ EthernetSlot_t* slot)
{
    // The caller holds the adapter lock and the slot has been accepted.
    // Its address stays valid until successful pool release.
    return (char*)SHMBuffer(&slot->Pool->Memory)
        + slot->Pool->BufferOffset
        + (size_t)slot->Packet.id.slot_id * slot->Pool->Description.slot_size
        + slot->Packet.data_offset;
}

void
EthernetPacketPosition(
    _In_  const EthernetSlot_t* slot,
    _Out_ uint32_t*             slotIndexOut,
    _Out_ uint32_t*             offsetOut)
{
    // Admission checked both values against the layout of the pool.
    *slotIndexOut = slot->Packet.id.slot_id;
    *offsetOut = slot->Packet.data_offset;
}

oserr_t
EthernetPoolMemory(
    _In_  const EthernetDevice_t*    device,
    _In_  bool                       receive,
    _Out_ struct EthernetPoolMemory* memoryOut)
{
    const EthernetSession_t*      session = &device->Common->Session;
    enum ctt_netadapter_direction direction =
        receive ? CTT_NETADAPTER_DIRECTION_RX : CTT_NETADAPTER_DIRECTION_TX;

    *memoryOut = (struct EthernetPoolMemory) { 0 };

    // Registration allows one mapped pool per direction, so the first match
    // is the only one. Unregistered pools keep their entry and are skipped.
    for (uint32_t i = 0; i < session->PoolCount; i++) {
        const EthernetPool_t* pool = &session->Pools[i];
        if (!pool->Mapped || pool->Description.direction != direction) {
            continue;
        }

        *memoryOut = (struct EthernetPoolMemory) {
            .Handle = pool->Memory.ID,
            .Offset = pool->BufferOffset,
            .SlotSize = pool->Description.slot_size,
            .SlotCount = pool->Description.slot_count
        };
        return OS_EOK;
    }
    return OS_ENOENT;
}

uint32_t
EthernetPacketLength(
    _In_ const EthernetSlot_t* slot)
{
    return slot->Packet.length;
}

bool
EthernetPacketIsReceive(
    _In_ const EthernetSlot_t* slot)
{
    return slot->Pool->Description.direction == CTT_NETADAPTER_DIRECTION_RX;
}

uint32_t
EthernetPacketSpace(
    _In_ const EthernetSlot_t* slot)
{
    // Admission checked that the offset lies within the slot.
    return slot->Pool->Description.slot_size - slot->Packet.data_offset;
}

bool
EthernetPacketTxChecksum(
    _In_  const EthernetSlot_t*      slot,
    _Out_ struct EthernetTxChecksum* checksum)
{
    const struct ctt_netadapter_packet* packet = &slot->Packet;

    memset(checksum, 0, sizeof(*checksum));
    if (!(packet->flags & CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM)) {
        return false;
    }

    checksum->Start = packet->checksum_start;
    checksum->Offset = packet->checksum_offset;
    checksum->Udp = (packet->flags & CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM_UDP) != 0;
    return true;
}

bool
EthernetPacketHasDma(
    _In_ const EthernetSlot_t* slot)
{
    return slot->DmaState != ETHERNET_SLOT_DMA_NONE;
}

oserr_t
EthernetPacketBeginDma(
    _In_  EthernetSlot_t* slot,
    _In_  uint32_t        headroom,
    _In_  uint32_t        length,
    _Out_ uint64_t*       addressOut)
{
    uint32_t start;
    oserr_t  status;

    *addressOut = 0;
    if (slot->DmaState == ETHERNET_SLOT_DMA_NONE) {
        return OS_ENOTSUPPORTED;
    }
    if (slot->DmaState == ETHERNET_SLOT_DMA_OPEN) {
        return OS_EBUSY;
    }

    // The range may start in the headroom but must stay within the slot.
    if (!length || headroom > slot->Packet.data_offset) {
        return OS_EINVALPARAMS;
    }
    start = slot->Packet.data_offset - headroom;
    if (length > slot->Pool->Description.slot_size - start) {
        return OS_EINVALPARAMS;
    }

    // Never wait under the adapter lock. A conflict means another user of the
    // memory holds it, which the client must not allow for an accepted slot.
    status = DMABeginTransfer(slot->Mapping, start, length, SHMWaitNonBlocking, NULL);
    if (status != OS_EOK) {
        return status;
    }

    slot->DmaOffset = start;
    slot->DmaLength = length;
    slot->DmaState = ETHERNET_SLOT_DMA_OPEN;
    *addressOut = slot->DmaAddress + start;
    return OS_EOK;
}

oserr_t
EthernetPacketEndDma(
    _In_ EthernetSlot_t* slot,
    _In_ uint32_t        completed)
{
    oserr_t status;

    if (slot->DmaState != ETHERNET_SLOT_DMA_OPEN) {
        return OS_ENOENT;
    }
    if (completed > slot->DmaLength) {
        return OS_EINVALPARAMS;
    }

    status = DMAEndTransfer(slot->Mapping, completed);
    if (status != OS_EOK) {
        return status;
    }
    slot->DmaState = ETHERNET_SLOT_DMA_IDLE;
    return OS_EOK;
}
