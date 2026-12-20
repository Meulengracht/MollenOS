if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_BrcmstbGpio)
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
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

# The Broadcom STB GPIO driver: the GPIO blocks of the BCM2712, offered to
# deviced as GPIO controllers.
add_module_target(brcmstb-gpio ""
    ${ADDITONAL_SOURCES}

    device.c
    gio.c
    main.c
)
add_dependencies(brcmstb-gpio contract_servers)
target_link_libraries(brcmstb-gpio PRIVATE platform-common)
deploy_file_to_initrd(brcmstb-gpio "modules" brcmstb-gpio.yaml)
