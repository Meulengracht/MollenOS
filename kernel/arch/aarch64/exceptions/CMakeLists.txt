# Layer 7: Exception vector table and synchronous exception handling.
add_arm64_module(vali-arm64-exceptions LAYER 7
    SOURCES
        vectors.S
        exceptions.c
    DEPENDS
        vali-arm64-cpu
        vali-arm64-memory
        vali-arm64-timer
)
