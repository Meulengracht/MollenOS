# Layer 6 (child of smmu): Arm MMU-500 (SMMUv2) backend and read-only firmware check.
set(ARM64_SMMU_MMU500_SOURCES
    unit.c
    context.c
    fault.c
    table.c
    stream.c
)

if (VALI_BUILD_FEATURE_ACPI)
    list(APPEND ARM64_SMMU_MMU500_SOURCES fwstate.c)
endif ()

add_arm64_module(vali-arm64-smmu-mmu500 LAYER 6
    SOURCES
        ${ARM64_SMMU_MMU500_SOURCES}
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-arm64-smmu-stage2
)
