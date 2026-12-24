/**
 * MollenOS
 *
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
 * Network service (netd)
 *
 * The entry points of the service. ServiceInitialize starts the socket
 * manager and the runtime of the packet stack, in that order. The runtime
 * brings up the adapter registry. ServiceInitialize then connects the stack to
 * the adapters, gives the Internet socket layer to the socket manager,
 * subscribes to the device service and asks it for the network adapters that
 * exist. The sys_device events below add and remove adapters.
 *
 * ServiceInitialize runs once on a job of the service framework. The
 * sys_device events run on the Gracht server loop, so a device removal calls
 * the Removed, Transmitted and State hooks of the adapters on that job.
 */

//#define __TRACE

#include <internal/_utils.h>
#include <ddk/service.h>
#include <ddk/utils.h>
#include <errno.h>
#include <stdlib.h>

// server interfaces
#include <sys_netconfig_service_server.h>
#include <sys_socket_service_server.h>

// client interfaces
#include <sys_device_service_client.h>

#include "adapters/registry/registry.h"
#include "sockets/manager.h"
#include "runtime/runtime.h"

static void
__SubscribeToDeviceService(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    sys_device_subscribe(GetGrachtClient(), &context.base);
}

static void
__DiscoverAdapters(void)
{
    struct vali_link_message context = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    sys_device_get_devices_by_protocol(
        GetGrachtClient(),
        &context.base,
        SERVICE_CTT_NETADAPTER_ID
    );
}

// Starts the packet stack and connects it to the adapters. The adapter registry
// has one set of hooks. In a build with one of the adapter acceptance suites the
// suite installs hooks of its own, so the stack is not connected. It still runs,
// because its worker talks to the drivers, but it gets no interface.
static oserr_t
__StartPacketStack(void)
{
    oserr_t oserr;

    oserr = NetworkRuntimeStart();
    if (oserr != OS_EOK) {
        ERROR("[netd] failed to start the network runtime: %u", oserr);
        return oserr;
    }

#if defined(VALI_NET_ADAPTER_TESTS) || defined(VALI_VIRTIO_NET_TESTS)
    WARNING("[netd] the packet stack has no adapters, an adapter acceptance suite uses the adapter hooks");
    return OS_EOK;
#else
    return NetworkRuntimeConnectAdapters();
#endif
}

// Gives the Internet socket layer of the running stack to the socket manager.
static oserr_t
__ConnectInternetSockets(void)
{
    NetInet_t* inet = NetworkRuntimeGetInet();

    if (inet == NULL) {
        ERROR("[netd] the packet stack is not running and has no Internet sockets");
        return OS_ENOTSUPPORTED;
    }
    return NetworkManagerSetInet(inet);
}

static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint16_t   protocolId)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    // We only care about network adapter protocol events
    if (protocolId != SERVICE_CTT_NETADAPTER_ID) {
        return;
    }
    NetworkAdapterRegistryDiscover(deviceId, driverId);
}

static void
__OnDeviceUpdate(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uint8_t    connected)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    // We only care about network adapter disconnection events. deviced sends one
    // when the driver of the device has ended or the device was removed, and its
    // DMA has stopped. So the registry may free the memory that it shared with the
    // driver.
    if (connected) {
        return;
    }
    NetworkAdapterRegistryRemove(deviceId);
}

// The events of the device service: network adapters that appear and leave.
static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice,
    .device_update   = __OnDeviceUpdate
};

void ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    // Register supported server interfaces
    gracht_server_register_protocol(
        startupOptions->Server,
        &sys_socket_server_protocol
    );
    gracht_server_register_protocol(
        startupOptions->Server,
        &sys_netconfig_server_protocol
    );

    // Register supported client interfaces
    if (sys_device_client_register(GetGrachtClient(), &g_deviceEvents)) {
        ERROR("[netd] failed to register the device events: %i", errno);
        exit(-1);
    }

    // Initialize the subsystems
    if (NetworkManagerInitialize() != OS_EOK) {
        ERROR("[netd] failed to initialize network manager");
        exit(-1);
    }

    if (__StartPacketStack() != OS_EOK) {
        ERROR("[netd] failed to start the packet stack");
        exit(-1);
    }

    if (__ConnectInternetSockets() != OS_EOK) {
        ERROR("[netd] failed to connect the Internet sockets to the packet stack");
        exit(-1);
    }

    // Wait for the device service to be available
    if (OSServiceWaitForDevice(1000) != OS_EOK) {
        ERROR("[netd] device service not available");
        exit(-1);
    }

    // Subscribe to events before we kick off discovery
    __SubscribeToDeviceService();
    __DiscoverAdapters();

#ifdef VALI_NET_ADAPTER_TESTS
    NetworkAdapterRegistryRunIpcTests();
#endif
#ifdef VALI_VIRTIO_NET_TESTS
    NetworkAdapterRegistryRunVirtioTests();
#endif
}
