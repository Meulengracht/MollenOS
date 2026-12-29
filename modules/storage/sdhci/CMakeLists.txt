if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_SDHCI)
endif ()

enable_language(C)

# Configure include paths
include_directories (
    ${CMAKE_BINARY_DIR}/protocols
    ${CMAKE_CURRENT_BINARY_DIR}
    ../../../librt/libgracht/include
    ../../../librt/libddk/include
    ../../../librt/libds/include
    ../../../librt/libc/include
)

set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

# The module holds the generic SDHCI engine, the controller variants
# (standard, BCM2711 and BCM2712) and the board hooks of PCI hosts and of
# device tree hosts such as the Raspberry Pi 4. The SD card layer is built
# once as the ddk-sd library (librt/libddk/sd) and linked in below. It holds
# the decoder of the slot's firmware description, SD card and MMC device setup,
# sector I/O, the storage adapter that publishes a ready card as a disk, and
# the slot that manages the card's life from detection to removal. ddk-sd also
# holds the generated ctt_storage server, so it is not listed here.
add_module_target(sdhci ""
    ${ADDITONAL_SOURCES}

    access.c
    adma.c
    bus.c
    capabilities.c
    controller.c
    diagnostics.c
    dma.c
    event.c
    interrupt.c
    main.c
    pci.c
    platform.c
    request.c
    tuning.c
    worker.c
    variants/bcm2711.c
    variants/bcm2712.c
    variants/standard.c
)
target_link_libraries(sdhci PRIVATE ddk-sd)
add_dependencies(sdhci contract_servers)
deploy_file_to_initrd(sdhci "modules" sdhci.yaml)
