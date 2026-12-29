# Layer 7: ACPI MADT/SRAT/RSDP hooks and PCI segment DMA query.
add_x86_module(vali-x86-acpi LAYER 7
    SOURCES
        acpi.c
        acpi-pci.c
    DEPENDS
        vali-x86-cpu
        vali-x86-apic
        vali-x86-interrupts
        vali-x86-interrupt-lock
        vali-x86-iommu
)

if (VALI_X86_IOMMU AND VALI_ARCH STREQUAL "amd64")
    target_compile_definitions(vali-x86-acpi PRIVATE VALI_X86_IOMMU)
endif ()
