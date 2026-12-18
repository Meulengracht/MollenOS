# Layer 6 (child of smmu/discovery): Device Tree to SMMU table reader.
add_arm64_module(vali-arm64-smmu-devicetree LAYER 6
    SOURCES
        discover.c
        route.c
        unit.c
    DEPENDS
        vali-arm64-platform
        vali-arm64-devicetree
        vali-arm64-smmu-table
        vali-fdt-dma
)
