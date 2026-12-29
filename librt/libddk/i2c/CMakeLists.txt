# Shared I2C controller contract adapter. The module that links it compiles
# the generated ctt_i2c_service_server.c stub.

include (${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake)

add_ddk_library (ddk-i2c
    SOURCES
        i2c-controller.c
        i2c-service.c
)
if (VALI_BUILD)
    add_dependencies (ddk-i2c contract_servers)
    # Match libusb/ddk-system: keep non-exported RT targets out of ddk_targets.
    target_link_libraries (ddk-i2c PUBLIC ddk-system)
    target_include_directories (ddk-i2c
        PRIVATE
            ${CMAKE_BINARY_DIR}/protocols
            ../../libgracht/include
            ../../libds/include
            ../../libos/include
            ../../libc/include
    )
endif ()
