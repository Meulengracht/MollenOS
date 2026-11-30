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
 * Receive path of the stack. The bridge holds the buffers that the adapters
 * offered. The stack worker takes them one at a time, makes a packet of each
 * and hands it to the Ethernet dispatcher, which passes it to the protocol
 * module of its EtherType. This is the receive work source of the pass (see
 * pass.c).
 */

#include "core-private.h"
#include <ddk/utils.h>

// Tells if the bridge holds a received buffer that the worker has not taken.
static bool
__IngressHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t* core = context;
    return NetBridgeRxHasWork(core->Bridge);
}

// Converts the adapter's checksum flags to the packet layer's. Flags the packet
// layer does not know are left out.
static uint32_t
__ReceiveChecksumFlags(
    _In_ uint32_t adapterFlags)
{
    uint32_t flags = 0;

    if (adapterFlags & CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED) {
        flags |= NET_RECEIVE_CHECKSUM_VERIFIED;
    }
    if (adapterFlags & CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE) {
        flags |= NET_RECEIVE_CHECKSUM_COMPLETE;
    }
    return flags;
}

// Takes one received buffer, makes a packet of it and hands it to the link
// layer. A buffer that does not become a packet goes straight back.
static void
__IngressRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t*       core = context;
    NetBridgeRx_t    rx;
    NetBindingRef_t  binding;
    NetPacketRef_t   packet = NET_PACKET_REF_INVALID;
    oserr_t          oserr;

    if (NetBridgeRxNext(core->Bridge, &rx) != OS_EOK) {
        return;
    }

    // The instance must be the one attached now, so a frame of a replaced
    // driver is never attributed to its successor.
    oserr = NetInterfaceTableFindBinding(core->Interfaces, rx.Device, rx.Port, rx.InstanceId, &binding);
    if (oserr != OS_EOK) {
        core->Stats.RxStaleInterface++;
        NetBridgeRxDrop(core->Bridge, &rx);
        return;
    }

    oserr = NetBridgeRxImport(core->Bridge, &rx, &packet);
    if (oserr != OS_EOK) {
        core->Stats.RxAdmissionRefused++;
        NetBridgeRxDrop(core->Bridge, &rx);
        return;
    }

    // A failure is logged and the packet is still dispatched.
    oserr = NetPacketSetOrigin(core->Packets, &packet, &binding, true, now, NET_LINK_FRAMING_ETHERNET);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: recording the origin of a received frame failed: %u", oserr);
    }

    // Without the adapter's result the protocols check every checksum
    // themselves, so a failure here costs time, not correctness.
    oserr = NetPacketSetReceiveChecksum(core->Packets, &packet, &(NetPacketReceiveChecksum_t) {
        .Flags = __ReceiveChecksumFlags(rx.Checksum.Flags),
        .Sum = rx.Checksum.Sum
    });
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: recording the checksum result of a received frame failed: %u", oserr);
    }

    // The dispatcher consumes the packet. It leaves a packet that it could not
    // read with the caller, and one that it could not release. The receive
    // buffer behind the packet must still go back to its adapter, so the
    // packet is given up here.
    oserr = NetEthernetDispatch(&core->Ethernet, &packet, now);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: dispatching a received frame failed: %u", oserr);
        if (NetPacketRefIsValid(&packet)) {
            core->Stats.RxDispatchFailed++;
            NetPacketDiscard(core->Packets, &packet, "NET-CORE", "a received frame that was not dispatched");
        }
    }
}

void
NetCoreGetIngressSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = core,
        .HasWork = __IngressHasWork,
        .RunOne = __IngressRunOne
    };
}
