# Layer 6 (RPi): BCM2712 IOMMU backend and ArchIommu* hooks.
add_arm64_module(vali-arm64-bcm2712 LAYER 6
    SOURCES
        cache.c
        devicetree.c
        fault.c
        hooks.c
        table.c
        unit.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-fdt-dma
)
