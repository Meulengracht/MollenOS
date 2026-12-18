# aarch64 uses Clang for assembling
enable_language(ASM)

# The GIC port currently acknowledges one active interrupt per CPU and keeps
# DAIF.I masked throughout handling. Nested handling needs its own token stack.
if (VALI_ENABLE_NESTED_IRQS)
    message(FATAL_ERROR "AArch64 does not yet support VALI_ENABLE_NESTED_IRQS")
endif ()

set (AARCH64_SOURCES
    acpi/memory.c
    common/entry.S
    common/vectors.S
    common/fp.S
    common/cache.S
    common/usercopy.S
    common/exceptions.c
    common/cpu.c
    common/io.c
    common/smp.c
    common/psci.c
    common/secondary.S
    common/thread.c
    common/memory.c
    common/boot-memory.c
    common/device-pool.c
    common/device.c
    common/interrupts.c
    common/interrupt-gsiv.c
    common/gicv2.c
    common/gicv3.c
    common/gic-table.c
    common/gic-wait.c
    common/timer.c
    common/output.c
    common/uart-pl011.c

    devicetree/gic-interrupt.c

    iommu/smmu/discovery.c
    iommu/smmu/stage2-format.c
    iommu/smmu/v3/unit.c
    iommu/smmu/v3/queue.c
    iommu/smmu/v3/fault.c
    iommu/smmu/v3/table.c
    iommu/smmu/v3/stream.c
    iommu/smmu/mmu500/unit.c
    iommu/smmu/mmu500/context.c
    iommu/smmu/mmu500/fault.c
    iommu/smmu/mmu500/table.c
    iommu/smmu/mmu500/stream.c
    iommu/smmu/devicetree/discover.c
    iommu/smmu/devicetree/route.c
    iommu/smmu/devicetree/unit.c
)

# RPi uses device-tree discovery and adds its SoC interrupt controllers. The
# device pool scan reads the device tree, so only device-tree platforms build it.
if (VALI_PLATFORM STREQUAL "rpi")
    list (APPEND AARCH64_SOURCES
        devicetree/device-pool-fdt.c
        devicetree/platform.c
        devicetree/serial-console.c

        rpi/interrupts.c
        rpi/mip.c
        rpi/mip-firmware.c
        rpi/bcm2711-msi.c
        rpi/bcm2711-msi-firmware.c
        rpi/brcm-l2.c
        rpi/brcm-l2-firmware.c
        rpi/power.c
        rpi/device-pool-size.c
    )
else ()
    # Only generic builds have interrupt table slots for LPIs (arch.h), so the
    # LPI tables of the GICv3 backend are built here and not with gicv3.c.
    # The ITS units raise LPIs, so they are built next to them. RPi builds
    # have no ITS.
    list (APPEND AARCH64_SOURCES common/platform.c common/power-psci.c common/gicv3-lpi.c
        common/its.c common/its-commands.c common/its-device.c common/device-pool-size.c
        iommu/smmu/iommu.c)
endif ()

if (VALI_BUILD_FEATURE_ACPI)
    list(APPEND AARCH64_SOURCES acpi/platform.c
        acpi/spcr.c
        acpi/tables.c
        acpi/madt.c
        acpi/gtdt.c
        acpi/fadt.c
        acpi/iort.c
        acpi/iort-catalogue.c
        acpi/iort-dma.c
        acpi/iort-msi.c
        acpi/its-pci.c
        acpi/pci-dma.c
        
        iommu/smmu/iort.c
    )
endif ()

# The Qualcomm GENI UART console is checked and enabled by the root CMakeLists.
if (VALI_ARM64_GENI_CONSOLE)
    list(APPEND AARCH64_SOURCES common/uart-geni.c)
endif ()

# SMMU units in normal boots (docs/iommu-patch-4b.md). units.c adds the
# SMMUv3 units that the ACPI IORT describes to the shared boot unit list,
# which starts them (kernel/memory/dma/iommu/boot-units.c). units.c is part
# of every generic build with ACPI support, and there is no option to leave
# it out. Raspberry Pi builds, which use the device tree and have no IORT, do
# not have it. The build sets the private definition VALI_ARM64_SMMU for the
# sources that call into units.c.
# It does not read any CMake variable of that name, so an old VALI_ARM64_SMMU
# entry in a CMake cache has no effect.
set (VALI_ARM64_SMMU_NORMAL_BOOT OFF)
if (VALI_PLATFORM STREQUAL "generic" AND VALI_BUILD_FEATURE_ACPI)
    set (VALI_ARM64_SMMU_NORMAL_BOOT ON)
    # The read-only check of an MMU-500 that is not started (D20 of
    # docs/acpi-device-bus-design.md) answers for units.c only.
    list(APPEND AARCH64_SOURCES iommu/smmu/units.c iommu/smmu/mmu500/fwstate.c)
endif ()

add_kernel_library(vali-aarch64 "" ${AARCH64_SOURCES})

if (VALI_ARM64_SMMU_NORMAL_BOOT)
    target_compile_definitions(vali-aarch64 PRIVATE VALI_ARM64_SMMU)
endif ()

if (VALI_ARM64_GENI_CONSOLE)
    target_compile_definitions(vali-aarch64 PRIVATE VALI_ARM64_GENI_CONSOLE)
endif ()

# The SMMU code decodes device-tree DMA ranges on every platform. The device pool
# scan does so on device-tree platforms.
target_link_libraries(vali-aarch64 PRIVATE vali-fdt-dma)
