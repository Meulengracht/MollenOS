if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_RpiFirmware)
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
    ${CMAKE_BINARY_DIR}/protocols/ctt_gpio_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_clock_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_firmware_service_server.c
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

# The Raspberry Pi firmware driver: the mailbox transport, the property
# layer, the GPIO expander and firmware clocks it offers to deviced, and the
# display stop request that deviced forwards for the scaler's driver.
add_module_target(rpi-firmware ""
    ${ADDITONAL_SOURCES}

    clock.c
    device.c
    display.c
    firmware.c
    gpio.c
    log.c
    mailbox.c
    property.c
)
add_dependencies(rpi-firmware contract_servers)
target_link_libraries(rpi-firmware PRIVATE platform-common)
deploy_file_to_initrd(rpi-firmware "modules" rpi-firmware.yaml)
