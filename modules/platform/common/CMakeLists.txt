if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_PlatformCommon)
endif ()

enable_language(C)

# Shared controller-device host for platform drivers. Holds the device list,
# two-lock serving boundary, setup/teardown order, and protocol registration.
add_library(platform-common STATIC
    controller-host.c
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
        ../../../librt/libgracht/include
        ../../../librt/libddk/include
        ../../../librt/libds/include
        ../../../librt/libc/include
)
