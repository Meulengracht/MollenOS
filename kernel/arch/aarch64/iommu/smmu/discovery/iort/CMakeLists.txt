# Layer 6 (child of smmu/discovery, ACPI only): IORT catalogue to SMMU table reader.
add_arm64_module(vali-arm64-smmu-iort LAYER 6
    SOURCES
        iort.c
    DEPENDS
        vali-arm64-platform
        vali-arm64-iort
        vali-arm64-smmu-table
)
