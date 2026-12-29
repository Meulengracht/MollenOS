
set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/sys_file_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_mount_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_process_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_library_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_socket_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_device_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_client.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_library(libos-services STATIC
    ${GENERATED_SOURCES}
    file.c
    file_transfer.c
    fileview.c
    lookup.c
    mount.c
    net.c
    path.c
    process.c
    shared_objects.c
    syslog.c
)
add_dependencies(libos-services service_clients contract_clients)
target_compile_definitions(libos-services PRIVATE -D__OSLIB_C_IMPLEMENTATION)
target_include_directories(libos-services PRIVATE
        ../../libc/include
        ../include
)
target_link_libraries(libos-services PUBLIC gracht_static libds)
