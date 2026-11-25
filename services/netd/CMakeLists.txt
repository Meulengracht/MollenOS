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
    adapters/adapter.c
    adapters/adapters.c
    adapters/buffers.c
    adapters/client.c
    adapters/events.c
    adapters/rx.c
    adapters/tx.c
    adapters/queue.c
    adapters/requests.c
    adapters/scheduler.c

    adapterqueue/adapterqueue.c
    adapterqueue/egress.c
    adapterqueue/lifecycle.c
    adapterqueue/rx.c
    adapterqueue/tx.c

    ipv4/arp.c
    ipv4/icmp.c
    ipv4/ipv4.c

    link/ethernet.c

    net/address.c
    net/interface.c
    net/output.c
    net/output-attempt.c
    net/output-select.c
    net/route.c

    operations/endpoint.c
    operations/operation.c
    operations/worker.c

    packet/builder.c
    packet/checksum.c
    packet/context.c
    packet/cursor.c
    packet/metadata.c
    packet/packet.c
    packet/storage.c

    sockets/domains/bt.c
    sockets/domains/domains.c
    sockets/domains/internet.c
    sockets/domains/local.c
    sockets/domains/unspec.c
    sockets/manager.c
    sockets/socket.c

    stack/command-handlers.c
    stack/command-queue.c
    stack/protocols.c
    stack/reconcile.c
    stack/runtime.c
    stack/sources.c
    stack/stack.c

    types/netaddr.c

    util/indexlist.c
    util/nettime.c
    util/ring.c
    util/slot.c
    util/timer.c
    util/work.c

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
