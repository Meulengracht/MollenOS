add_kernel_library (vali-core-fw ""
    firmware.c
    paths.c
)

# add firmware subdirectories
if (VALI_BUILD_FEATURE_ACPI)
    add_subdirectory(acpi)
endif ()
add_subdirectory(devicetree)
