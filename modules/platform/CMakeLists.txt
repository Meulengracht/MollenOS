if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../cmake/SetupEnvironment.cmake)
    project(ValiPlatformModules)
endif ()

add_subdirectory(brcmstb-gpio)
add_subdirectory(qcom-tlmm)
add_subdirectory(rpi-firmware)
