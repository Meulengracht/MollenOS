if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_PlatformCommon)
endif ()

enable_language(C)

# Shared controller-device host for platform drivers. Holds the device list,
# two-lock serving boundary, setup/teardown order, and protocol registration,
# the module entry points and one adapter per controller contract. Each adapter is a file of its own, so a module links only the adapters of
# the contracts it serves: the generated server of a contract, which the
# module compiles, references the handlers of that adapter alone.
add_library(platform-common STATIC
    contract-clock.c
    contract-firmware.c
    contract-gpio.c
    contract-pins.c
    contract-power-domain.c
    contract-reset.c
    controller-host.c
    controller-module.c
)

set_target_properties(platform-common
    PROPERTIES
        COMPILE_FLAGS "-Wno-address-of-packed-member"
)
target_link_libraries(platform-common PUBLIC gracht libds libddk c librt)
target_include_directories(platform-common
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE
        ${CMAKE_BINARY_DIR}/protocols
        ../../../librt/libgracht/include
        ../../../librt/libddk/include
        ../../../librt/libds/include
        ../../../librt/libc/include
)

# The adapters include the generated contract headers.
add_dependencies(platform-common contract_servers)
