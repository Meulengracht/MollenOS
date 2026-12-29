# SD card layer: firmware description decoder, SD and MMC setup, sector I/O,
# storage adapter, slot state machine, published disk list with ctt_storage
# handlers, and slot teardown. Host modules (such as sdhci) link this library
# and drive hardware through the operations in ddk/sd/host.h.
#
# Because the storage adapter sends ctt_storage replies and disks.c holds the
# ctt_storage handlers, the generated ctt_storage server is built here. Host
# modules must not compile it a second time.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_storage_service_server.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_ddk_library (ddk-sd
    SOURCES
        ${GENERATED_SOURCES}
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
add_dependencies (ddk-sd contract_servers)
target_link_libraries (ddk-sd PUBLIC ddk-storage)
target_include_directories (ddk-sd
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/protocols>"
    PRIVATE
        ../../libgracht/include
        ../../libds/include
        ../../libos/include
        ../../libc/include
)
