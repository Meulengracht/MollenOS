set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_input_service_server.c
)
set_source_files_properties ( ${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE )

set (MODULE_HEADERS
        hid.h
        hid_keycodes.h
)

# The report descriptor parser and the report handler are in the HID common
# library (../hid-common). This module is the USB transport.
add_module_target(hid ""
        ${MODULE_HEADERS}
        ${ADDITONAL_SOURCES}
        functions.c
        hid.c
        main.c
)
add_dependencies(hid contract_servers)
target_link_libraries(hid PRIVATE libusb hid-common)
deploy_file_to_initrd(hid "modules" hid.yaml)
