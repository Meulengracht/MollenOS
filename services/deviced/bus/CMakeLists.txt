# include bus subdirectories
add_subdirectory(pci)
add_subdirectory(legacy)
if (VALI_BUILD_FEATURE_RPI)
    add_subdirectory(rp1)
endif ()
if (VALI_BUILD_FEATURE_DEVICETREE)
    add_subdirectory(platform)
endif ()
# The ACPI device bus, in builds with ACPI support.
if (VALI_BUILD_FEATURE_ACPI)
    add_subdirectory(acpi)
endif ()
