# vali Qualcomm GENI I2C controller driver

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_i2c_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

# The I2C controllers in the GENI serial engines of Qualcomm SoCs, bound
# through ACPI (stage N5 of docs/acpi-input-design.md). Like the PL011
# driver it is built on every architecture, and its manifest only matches
# QCOM0F10 devices.
add_module_target(qcom-geni-i2c "" ${GENERATED_SOURCES}
    controller.c
    engine.c
    interrupt.c
    main.c
    timing.c
)
add_dependencies(qcom-geni-i2c contract_servers service_clients)
target_include_directories(qcom-geni-i2c PRIVATE ${CMAKE_BINARY_DIR}/protocols)
target_link_libraries(qcom-geni-i2c PRIVATE i2c-common)

deploy_file_to_initrd(qcom-geni-i2c "modules" qcom-geni-i2c.yaml)
