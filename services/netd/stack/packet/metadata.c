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
 * What is known about a packet besides its bytes: its class, state and length,
 * where it came from, and the layer ranges and checksum results that parsing
 * recorded. See packet.h.
 */

#include "packet-private.h"
#include <string.h>

void
NetPacketCopyOrigin(
    _Out_ NetPacketMetadata_t*       to,
    _In_  const NetPacketMetadata_t* from)
{
    memset(to, 0, sizeof(NetPacketMetadata_t));
    to->Binding = from->Binding;
    to->HasReceiveTimestamp = from->HasReceiveTimestamp;
    to->ReceiveTimestamp = from->ReceiveTimestamp;
    to->Framing = from->Framing;
}

oserr_t
NetPacketGetClass(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ enum NetPacketClass*  classOut)
{
    NetPacket_t* packet;
    oserr_t      oserr;

    if (classOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *classOut = packet->Class;
    return OS_EOK;
}

oserr_t
NetPacketIsSealed(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ bool*                 sealedOut)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *sealedOut = packet->State == NET_PACKET_SEALED;
    return OS_EOK;
}

oserr_t
NetPacketGetLength(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ uint32_t*             lengthOut)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *lengthOut = packet->Length;
    return OS_EOK;
}

oserr_t
NetPacketGetMetadata(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _Out_ NetPacketMetadata_t*  metadataOut)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *metadataOut = packet->Metadata;
    return OS_EOK;
}

oserr_t
NetPacketSetOrigin(
    _In_ NetPacketContext_t*      context,
    _In_ const NetPacketRef_t*    packetRef,
    _In_ const NetBindingRef_t*   binding,
    _In_ bool                     hasTimestamp,
    _In_ uint64_t                 timestamp,
    _In_ enum NetLinkFraming      framing)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    packet->Metadata.Binding = *binding;
    packet->Metadata.HasReceiveTimestamp = hasTimestamp;
    packet->Metadata.ReceiveTimestamp = hasTimestamp ? timestamp : 0;
    packet->Metadata.Framing = framing;
    return OS_EOK;
}

oserr_t
NetPacketSetLayer(
    _In_ NetPacketContext_t*   context,
    _In_ const NetPacketRef_t* packetRef,
    _In_ enum NetPacketLayer   layer,
    _In_ uint32_t              offset,
    _In_ uint32_t              length)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_SEALED, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if ((unsigned)layer >= NET_PACKET_LAYER_COUNT) {
        return OS_EINVALPARAMS;
    }
    if (!NetRangeFits(packet->Length, offset, length)) {
        return OS_EBUFFER;
    }
    packet->Metadata.Layers[layer].Valid = true;
    packet->Metadata.Layers[layer].Offset = offset;
    packet->Metadata.Layers[layer].Length = length;
    return OS_EOK;
}

oserr_t
NetPacketSetChecksum(
    _In_ NetPacketContext_t*     context,
    _In_ const NetPacketRef_t*   packetRef,
    _In_ enum NetPacketLayer     layer,
    _In_ enum NetChecksumVerdict verdict,
    _In_ uint32_t                offset,
    _In_ uint32_t                length,
    _In_ uint8_t                 protocol)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_SEALED, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if ((unsigned)layer >= NET_PACKET_LAYER_COUNT) {
        return OS_EINVALPARAMS;
    }
    if (!NetRangeFits(packet->Length, offset, length)) {
        return OS_EBUFFER;
    }
    packet->Metadata.Checksums[layer].Verdict = verdict;
    packet->Metadata.Checksums[layer].Offset = offset;
    packet->Metadata.Checksums[layer].Length = length;
    packet->Metadata.Checksums[layer].Protocol = protocol;
    return OS_EOK;
}

oserr_t
NetPacketSetReceiveChecksum(
    _In_ NetPacketContext_t*               context,
    _In_ const NetPacketRef_t*             packetRef,
    _In_ const NetPacketReceiveChecksum_t* checksum)
{
    const uint32_t known = NET_RECEIVE_CHECKSUM_VERIFIED | NET_RECEIVE_CHECKSUM_COMPLETE;
    NetPacket_t*   packet;
    oserr_t        oserr;

    if (checksum == NULL || (checksum->Flags & ~known)) {
        return OS_EINVALPARAMS;
    }

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_SEALED, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A sum without the flag that gives it meaning is dropped.
    packet->Metadata.ReceiveChecksum.Flags = checksum->Flags;
    packet->Metadata.ReceiveChecksum.Sum =
        (checksum->Flags & NET_RECEIVE_CHECKSUM_COMPLETE) ? checksum->Sum : 0;
    return OS_EOK;
}
