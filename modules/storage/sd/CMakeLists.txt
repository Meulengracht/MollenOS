if (NOT DEFINED VALI_BUILD)
    cmake_minimum_required(VERSION 3.13.4)
    include(../../../cmake/SetupEnvironment.cmake)
    project(ValiModule_SD)
endif ()

enable_language(C)

# The SD card layer: the decoder of the slot's firmware description, SD card
# and MMC device setup, sector I/O, the storage adapter that publishes a ready
# card as a disk, the slot that owns the card's life from detection to
# removal, the list of published disks with the ctt_storage handlers, and the
# slot teardown a host module runs. It does not touch host registers. A host
# module (sdhci) links this library and drives the card through the
# operations in host.h.
#
# The storage adapter sends the ctt_storage replies and disks.c holds the
# ctt_storage handlers, so the generated ctt_storage server is built here.
# The host module that links this library must not compile it a second time.
set (ADDITONAL_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_storage_service_server.c
)
set_source_files_properties (${ADDITONAL_SOURCES} PROPERTIES GENERATED TRUE)

add_library(sd-common STATIC
    ${ADDITONAL_SOURCES}

    sd_setup.c
    card_identity.c
    disks.c
    firmware.c
    mmc_setup.c
    mmc_registers.c
    sd_registers.c
    sectors.c
    sequence.c
    setup.c
    slot.c
    slot_leaving.c
    slot_recovery.c
    storage.c
    storage_identity.c
    storage_registration.c
    teardown.c
)
add_dependencies(sd-common contract_servers)

# The module macro (add_module_target in modules/CMakeLists.txt) gives a
# module's own sources -Wno-address-of-packed-member and links gracht, libds,
# libddk, c and librt. The flag, the libraries and the include paths that
# sdhci/CMakeLists.txt sets are repeated here, so these sources build with the
# flags, definitions and include paths a module source gets.
set_target_properties(sd-common
    PROPERTIES
        COMPILE_FLAGS "-Wno-address-of-packed-member"
)
target_link_libraries(sd-common PUBLIC gracht libds libddk c librt)
target_include_directories(sd-common
    PUBLIC
        ${CMAKE_BINARY_DIR}/protocols
    PRIVATE
        ../../../librt/libgracht/include
        ../../../librt/libddk/include
        ../../../librt/libds/include
        ../../../librt/libc/include
)
