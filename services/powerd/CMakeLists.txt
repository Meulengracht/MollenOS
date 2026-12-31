set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/sys_power_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/sys_file_service_client.c
)
set_source_files_properties ( ${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE )

add_service_target(powerd ""
    ${ADDITONAL_SOURCES}
    main.c
    shutdown.c
    supply.c
)
target_include_directories(powerd PRIVATE
    ${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_CURRENT_SOURCE_DIR}
)
add_dependencies(powerd service_servers service_clients)
deploy_file_to_initrd(powerd "services" powerd.yaml)
