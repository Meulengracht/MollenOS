# Layer 7: Secondary core bring-up, entry trampoline, and feature intersection.
add_arm64_module(vali-arm64-smp LAYER 7
    SOURCES
        smp.c
        secondary.S
    DEPENDS
        vali-arm64-cpu
        vali-arm64-platform
        vali-arm64-memory
        vali-arm64-psci
        vali-arm64-timer
        vali-arm64-interrupts
)
