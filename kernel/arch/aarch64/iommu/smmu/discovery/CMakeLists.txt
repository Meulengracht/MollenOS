# Layer 6 (child of smmu): SMMU route lookup and firmware table readers.
add_subdirectory(table)
add_subdirectory(devicetree)

set(ARM64_SMMU_DISCOVERY_DEPENDS
    vali-arm64-platform
    vali-arm64-smmu-table
    vali-arm64-smmu-devicetree
)

if (VALI_BUILD_FEATURE_ACPI)
    add_subdirectory(iort)
    list(APPEND ARM64_SMMU_DISCOVERY_DEPENDS vali-arm64-smmu-iort)
endif ()

add_arm64_module(vali-arm64-smmu-discovery LAYER 6
    SOURCES
        discovery.c
    DEPENDS
        ${ARM64_SMMU_DISCOVERY_DEPENDS}
)
