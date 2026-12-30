# Shared graphics service core and Gracht protocol layer. Built by Vali and
# the host acceptance harness in testing/graphics.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

if (NOT DEFINED GRAPHICS_GENERATED_DIR)
    set (GRAPHICS_GENERATED_DIR ${CMAKE_BINARY_DIR}/protocols)
endif ()
if (NOT DEFINED GRAPHICS_GRACHT_TARGET)
    set (GRAPHICS_GRACHT_TARGET gracht)
endif ()

add_library (ddk-graphics-headers INTERFACE)
target_include_directories (ddk-graphics-headers
    INTERFACE
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:${CMAKE_INSTALL_PREFIX}/include>"
)

add_ddk_library (ddk-graphics-core
    SOURCES
        service.c
        session.c
        context.c
        resources.c
        buffer.c
        cpu_access.c
        transfer.c
        collection.c
        admission.c
        completion.c
        progress.c
        mapping.c
        client_view.c
        wait.c
        progress_record.c
)

set (GRAPHICS_SERVER_SOURCES
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_service_server.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_v3d_service_server.c
)
set_source_files_properties (${GRAPHICS_SERVER_SOURCES} PROPERTIES GENERATED TRUE)
# The generator emits unused helpers and signed array-copy indices. Keep these
# exceptions on generated translation units, not handwritten code.
set_source_files_properties (${GRAPHICS_SERVER_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")

add_ddk_library (ddk-graphics
    SOURCES
        protocol.c
        requests.c
        requests_resources.c
        requests_mappings.c
        requests_client_views.c
        requests_waits.c
        requests_v3d.c
        requests_progress.c
        wait_replies.c
        ${GRAPHICS_SERVER_SOURCES}
)
add_dependencies (ddk-graphics contract_servers)
target_link_libraries (ddk-graphics PUBLIC ddk-graphics-core)

if (VALI_BUILD)
    # os/convert/grants.h includes the generated process service header. The
    # host harness generates that header as part of its contract_servers.
    add_dependencies (ddk-graphics service_clients)
    target_include_directories (ddk-graphics-core
        PUBLIC
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../libos/include>"
        PRIVATE
            ../../libc/include
    )
    target_include_directories (ddk-graphics SYSTEM PUBLIC "$<BUILD_INTERFACE:${GRAPHICS_GENERATED_DIR}>")
    target_include_directories (ddk-graphics
        PRIVATE
            ../../libgracht/include
            ../../libc/include
    )
else ()
    target_include_directories (ddk-graphics SYSTEM PUBLIC ${GRAPHICS_GENERATED_DIR})
    target_link_libraries (ddk-graphics PUBLIC ${GRAPHICS_GRACHT_TARGET})
endif ()
