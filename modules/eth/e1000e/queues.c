/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Queue setup, start and stop. See queues.h.
 *
 * Logging: each failure is logged once, where it is detected. A call into
 * another e1000e function that logs its own failures is passed on as it is.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <string.h>

#include "e1000e.h"

// A pool holds at most ETHERNET_SLOTS slots, so the RX ring has a descriptor
// for every slot the client can post. The TX ring has room for as many frames,
// also when each one asks for a checksum.
_Static_assert(ETHERNET_SLOTS <= E1000E_RX_CAPACITY, "the RX ring must hold a full pool of slots");
_Static_assert(ETHERNET_SLOTS * 2U <= E1000E_TX_CAPACITY, "the TX ring must hold two descriptors for each slot");

E1000eTransmitDescriptor_t*
E1000eQueuesTransmitDescriptor(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            index)
{
    return (E1000eTransmitDescriptor_t*)(controller->Queues.Storage.Data + E1000E_TX_RING_OFFSET) + index;
}

E1000eReceiveDescriptor_t*
E1000eQueuesReceiveDescriptor(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            index)
{
    return (E1000eReceiveDescriptor_t*)(controller->Queues.Storage.Data + E1000E_RX_RING_OFFSET) + index;
}

/**
 * Reset the card and drop every slot reference. After the reset the card can
 * no longer reach the storage or a slot. The storage itself is kept.
 */
static oserr_t
__ResetQueues(
    _InOut_ E1000eController_t* controller)
{
    E1000eQueues_t* queues = &controller->Queues;
    oserr_t         status;

    // The state is kept on failure, since the card may still use the slots.
    status = E1000eMacReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    queues->State = E1000E_QUEUES_STOPPED;
    memset(&queues->Transmit, 0, sizeof(queues->Transmit));
    memset(&queues->Receive, 0, sizeof(queues->Receive));
    return OS_EOK;
}

/**
 * One register value to write.
 */
struct __RegisterValue {
    size_t   Offset;
    uint32_t Value;
};

/**
 * Tell the card where both rings are and how long they are. Head and tail are
 * both set to the first descriptor, so the rings are empty for the card.
 */
static oserr_t
__WriteRings(
    _In_ E1000eController_t* controller)
{
    uint64_t transmit = controller->Queues.Storage.Address + E1000E_TX_RING_OFFSET;
    uint64_t receive = controller->Queues.Storage.Address + E1000E_RX_RING_OFFSET;
    oserr_t  status;

    const struct __RegisterValue values[] = {
        { E1000E_TDBAL, (uint32_t)transmit },
        { E1000E_TDBAH, (uint32_t)(transmit >> 32) },
        { E1000E_TDLEN, E1000E_TX_RING_SIZE },
        { E1000E_TDH,   0 },
        { E1000E_TDT,   0 },
        { E1000E_RDBAL, (uint32_t)receive },
        { E1000E_RDBAH, (uint32_t)(receive >> 32) },
        { E1000E_RDLEN, E1000E_RX_RING_SIZE },
        { E1000E_RDH,   0 },
        { E1000E_RDT,   0 }
    };

    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        status = E1000eMacWrite(controller, values[i].Offset, values[i].Value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
E1000eQueuesPrepare(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t* controller = device->Controller;
    E1000eQueues_t*     queues = &controller->Queues;
    oserr_t             status;

    // Every run starts from a reset, so nothing of an earlier run is left in
    // the card. The reset undoes the MAC settings, and on some chips the PHY
    // settings, so they are written again.
    status = __ResetQueues(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacSetup(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = controller->Family->RestartPhy(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000eMacSetupFrames(controller);
    if (status != OS_EOK) {
        return status;
    }

    if (queues->Storage.Buffer == NULL) {
        status = EthernetDmaAllocate(controller->Dma, E1000E_STORAGE_SIZE, &queues->Storage);
        if (status != OS_EOK) {
            ERROR("e1000e %u: allocating %zu bytes for the rings failed: %u",
                controller->Device->Base.Id, (size_t)E1000E_STORAGE_SIZE, status);
            return status;
        }
    }

    // Descriptors of an earlier run must not look finished.
    memset(queues->Storage.Data, 0, E1000E_STORAGE_SIZE);
    status = __WriteRings(controller);
    if (status != OS_EOK) {
        return status;
    }
    queues->State = E1000E_QUEUES_PREPARED;
    return OS_EOK;
}

oserr_t
E1000eQueuesStart(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t* controller = device->Controller;
    E1000eQueues_t*     queues = &controller->Queues;
    oserr_t             status;

    queues->Transmit.ProgressAt = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    queues->State = E1000E_QUEUES_RUNNING;
    status = E1000eMacStart(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The slots posted before the start are handed over together, once the
    // receiver is on. Linux moves the tail after the enable as well.
    status = E1000eQueuesMoveReceiveTail(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The reset before this run switched every cause off. Without an interrupt
    // they stay off.
    status = E1000eInterruptEnableCauses(controller);
    if (status != OS_EOK) {
        return status;
    }

    NOTICE("e1000e %u: started, the client uses the checksums of the card for sending: %s, for receiving: %s",
        controller->Device->Base.Id,
        EthernetFeatureEnabled(device, CTT_NETADAPTER_FEATURE_TX_CHECKSUM) ? "yes" : "no",
        EthernetFeatureEnabled(device, CTT_NETADAPTER_FEATURE_RX_CHECKSUM) ? "yes" : "no");
    return OS_EOK;
}

oserr_t
E1000eQueuesStop(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t* controller = device->Controller;
    oserr_t             status;

    // A card that never answered was never started.
    if (controller->Hardware == E1000E_HARDWARE_UNKNOWN) {
        return OS_EOK;
    }

    status = __ResetQueues(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The link of a stopped adapter is still reported, and the MAC only sees
    // the link once it is set up again. The card has stopped either way, so a
    // failure here does not fail the stop. The next prepare sets the MAC up
    // again. The final reset of a teardown leaves the card as it is.
    if (controller->State == E1000E_STATE_READY) {
        status = E1000eMacSetup(controller);
        if (status == OS_EOK) {
            status = controller->Family->RestartPhy(controller);
        }
        if (status != OS_EOK) {
            WARNING("e1000e %u: setting up the MAC after the stop failed (%u), the link may read as down",
                controller->Device->Base.Id, status);
        }
    }
    return OS_EOK;
}

oserr_t
E1000eQueuesMoveReceiveTail(
    _In_ E1000eController_t* controller)
{
    // The register write has a memory barrier in front of it, so the card finds
    // the descriptors complete.
    return E1000eMacWrite(controller, E1000E_RDT, controller->Queues.Receive.Producer % E1000E_RX_COUNT);
}
