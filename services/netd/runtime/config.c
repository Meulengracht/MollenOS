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
 * The configuration of the stack that the runtime creates. The limits of the
 * stack are fixed here until a configuration source exists.
 */

#include "runtime-private.h"
#include <ddk/utils.h>
#include <string.h>

// Records of the bridge for received buffers and for frames on their way out.
// Both must be powers of two.
#define __BRIDGE_RX_RECORDS 128
#define __BRIDGE_TX_RECORDS 256
// The adapter source reads no driver message without room for all of its frames and
// one more (see adapters.c). With fewer records it would never read one.
_Static_assert(__BRIDGE_RX_RECORDS > NET_ADAPTER_BATCH_MAX,
               "the receive records must have room for one driver message and one frame more");
// The most transmit records the data frames of one interface may hold, and
// the records that only control frames may use. The bridge keeps one of the 8
// places for each of the three senders, so one that sends alone has 6. With 16
// interfaces, 8 * 16 + 8 = 136 records serve the data frames of all interfaces
// and the reserve. The 120 that are left are for control frames, so an
// interface that cannot send never keeps the others from admitting a frame
// (see NetBridgeConfig_t). An adapter needs 8 + 8 transmit slots for this.
#define __BRIDGE_TX_PER_INTERFACE   8
#define __BRIDGE_TX_CONTROL_RESERVE 8
_Static_assert(__BRIDGE_TX_PER_INTERFACE * NET_BRIDGE_MAX_INTERFACES + __BRIDGE_TX_CONTROL_RESERVE <=
               __BRIDGE_TX_RECORDS,
               "the transmit records must serve the data frames of every interface and the control reserve");
// How long the bridge waits before it asks a busy adapter again.
#define __BRIDGE_RETRY_NANOSECONDS 10000000ULL

// Sizes of the route table, the address table, the timer queue and the
// command queue. The command queue must be a power of two.
// Users of the timer queue and the most entries each can hold (the limits of
// ARP and TCP are in protocols.c):
//   ARP neighbor cache: 64, one per neighbor (MaxNeighbors).
//   DHCP client (ifconfig/dhcp.c): 16, one per interface (MaxInterfaces).
//   TCP: 96, one per record for as long as the record exists (MaxSockets).
// That is 176 entries, so 256 leaves 80 to spare.
#define __MAX_ROUTES    64
#define __MAX_ADDRESSES 64
#define __MAX_TIMERS    256
#define __MAX_COMMANDS  256

// Gets the transmit result of a frame that was not sent by the IP output
// engine, which is a link frame of a protocol module such as ARP. Nobody waits
// for it. See NetBridgeTxResultFunction_t.
static void
__OnLinkFrameSent(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    TRACE("NET-RUNTIME: a link frame finished: %u", status);
}

void
NetworkRuntimeFillConfig(
    _In_  NetworkRuntime_t* runtime,
    _Out_ NetCoreConfig_t*  configOut)
{
    memset(configOut, 0, sizeof(*configOut));
    NetPacketConfigDefault(&configOut->Packets);
    configOut->Bridge.RxRecords = __BRIDGE_RX_RECORDS;
    configOut->Bridge.TxRecords = __BRIDGE_TX_RECORDS;
    configOut->Bridge.TxPerInterface = __BRIDGE_TX_PER_INTERFACE;
    configOut->Bridge.TxControlReserve = __BRIDGE_TX_CONTROL_RESERVE;
    configOut->Bridge.MaxPorts = NET_BRIDGE_MAX_PORTS;
    configOut->Bridge.RetryNanoseconds = __BRIDGE_RETRY_NANOSECONDS;
    NetworkRuntimeGetBackend(runtime, &configOut->Bridge.Backend);
    NetworkRuntimeGetAdapterSource(runtime, &configOut->Adapters);
    configOut->MaxInterfaces = NET_BRIDGE_MAX_PORTS;
    configOut->MaxRoutes = __MAX_ROUTES;
    configOut->MaxAddresses = __MAX_ADDRESSES;
    configOut->MaxTimers = __MAX_TIMERS;
    configOut->MaxCommands = __MAX_COMMANDS;
    configOut->SourceQuota = NET_SCHEDULER_DEFAULT_MAX_ITEMS;
    configOut->MaxItemsPerPass = NET_SCHEDULER_DEFAULT_MAX_ITEMS;
    configOut->MaxPassNanoseconds = NET_SCHEDULER_DEFAULT_MAX_PASS_NANOSECONDS;
    configOut->Now = NetworkRuntimeReadClock;
    configOut->ClockContext = runtime;
    configOut->Wake = NetworkRuntimeWakeWorker;
    configOut->WakeContext = runtime;
    NetRandomInit(&runtime->Random);
    configOut->Random = NetRandomNext;
    configOut->RandomContext = &runtime->Random;
    configOut->LinkFrameResult = __OnLinkFrameSent;
}
