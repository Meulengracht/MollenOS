# Layer 6 (shared child of gic, generic only): GICv3 LPI property/pending tables and ID pool.
add_arm64_module(vali-arm64-gic-lpi LAYER 6 SHARED
    SOURCES
        lpi.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
)
