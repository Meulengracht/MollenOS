if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_QcomTlmm)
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

# The Qualcomm TLMM driver (QCOM0F0C): tells deviced which GIC line carries
# a GpioInt pin and sets up the PDC pin of that line
# (docs/acpi-input-design.md, stage N4).
add_module_target(qcom-tlmm ""
    ${ADDITONAL_SOURCES}

    device.c
    route.c
)
add_dependencies(qcom-tlmm contract_servers)
target_link_libraries(qcom-tlmm PRIVATE platform-common)
deploy_file_to_initrd(qcom-tlmm "modules" qcom-tlmm.yaml)
