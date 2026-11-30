enable_language(C)

# Configure include paths
include_directories (
    ${CMAKE_BINARY_DIR}
    ${CMAKE_BINARY_DIR}/protocols
)

set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_netadapter_service_client.c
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

    sockets/domains/bt.c
    sockets/domains/domains.c
    sockets/domains/internet.c
    sockets/domains/local.c
    sockets/domains/unspec.c
    sockets/manager.c
    sockets/socket.c

    stack/bridge/bridge.c
    stack/bridge/egress.c
    stack/bridge/ports.c
    stack/bridge/rx.c
    stack/bridge/tx.c
    stack/bridge/tx-results.c

    stack/core/command-handlers.c
    stack/core/command-queue.c
    stack/core/core.c
    stack/core/ingress.c
    stack/core/lifecycle.c
    stack/core/modules.c
    stack/core/pass.c

    stack/ipv4/arp.c
    stack/ipv4/icmp.c
    stack/ipv4/ipv4.c

    stack/link/ethernet.c

    # Nothing in netd adds the operation engine yet. It is built so the target
    # compiler keeps checking it.
    stack/operations/endpoint.c
    stack/operations/engine.c
    stack/operations/operation.c
    stack/operations/passes.c

    stack/output/neighbor.c
    stack/output/output.c
    stack/output/output-attempt.c
    stack/output/output-select.c

    stack/packet/builder.c
    stack/packet/checksum.c
    stack/packet/context.c
    stack/packet/cursor.c
    stack/packet/metadata.c
    stack/packet/packet.c
    stack/packet/storage.c

    stack/runtime/backend.c
    stack/runtime/config.c
    stack/runtime/protocols.c
    stack/runtime/runtime.c
    stack/runtime/worker.c

    stack/tables/address.c
    stack/tables/interface.c
    stack/tables/route.c

    stack/types/netaddr.c

    stack/util/indexlist.c
    stack/util/ring.c
    stack/util/scheduler.c
    stack/util/slot.c
    stack/util/timer.c

    main.c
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

# netd has no DHCP client yet. The ping test needs an address, so trusted test
# images can give the first interface a fixed one. See testing/net/static_ipv4.c.
option(VALI_NET_STATIC_IPV4_TEST "Give the first network interface the address 10.0.2.15/24 (trusted test images only)" OFF)
if (VALI_NET_STATIC_IPV4_TEST AND (VALI_NET_ADAPTER_TESTS OR VALI_VIRTIO_NET_TESTS))
    message(FATAL_ERROR "The fixed IPv4 address needs the packet stack, which a build with an adapter test suite does not start")
endif ()
if (VALI_NET_STATIC_IPV4_TEST)
    target_compile_definitions(netd PRIVATE VALI_NET_STATIC_IPV4_TEST)
    target_include_directories(netd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_sources(netd PRIVATE ../../testing/net/static_ipv4.c)
endif ()

if (VALI_VIRTIO_NET_TESTS)
    target_compile_definitions(netd PRIVATE VALI_VIRTIO_NET_TESTS)
    target_include_directories(netd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_sources(netd PRIVATE ../../testing/netadapter/virtio_ipc_test.c)
endif ()
