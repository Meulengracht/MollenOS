# vali HID over I2C transport

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_input_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_i2c_service_client.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

# The HID over I2C devices that ACPI describes (PNP0C50, ACPI0C50), stage N6
# of docs/acpi-input-design.md. The driver reads its devices through the
# I2C controller's driver (ctt_i2c) and gives their reports to the HID
# common library (../hid-common), as the USB transport (../hid-usb) does. Like
# the other ACPI-matched drivers it is built on every architecture, and its
# manifest only matches those IDs.
add_module_target(i2c-hid "" ${GENERATED_SOURCES}
    bus.c
    device.c
    events.c
    interrupt.c
    main.c
    protocol.c
)
add_dependencies(i2c-hid contract_servers contract_clients)
target_include_directories(i2c-hid PRIVATE ${CMAKE_BINARY_DIR}/protocols)
target_link_libraries(i2c-hid PRIVATE hid-common)

deploy_file_to_initrd(i2c-hid "modules" i2c-hid.yaml)
