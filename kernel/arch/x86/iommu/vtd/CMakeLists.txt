# Layer 6 (child of iommu): Intel VT-d hardware backend (AMD64 only).
add_x86_module(vali-x86-vtd LAYER 6
    SOURCES
        context.c
        fault.c
        queue.c
        table.c
        unit.c
    DEPENDS
        vali-x86-cpu
        vali-x86-memory
)
