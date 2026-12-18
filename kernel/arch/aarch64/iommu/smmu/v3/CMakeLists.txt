# Layer 6 (child of smmu): Arm SMMUv3 backend.
add_arm64_module(vali-arm64-smmu-v3 LAYER 6
    SOURCES
        unit.c
        queue.c
        fault.c
        table.c
        stream.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-arm64-smmu-stage2
)
