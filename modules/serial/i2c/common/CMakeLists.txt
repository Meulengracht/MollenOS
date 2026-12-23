# vali shared I2C library

# The side of the I2C contract that every I2C controller driver shares. It
# includes the generated header of the contract, and the module that links it
# compiles the generated server.
add_library(i2c-common STATIC
    i2c-controller.c
    i2c-service.c
)

set_target_properties(i2c-common
    PROPERTIES
        COMPILE_FLAGS "-Wno-address-of-packed-member"
)
target_link_libraries(i2c-common PUBLIC gracht libds libddk c librt)
target_include_directories(i2c-common
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE
        ${CMAKE_BINARY_DIR}/protocols
)
add_dependencies(i2c-common contract_servers)
