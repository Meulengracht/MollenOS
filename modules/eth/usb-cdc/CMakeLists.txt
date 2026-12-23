# vali USB CDC ethernet driver (ECM)

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(usb-cdc "" ${GENERATED_SOURCES}
    main.c
    descriptors.c
    device.c
    ecm.c
    notify.c
    pipes.c
)
add_dependencies(usb-cdc contract_servers service_clients)
target_link_libraries(usb-cdc PRIVATE eth-common libusb)

deploy_file_to_initrd(usb-cdc "modules" usb-cdc.yaml)
