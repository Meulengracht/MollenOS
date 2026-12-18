# Layer 4: ACPI table readers (FADT, MADT, GTDT, SPCR) and IORT child module.
add_subdirectory(iort)

add_arm64_module(vali-arm64-acpi LAYER 4
    SOURCES
        read.c
        tables.c
        madt.c
        gtdt.c
        fadt.c
        spcr.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-iort
)

if (VALI_ARM64_GENI_CONSOLE)
    target_compile_definitions(vali-arm64-acpi PRIVATE VALI_ARM64_GENI_CONSOLE)
endif ()
