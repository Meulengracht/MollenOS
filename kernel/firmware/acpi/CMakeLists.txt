project (vali-kernel-acpi)
enable_language (C)

# Add any sub-projects
add_subdirectory(hpet)

# The kernel only reads static tables. deviced runs the AML interpreter
# (docs/acpi-device-bus-design.md).
add_kernel_library (vali-core-acpi ""
    init.c
    madt.c
    sleep.c
    tables.c
)
