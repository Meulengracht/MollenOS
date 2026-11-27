# vali PL011 serial port driver

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_serial_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

# The PL011 UART: the register work, the port list, its interrupt and the
# serial contract it offers to clients.
add_module_target(pl011 "" ${GENERATED_SOURCES}
    buffer.c
    hardware.c
    interrupt.c
    main.c
    port.c
    service.c
)
add_dependencies(pl011 contract_servers service_clients)
target_include_directories(pl011 PRIVATE ${CMAKE_BINARY_DIR}/protocols)

deploy_file_to_initrd(pl011 "modules" pl011.yaml)
