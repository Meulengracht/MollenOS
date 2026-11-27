if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../cmake/SetupEnvironment.cmake)
    project(ValiPlatformModules)
endif ()

# Drivers for board parts that other devices depend on. Like the GENET
# driver, they are built on every architecture. Their manifests match by
# device tree compatible only, so on a board without that hardware they are
# never loaded.
add_subdirectory(brcmstb-gpio)
add_subdirectory(rpi-firmware)
