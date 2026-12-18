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
#define __BRIDGE_TX_RECORDS 128
// The most transmit records the data frames of one interface may hold, and
// the records that only control frames may use. With 16 interfaces,
// 6 * (16 - 1) + 8 < 128, so an interface that cannot send never keeps the
// others from admitting a frame (see NetBridgeConfig_t).
#define __BRIDGE_TX_PER_INTERFACE   6
#define __BRIDGE_TX_CONTROL_RESERVE 8
// How long the bridge waits before it asks a busy adapter again.
#define __BRIDGE_RETRY_NANOSECONDS 10000000ULL

// Sizes of the route table, the address table, the timer queue and the
// command queue. The command queue must be a power of two.
#define __MAX_ROUTES    64
#define __MAX_ADDRESSES 64
#define __MAX_TIMERS    256
#define __MAX_COMMANDS  256

// Limits of the IP output engine (see NetOutputConfig_t): the requests and
// payload bytes that may wait, the part of both that only control packets may
// use, and the most requests of one account.
#define __OUTPUT_MAX_REQUESTS     64
#define __OUTPUT_MAX_BYTES        (1024 * 1024)
#define __OUTPUT_CONTROL_REQUESTS 8
#define __OUTPUT_CONTROL_BYTES    (16 * 1024)
#define __OUTPUT_MAX_PER_ACCOUNT  16
// How often a request may choose a new path after its frame never left, how
// long it waits for a neighbor or for room, and the delay before it tries a
// full bridge again.
#define __OUTPUT_MAX_RESELECTIONS  3
#define __OUTPUT_WAIT_NANOSECONDS  3000000000ULL
#define __OUTPUT_RETRY_NANOSECONDS 10000000ULL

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

    // The protocol modules set their neighbor and frame functions on the
    // output engine when they are added (see NetProtocolsAdd).
    configOut->Output = (NetOutputConfig_t) {
        .MaxRequests = __OUTPUT_MAX_REQUESTS,
        .MaxBytes = __OUTPUT_MAX_BYTES,
        .ControlRequests = __OUTPUT_CONTROL_REQUESTS,
        .ControlBytes = __OUTPUT_CONTROL_BYTES,
        .MaxPerAccount = __OUTPUT_MAX_PER_ACCOUNT,
        .MaxReselections = __OUTPUT_MAX_RESELECTIONS,
        .WaitNanoseconds = __OUTPUT_WAIT_NANOSECONDS,
        .RetryNanoseconds = __OUTPUT_RETRY_NANOSECONDS
    };
}
