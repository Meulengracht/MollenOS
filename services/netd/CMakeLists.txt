enable_language(C)

# Configure include paths
include_directories (
    ${CMAKE_BINARY_DIR}
    ${CMAKE_BINARY_DIR}/protocols
)

set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_netadapter_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_netconfig_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/sys_socket_service_server.c
)
set_source_files_properties ( ${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE )

add_service_target(netd ""
    ${ADDITONAL_SOURCES}
    adapters/session/session.c
    adapters/session/buffers.c
    adapters/session/events.c
    adapters/session/rx.c
    adapters/session/tx.c
    adapters/session/leases.c
    adapters/session/batches.c
    adapters/session/request-scheduler.c

    adapters/registry/registry.c
    adapters/registry/registry-calls.c
    adapters/registry/registry-lock.c
    adapters/registry/client.c
    adapters/registry/transport.c

    sockets/domains/domains.c
    sockets/domains/internet.c
    sockets/domains/local.c
    sockets/manager.c
    sockets/socket.c

    ifconfig/ifconfig.c
    ifconfig/dhcp.c
    ifconfig/dhcp/client.c
    ifconfig/dhcp/lease.c
    ifconfig/dhcp/message.c

    stack/api/control/control.c
    stack/api/inet/control.c
    stack/api/inet/inet.c
    stack/api/inet/receive.c
    stack/api/inet/send.c
    stack/api/inet/stream.c

    stack/base/packet/builder.c
    stack/base/packet/checksum.c
    stack/base/packet/context.c
    stack/base/packet/frame.c
    stack/base/packet/metadata.c
    stack/base/packet/packet.c
    stack/base/packet/storage.c
    stack/base/types/netaddr.c
    stack/base/util/indexlist.c
    stack/base/util/ring.c
    stack/base/util/scheduler.c
    stack/base/util/slot.c
    stack/base/util/timer.c

    stack/core/command-handlers.c
    stack/core/command-queue.c
    stack/core/core.c
    stack/core/ingress.c
    stack/core/lifecycle.c
    stack/core/modules.c
    stack/core/pass.c

    stack/protocols/ipv4/arp.c
    stack/protocols/ipv4/icmp.c
    stack/protocols/ipv4/ipv4.c
    stack/protocols/tcp/assembly.c
    stack/protocols/tcp/congestion.c
    stack/protocols/tcp/input.c
    stack/protocols/tcp/options.c
    stack/protocols/tcp/output.c
    stack/protocols/tcp/tcp.c
    stack/protocols/tcp/timer.c
    stack/protocols/transport/ports.c
    stack/protocols/udp/receive.c
    stack/protocols/udp/send.c
    stack/protocols/udp/udp.c

    stack/routing/output/neighbor.c
    stack/routing/output/output.c
    stack/routing/output/output-select.c
    stack/routing/output/output-send.c
    stack/routing/tables/address.c
    stack/routing/tables/interface.c
    stack/routing/tables/route.c

    stack/wire/bridge/bridge.c
    stack/wire/bridge/ports.c
    stack/wire/bridge/rx.c
    stack/wire/bridge/tx.c
    stack/wire/bridge/tx-results.c
    stack/wire/link/ethernet.c

    runtime/adapters.c
    runtime/config.c
    runtime/interfaces.c
    runtime/latency.c
    runtime/protocols.c
    runtime/random.c
    runtime/runtime.c
    runtime/worker.c

    main.c
    netconfig.c
)
add_dependencies(netd service_servers contract_clients)
deploy_file_to_initrd(netd "services" netd.yaml)

# Live DMA-pool registration is for trusted development images until Vali has
# authenticated IPC peers, per-peer SHM grants and protected DMA pins.
option(VALI_NET_ADAPTER_TESTS "Boot netadapter fake and IPC regression tests (trusted test images only)" OFF)
option(VALI_VIRTIO_NET_TESTS "Boot real Virtio network acceptance tests" OFF)
if (VALI_VIRTIO_NET_TESTS AND VALI_NET_ADAPTER_TESTS)
    message(FATAL_ERROR "Select either fake or Virtio network tests; they own the same netd hooks")
endif ()

option(VALI_NET_TESTS "Run socket regression tests at boot (QEMU/test images only)" OFF)
if (VALI_NET_TESTS)
    add_service_target(nettest "" ../../testing/net_socket_test.c)
    add_dependencies(nettest service_clients)
    add_custom_target(nettest_deploy ALL
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:nettest>" "${VALI_PATH_DEPLOY_SYSTEM_SRV}"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/testing/nettest.yaml" "${VALI_PATH_DEPLOY_SYSTEM_SRV}"
        DEPENDS nettest
        VERBATIM
    )
else ()
    # Do not leave the opt-in service in images after switching tests off.
    file(REMOVE "${VALI_PATH_DEPLOY_SYSTEM_SRV}/nettest.dll"
                "${VALI_PATH_DEPLOY_SYSTEM_SRV}/nettest.yaml")
endif ()

# The fake is a separate process. The test workload runs in netd so it exercises
# the production generated client, worker, session engine and kernel SHM pools.
if (VALI_NET_ADAPTER_TESTS)
    target_compile_definitions(netd PRIVATE VALI_NET_ADAPTER_TESTS)
    target_include_directories(netd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_sources(netd PRIVATE ../../testing/netadapter/ipc_test.c)
    set(FAKE_BINDING ${CMAKE_BINARY_DIR}/protocols/ctt_netadapter_service_server.c)
    set_source_files_properties(${FAKE_BINDING} PROPERTIES GENERATED TRUE)
    add_service_target(netadapter_fake "" ../../testing/netadapter/fake.c ${FAKE_BINDING})
    add_dependencies(netadapter_fake contract_servers)
    add_custom_target(netadapter_fake_deploy ALL
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:netadapter_fake>" "${VALI_PATH_DEPLOY_SYSTEM_SRV}"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/testing/netadapter/fake.yaml"
            "${VALI_PATH_DEPLOY_SYSTEM_SRV}/netadapter_fake.yaml"
        DEPENDS netadapter_fake VERBATIM)
else ()
    file(REMOVE "${VALI_PATH_DEPLOY_SYSTEM_SRV}/netadapter_fake.dll"
                "${VALI_PATH_DEPLOY_SYSTEM_SRV}/netadapter_fake.yaml")
endif ()

# The guest side of the UDP socket test (testing/net/udp_boot.py). It exists
# only in images with the socket tests. The runner gives the guest its address
# through the DHCP client of netd.
if (VALI_NET_TESTS)
    add_service_target(udptest "" ../../testing/net/udp_guest.c)
    add_dependencies(udptest service_clients)
    add_custom_target(udptest_deploy ALL
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:udptest>" "${VALI_PATH_DEPLOY_SYSTEM_SRV}"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_SOURCE_DIR}/testing/net/udptest.yaml" "${VALI_PATH_DEPLOY_SYSTEM_SRV}"
        DEPENDS udptest
        VERBATIM
    )
else ()
    file(REMOVE "${VALI_PATH_DEPLOY_SYSTEM_SRV}/udptest.dll"
                "${VALI_PATH_DEPLOY_SYSTEM_SRV}/udptest.yaml")
endif ()

if (VALI_VIRTIO_NET_TESTS)
    target_compile_definitions(netd PRIVATE VALI_VIRTIO_NET_TESTS)
    target_include_directories(netd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_sources(netd PRIVATE ../../testing/netadapter/virtio_ipc_test.c)
endif ()
