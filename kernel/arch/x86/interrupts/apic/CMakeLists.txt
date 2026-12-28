# Layer 6: Local APIC and I/O APIC drivers.
add_x86_module(vali-x86-apic LAYER 6
    SOURCES
        helpers.c
        init.c
        io.c
        ipi.c
        msi.c
        lapic.c
        ioapic.c
    DEPENDS
        vali-x86-cpu
        vali-x86-mp
        vali-x86-interrupt-lock
)
