# vali DesignWare I2C controller driver

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_i2c_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

# The I2C controllers of Intel PC chipsets, bound as PCI functions (stage T3 of
# docs/x86-i2c-touchpad-design.md). Like the other two I2C drivers it is built on every
# architecture, and its manifest only matches the chipsets it knows.
add_module_target(designware-i2c "" ${GENERATED_SOURCES}
    controller.c
    engine.c
    interrupt.c
    main.c
    timing.c
    transfer.c
)
add_dependencies(designware-i2c contract_servers service_clients)
target_include_directories(designware-i2c PRIVATE ${CMAKE_BINARY_DIR}/protocols)
target_link_libraries(designware-i2c PRIVATE i2c-common)

deploy_file_to_initrd(designware-i2c "modules" designware-i2c.yaml)
