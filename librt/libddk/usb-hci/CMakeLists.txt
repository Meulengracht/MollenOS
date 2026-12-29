# Shared USB host controller manager, scheduler, transfer, and service helpers.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_usbhost_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_usbhub_service_server.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_ddk_library (ddk-usb-hci
    SOURCES
        ${GENERATED_SOURCES}
        manager.c
        service.c
        scheduler/scheduler.c
        scheduler/arena.c
        scheduler/chain.c
        scheduler/periodic.c
        scheduler/settings.c
        transfer/transfer.c
        transfer/dma.c
        transfer/bounce.c
        transfer/pipe.c
)
add_dependencies (ddk-usb-hci contract_servers)
target_link_libraries (ddk-usb-hci PUBLIC ddk-system libusb)
target_include_directories (ddk-usb-hci
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/protocols>"
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>"
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../libos/include>"
    PRIVATE
        ../../libgracht/include
        ../../libds/include
        ../../libc/include
)
