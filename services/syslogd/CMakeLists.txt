enable_language(C)

# Configure include paths
include_directories (
    ${CMAKE_BINARY_DIR}
    ${CMAKE_BINARY_DIR}/protocols
)

set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_display_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_serial_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_log_service_server.c
)
set_source_files_properties ( ${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE )

add_service_target(syslogd ""
    ${ADDITONAL_SOURCES}
    console/console.c
    console/fb.c
    console/font.c
    console/text.c
    main.c
    reader.c
    screen.c
    screen_session.c
    serial.c
)
add_dependencies(syslogd service_servers service_clients contract_clients)
deploy_file_to_initrd(syslogd "services" syslogd.yaml)
