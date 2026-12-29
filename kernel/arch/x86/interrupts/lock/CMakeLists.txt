# Layer 6 (shared child of interrupts): shared register lock and line/vector mapping.
add_x86_module(vali-x86-interrupt-lock LAYER 6 SHARED
    SOURCES
        lock.c
    DEPENDS
        vali-x86-cpu
)
