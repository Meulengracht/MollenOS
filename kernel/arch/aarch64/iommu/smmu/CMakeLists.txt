# Layer 6 (generic): Arm SMMU boot hooks, unit management, and PCI DMA policy.
add_subdirectory(stage2)
add_subdirectory(discovery)
add_subdirectory(v3)
add_subdirectory(mmu500)

set(ARM64_SMMU_SOURCES
    iommu.c
)

set(ARM64_SMMU_DEPENDS
    vali-arm64-cpu
    vali-arm64-platform
    vali-arm64-memory
    vali-arm64-smmu-discovery
    vali-arm64-smmu-table
    vali-arm64-smmu-v3
    vali-arm64-smmu-mmu500
)

if (VALI_BUILD_FEATURE_ACPI)
    list(APPEND ARM64_SMMU_SOURCES units.c pci-dma.c)
    list(APPEND ARM64_SMMU_DEPENDS vali-arm64-iort)
endif ()

add_arm64_module(vali-arm64-smmu LAYER 6
    SOURCES
        ${ARM64_SMMU_SOURCES}
    DEPENDS
        ${ARM64_SMMU_DEPENDS}
)

if (VALI_BUILD_FEATURE_ACPI)
    target_compile_definitions(vali-arm64-smmu PRIVATE VALI_ARM64_SMMU)
endif ()
