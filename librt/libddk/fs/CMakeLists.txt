# Shared filesystem request, service, and storage helpers for filesystem modules.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

set (GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/sys_file_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_filesystem_service_server.c
)
set_source_files_properties (${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_library (ddk-fs-headers INTERFACE)
target_include_directories (ddk-fs-headers
    INTERFACE
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/include>"
)

add_ddk_library (ddk-fs
    SOURCES
        ${GENERATED_SOURCES}
        requests.c
        service.c
        storage.c
)
add_dependencies (ddk-fs service_clients contract_clients contract_servers)
target_link_libraries (ddk-fs PUBLIC ddk-storage)
target_include_directories (ddk-fs
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/protocols>"
    PRIVATE
        ../../libgracht/include
        ../../libds/include
        ../../libos/include
        ../../libc/include
)
