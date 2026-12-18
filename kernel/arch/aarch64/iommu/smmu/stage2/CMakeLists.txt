# Layer 6 (shared child of smmu): Arm stage-2 page table descriptor format.
add_arm64_module(vali-arm64-smmu-stage2 LAYER 6 SHARED
    SOURCES
        stage2-format.c
)
