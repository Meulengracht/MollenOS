if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../cmake/SetupEnvironment.cmake)
    project(ValiStorageModules)
endif ()

# build storage modules
add_subdirectory(hid-common)
add_subdirectory(hid-usb)
add_subdirectory(hid-i2c)

# if ps2 has been requested
if (VALI_BUILD_FEATURE_PS2)
    add_subdirectory(ps2)
endif ()
