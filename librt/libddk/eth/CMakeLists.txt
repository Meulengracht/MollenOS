# Common Ethernet driver framework library.

set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_netadapter_service_server.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_ddk_library (ddk-eth
    SOURCES
        ${GENERATED_SOURCES}
        firmware.c
        firmware-reset.c
        mdio.c
        phy.c
        phy-broadcom.c
        dma.c
        netadapter.c
        pools.c
        session.c
        requests.c
        events.c
)
add_dependencies (ddk-eth contract_servers)
# Match libusb/ddk-system: keep non-exported RT targets out of ddk_targets.
target_link_libraries (ddk-eth PUBLIC ddk-system)
target_include_directories (ddk-eth
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/protocols>"
    PRIVATE
        ../../libgracht/include
        ../../libds/include
        ../../libos/include
        ../../libc/include
)

option (VALI_ETHERNET_DIAGNOSTICS "Log Ethernet initialization and packet diagnostics" OFF)
if (VALI_ETHERNET_DIAGNOSTICS)
    target_compile_definitions (ddk-eth PUBLIC VALI_ETHERNET_DIAGNOSTICS=1)
endif ()
