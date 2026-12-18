# Layer 3: Power State Coordination Interface (PSCI) firmware calls.
add_arm64_module(vali-arm64-psci LAYER 3
    SOURCES psci.c
    DEPENDS vali-arm64-cpu vali-arm64-platform)
