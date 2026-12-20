if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_BrcmSoc)
endif ()

enable_language(C)

# Configure include paths
include_directories (
    ${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_CURRENT_BINARY_DIR}
    ../../../librt/libgracht/include
    ../../../librt/libddk/include
    ../../../librt/libds/include
    ../../../librt/libc/include
)

set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_clock_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_gpio_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_power_domain_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_reset_service_server.c
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

# The driver for the register blocks of the Broadcom SoC of the Raspberry Pi 4
# and 5 (BCM2711, BCM2712). It serves the GPIO blocks of the BCM2712 as GPIO
# controllers, the HDMI dvp blocks as reset and clock controllers, and the
# power management blocks as power domain and reset controllers.
add_module_target(brcm-soc ""
    ${ADDITONAL_SOURCES}

    device.c
    dvp.c
    gio.c
    main.c
    pm.c
    service.c
)
add_dependencies(brcm-soc contract_servers)
target_link_libraries(brcm-soc PRIVATE platform-common)
deploy_file_to_initrd(brcm-soc "modules" brcm-soc.yaml)
