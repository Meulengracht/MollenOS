# include bus subdirectories
add_subdirectory(pci)
add_subdirectory(legacy)
add_subdirectory(rp1)
add_subdirectory(platform)
# The ACPI device bus, in builds with ACPI support.
if (VALI_BUILD_FEATURE_ACPI)
    add_subdirectory(acpi)
endif ()
