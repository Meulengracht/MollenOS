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
 * manager, the adapter registry and the runtime of the packet stack, in that
 * order, subscribes to the device service and asks it for the network
 * adapters that exist. The sys_device events below add and remove adapters.
 *
 * ServiceInitialize runs once on a job of the service framework. The
 * sys_device events run on the Gracht server loop, so a device removal reports
 * Removed to the adapter hooks on that job. See docs/threading.md.
 */

//#define __TRACE

#include <internal/_utils.h>
#include <ddk/service.h>
#include <ddk/utils.h>
#include <stdlib.h>

// server interfaces
#include <sys_socket_service_server.h>

// client interfaces
#include <sys_device_service_client.h>

#include "adapters/registry/registry.h"
#include "sockets/manager.h"
#include "stack/runtime/runtime.h"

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

// Starts the packet stack, which installs its hooks in the adapter registry.
// The registry has one set of hooks. A build with one of the adapter acceptance
// suites leaves the stack out, because the suite installs hooks of its own and
// would take them from the stack.
static oserr_t
__StartPacketStack(void)
{
#if defined(VALI_NET_ADAPTER_TESTS) || defined(VALI_VIRTIO_NET_TESTS)
    WARNING("[netd] the packet stack is not started, an adapter acceptance suite uses the adapter hooks");
    return OS_EOK;
#else
    return NetworkRuntimeStart();
#endif
}

void ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    // Register supported server interfaces
    gracht_server_register_protocol(
        startupOptions->Server,
        &sys_socket_server_protocol
    );

    // Register supported client interfaces
    gracht_client_register_protocol(
        GetGrachtClient(),
        &sys_device_client_protocol
    );

    // Initialize the subsystems
    if (NetworkManagerInitialize() != OS_EOK) {
        ERROR("[netd] failed to initialize network manager");
        exit(-1);
    }

    if (NetworkAdapterRegistryInitialize() != OS_EOK) {
        ERROR("[netd] failed to initialize network adapters");
        exit(-1);
    }

    if (__StartPacketStack() != OS_EOK) {
        ERROR("[netd] failed to start the packet stack");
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

void
sys_device_event_protocol_device_invocation(
        gracht_client_t* client,
        const uuid_t     deviceId,
        const uuid_t     driverId,
        const uint8_t    protocolId)
{
    // We only care about network adapter protocol events
    if (protocolId != SERVICE_CTT_NETADAPTER_ID) {
        return;
    }
    NetworkAdapterRegistryDiscover(deviceId, driverId);
}

void
sys_device_event_device_update_invocation(
        gracht_client_t* client,
        const uuid_t     deviceId,
        const uint8_t    connected)
{
    // We only care about network adapter disconnection events
    if (connected) {
        return;
    }
    NetworkAdapterRegistryRemove(deviceId);
}
