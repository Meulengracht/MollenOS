# Layer 1: CPU registers, per-CPU storage, polling, MMIO, and cache helpers.
add_arm64_module(vali-arm64-cpu LAYER 1
    SOURCES cpu.c poll.c io.c cache.S fp.S)
