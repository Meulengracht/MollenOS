enable_language(C)

# Shared header paths
add_library(deviced-headers INTERFACE)
target_link_libraries(deviced-headers INTERFACE vali-fdt-headers)
target_include_directories(deviced-headers INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# include subdirectories
add_subdirectory(bus)
add_subdirectory(core)
add_subdirectory(dependency)
add_subdirectory(firmware)

set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/sys_device_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/sys_power_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_process_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_gpio_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_clock_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_pins_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_reset_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_power_domain_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_firmware_service_client.c
)
set_source_files_properties ( ${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE )

add_service_target(deviced "" ${ADDITONAL_SOURCES} main.c)
target_link_libraries(deviced PRIVATE
    deviced-headers
    deviced-core
    deviced-dependency
    deviced-firmware
    deviced-legacy
    deviced-pci
)
if (VALI_BUILD_FEATURE_RPI)
    target_link_libraries(deviced PRIVATE deviced-rp1)
endif ()
if (VALI_BUILD_FEATURE_DEVICETREE)
    target_link_libraries(deviced PRIVATE deviced-platform)
endif ()
if (VALI_BUILD_FEATURE_ACPI)
    target_link_libraries(deviced PRIVATE deviced-acpi deviced-acpi-bus libacpi-user)
endif ()
add_dependencies(deviced service_servers service_clients contract_clients)
deploy_file_to_initrd(deviced "services" deviced.yaml)
