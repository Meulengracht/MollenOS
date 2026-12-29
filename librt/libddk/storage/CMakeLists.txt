# Shared storage transfer and flush helpers, plus the storage protocol clients.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/sys_storage_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_storage_service_client.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_ddk_library (ddk-storage
    SOURCES
        ${GENERATED_SOURCES}
        transfer.c
)
add_dependencies (ddk-storage service_clients contract_clients)
target_link_libraries (ddk-storage PUBLIC ddk-system)
target_include_directories (ddk-storage
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/protocols>"
    PRIVATE
        ../../libgracht/include
        ../../libds/include
        ../../libos/include
        ../../libc/include
)
