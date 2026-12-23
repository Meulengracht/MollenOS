# vali Broadcom BSC I2C controller driver

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_i2c_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

# The I2C controllers behind the DDC lines of the HDMI ports of the Raspberry
# Pi 4 and 5, bound through the device tree (stage 1b of
# docs/display-modes-hotplug-design.md). Like the GENI driver it is built on
# every architecture, and its manifest only matches the two controllers.
add_module_target(brcmstb-i2c "" ${GENERATED_SOURCES}
    device.c
    engine.c
)
add_dependencies(brcmstb-i2c contract_servers)
target_include_directories(brcmstb-i2c PRIVATE ${CMAKE_BINARY_DIR}/protocols)
target_link_libraries(brcmstb-i2c PRIVATE i2c-common platform-common)

# The manifest goes into every ramdisk, as that of the GENI driver does. It
# only matches the two DDC controllers of the Raspberry Pi 4 and 5.
deploy_file_to_initrd(brcmstb-i2c "modules" brcmstb-i2c.yaml)
