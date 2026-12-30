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
 * brings up the adapter registry and connects the stack to it. ServiceInitialize
 * then gives the Internet socket layer to the socket manager, subscribes to the
 * device service and asks it for the network adapters that exist. The sys_device
 * events below add and remove adapters.
 *
 * ServiceInitialize runs once on a job of the service framework. The
 * sys_device events run on the Gracht server loop. The adapter registry belongs
 * to the stack worker, so each event is handed to the worker as a function with a
 * small record. The server loop never waits for the worker.
 */

//#define __TRACE

#include <internal/_utils.h>
#include <ddk/service/service.h>
#include <os/syslog.h>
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
    bool    connectAdapters = true;
    oserr_t oserr;

#if defined(VALI_NET_ADAPTER_TESTS) || defined(VALI_VIRTIO_NET_TESTS)
    WARNING("[netd] the packet stack has no adapters, an adapter acceptance suite uses the adapter hooks");
    connectAdapters = false;
#endif

    oserr = NetworkRuntimeStart(connectAdapters);
    if (oserr != OS_EOK) {
        ERROR("[netd] failed to start the network runtime: %u", oserr);
    }
    return oserr;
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

/**
 * @brief What a device event tells the stack worker. The function that runs on the
 * worker frees it. Driver is only used by a discovery.
 */
struct __DeviceEvent {
    uuid_t Device;
    uuid_t Driver;
};

// Adds a network adapter to the registry. Runs on the stack worker.
static oserr_t
__DiscoverDevice(
    _In_ struct NetCore* core,
    _In_ void*           context)
{
    struct __DeviceEvent* event = context;

    _CRT_UNUSED(core);
    NetworkAdapterRegistryDiscover(event->Device, event->Driver);
    free(event);
    return OS_EOK;
}

// Removes a network adapter from the registry. Runs on the stack worker, and so do
// the Removed, Transmitted and State hooks that it calls.
static oserr_t
__RemoveDevice(
    _In_ struct NetCore* core,
    _In_ void*           context)
{
    struct __DeviceEvent* event = context;

    _CRT_UNUSED(core);
    NetworkAdapterRegistryRemove(event->Device);
    free(event);
    return OS_EOK;
}

// Hands a device event to the stack worker. One thread hands over all of them and
// the worker keeps their order, so a removal never passes the discovery before it.
// An event that cannot be handed over is lost. That takes a worker that has not run
// for a long time, or a netd without memory.
static void
__HandOverDeviceEvent(
    _In_ NetCommandFunction_t function,
    _In_ const char*          name,
    _In_ uuid_t               deviceId,
    _In_ uuid_t               driverId)
{
    struct __DeviceEvent* event;
    oserr_t               oserr;

    event = malloc(sizeof(struct __DeviceEvent));
    if (event == NULL) {
        ERROR("[netd] out of memory, the %s of device %u (driver %u) is lost", name, deviceId, driverId);
        return;
    }
    event->Device = deviceId;
    event->Driver = driverId;

    oserr = NetworkRuntimeCallWorker(function, event);
    if (oserr != OS_EOK) {
        ERROR("[netd] the stack worker refused the %s of device %u (driver %u), it is lost: %u",
              name, deviceId, driverId, oserr);
        free(event);
    }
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
    __HandOverDeviceEvent(__DiscoverDevice, "discovery", deviceId, driverId);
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
    __HandOverDeviceEvent(__RemoveDevice, "removal", deviceId, UUID_INVALID);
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
