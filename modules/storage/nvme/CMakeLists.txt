if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_NVMe)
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
    ${CMAKE_BINARY_DIR}/protocols/ctt_storage_service_server.c
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

# Stage 2 of docs/nvme-driver-design.md: controller bring-up, one I/O queue
# pair, the namespace scan, the disks and reads.
add_module_target(nvme ""
    ${ADDITONAL_SOURCES}

    admin.c
    controller.c
    interrupt.c
    main.c
    namespace.c
    prp.c
    queue.c
    request.c
    worker.c
)
target_link_libraries(nvme PRIVATE ddk-storage)
add_dependencies(nvme contract_servers)
deploy_file_to_initrd(nvme "modules" nvme.yaml)
