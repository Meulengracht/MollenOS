add_subdirectory(lock)
add_subdirectory(apic)
add_subdirectory(pic)

# Layer 6: x86 interrupt entry, line controllers, GSIV overrides, and core ID hook.
add_x86_module(vali-x86-interrupts LAYER 6
    SOURCES
        api.c
        entry.c
        gsiv.c
        init.c
        irqstate.c
        lines.c
    DEPENDS
        vali-x86-cpu
        vali-x86-interrupt-lock
        vali-x86-apic
        vali-x86-pic
)
