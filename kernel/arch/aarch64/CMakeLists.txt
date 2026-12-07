# aarch64 uses Clang for assembling
enable_language(ASM)

# The GIC port currently acknowledges one active interrupt per CPU and keeps
# DAIF.I masked throughout handling. Nested handling needs its own token stack.
if (VALI_ENABLE_NESTED_IRQS)
    message(FATAL_ERROR "AArch64 does not yet support VALI_ENABLE_NESTED_IRQS")
endif ()

set (AARCH64_SOURCES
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
    common/gicv2.c
    common/gicv3.c
    common/gic-table.c
    common/gic-wait.c
    common/timer.c
    common/output.c
    common/uart-pl011.c

    smmu/discovery.c
    smmu/iommu.c
    smmu/stage2-format.c
    smmu/unit-common.c
    smmu/v3/unit.c
    smmu/v3/queue.c
    smmu/v3/fault.c
    smmu/v3/table.c
    smmu/v3/stream.c
    smmu/mmu500/unit.c
    smmu/mmu500/context.c
    smmu/mmu500/fault.c
    smmu/mmu500/table.c
    smmu/mmu500/stream.c
    smmu/devicetree.c
    smmu/devicetree-route.c
    smmu/devicetree-unit.c

    devicetree/gic-interrupt.c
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
        rpi/power.c
    )
else ()
    # Only generic builds have interrupt table slots for LPIs (arch.h), so the
    # LPI tables of the GICv3 backend are built here and not with gicv3.c.
    # The ITS units raise LPIs, so they are built next to them. RPi builds
    # have no ITS.
    list (APPEND AARCH64_SOURCES common/platform.c common/power-psci.c common/gicv3-lpi.c
        common/its.c common/its-commands.c common/its-device.c)
endif ()

if (VALI_BUILD_FEATURE_ACPI)
    list(APPEND AARCH64_SOURCES acpi/platform.c
        acpi/memory.c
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
        acpi/pci-irq.c
        
        smmu/iort.c
    )
endif ()

# The Qualcomm GENI UART console is checked and enabled by the root CMakeLists.
if (VALI_ARM64_GENI_CONSOLE)
    list(APPEND AARCH64_SOURCES common/uart-geni.c)
endif ()


add_kernel_library(vali-aarch64 "" ${AARCH64_SOURCES})

if (VALI_ARM64_GENI_CONSOLE)
    target_compile_definitions(vali-aarch64 PRIVATE VALI_ARM64_GENI_CONSOLE)
endif ()


# The SMMU code decodes device-tree DMA ranges on every platform. The device pool
# scan does so on device-tree platforms.
target_link_libraries(vali-aarch64 PRIVATE vali-fdt-dma)
