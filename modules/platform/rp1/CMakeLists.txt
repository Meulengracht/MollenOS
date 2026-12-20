if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_Rp1)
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
    ${CMAKE_BINARY_DIR}/protocols/ctt_pins_service_server.c
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

# The RP1 driver: the clock block of the RP1 chip (Raspberry Pi 5, Compute
# Module 5), offered to deviced as a clock controller.
add_module_target(rp1 ""
    ${ADDITONAL_SOURCES}

    clocks.c
    device.c
    gpio.c
    main.c
    service.c
    steps.c
)
add_dependencies(rp1 contract_servers)
target_link_libraries(rp1 PRIVATE platform-common)
deploy_file_to_initrd(rp1 "modules" rp1.yaml)
