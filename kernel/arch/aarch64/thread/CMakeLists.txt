# Layer 7: Architecture thread context creation, switching, and stack relocation.
add_arm64_module(vali-arm64-thread LAYER 7
    SOURCES
        thread.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-memory
)
