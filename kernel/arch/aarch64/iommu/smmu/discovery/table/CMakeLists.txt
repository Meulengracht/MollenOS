# Layer 6 (shared child of smmu/discovery): discovery table types and cleanup.
add_arm64_module(vali-arm64-smmu-table LAYER 6 SHARED
    SOURCES
        table.c
    DEPENDS
        vali-arm64-platform
)
