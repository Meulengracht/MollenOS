project (vali-kernel-x86)
enable_language (C)

if ("${VALI_ARCH}" STREQUAL "i386")
    add_subdirectory(x32)
    include_directories(x32)
else ()
    add_subdirectory(x64)
    include_directories(x64)
endif ()

add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/smp_trampoline.c
    COMMAND ${CMAKE_BINARY_DIR}/tools/host/bin/file2c ${VALI_PATH_DEPLOY}/ap.sys ${CMAKE_BINARY_DIR}/smp_trampoline.c __GlbTramplineCode
    DEPENDS file2c ap ${VALI_PATH_DEPLOY}/ap.sys
)

# The shared ACPICA layer calls the architecture hook only in ACPI builds.
set(X86_ACPI_SOURCES)
if (VALI_BUILD_FEATURE_ACPI)
    list(APPEND X86_ACPI_SOURCES components/acpi.c components/acpi-pci.c)
endif ()

# The x86 IOMMU code is built for AMD64 only.
# i386 keeps the stub hooks in components/iommu.c. AMD64 always compiles
# iommu/units.c, but the hooks only call it with VALI_X86_IOMMU.
set(X86_IOMMU_SOURCES)
if ("${VALI_ARCH}" STREQUAL "amd64")
    list(APPEND X86_IOMMU_SOURCES
        iommu/dmar.c
        iommu/units.c
        iommu/vtd/context.c
        iommu/vtd/fault.c
        iommu/vtd/queue.c
        iommu/vtd/table.c
        iommu/vtd/unit.c
    )
endif ()

add_kernel_library(vali-x86 ""
        ${X86_ACPI_SOURCES}
        ${X86_IOMMU_SOURCES}
        ${CMAKE_BINARY_DIR}/smp_trampoline.c
        components/cmos.c
        components/cpu.c
        components/device.c
        components/io.c
        components/iommu.c
        components/memory.c
        components/memory-map.c
        components/mp.c
        components/output.c
        components/pit.c
        components/power.c
        components/rtc.c
        components/smbios.c
        components/smp.c
        components/thread.c
        components/timers.c
        components/tsc.c

        interrupts/api.c
        interrupts/exceptions.c
        interrupts/gsiv.c
        interrupts/init.c
        interrupts/tss.c
        interrupts/apic/apichandlers.c
        interrupts/apic/apichelpers.c
        interrupts/apic/apicinit.c
        interrupts/apic/apicio.c
        interrupts/apic/apicipi.c
        interrupts/apic/apictimer.c
        interrupts/pic/pic.c

        idt_stubs.c
)

if (VALI_X86_IOMMU AND "${VALI_ARCH}" STREQUAL "amd64")
    target_compile_definitions(vali-x86 PRIVATE VALI_X86_IOMMU)
endif ()
