# Display contract service: sessions, images, state checks, console, and render
# lists with no hardware code. Both Vali and the host harness in
# testing/graphics/display build this library.

if (NOT COMMAND add_ddk_library)
    if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
        include ("${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake")
    elseif (DEFINED VALI_ROOT AND EXISTS "${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
        include ("${VALI_ROOT}/librt/libddk/DDKLibrary.cmake")
    endif ()
endif ()

if (NOT DEFINED DISPLAY_GENERATED_DIR)
    set (DISPLAY_GENERATED_DIR ${CMAKE_BINARY_DIR}/protocols)
endif ()
if (NOT DEFINED DISPLAY_GRACHT_TARGET)
    set (DISPLAY_GRACHT_TARGET gracht)
endif ()

set (DISPLAY_SERVER_SOURCES ${DISPLAY_GENERATED_DIR}/ctt_display_service_server.c)
set_source_files_properties (${DISPLAY_SERVER_SOURCES} PROPERTIES GENERATED TRUE)
# The generator emits unused helpers and signed array-copy indices. Keep these
# exceptions on the generated file rather than handwritten sources.
set_source_files_properties (${DISPLAY_SERVER_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")

add_ddk_library (ddk-display
    SOURCES
        service.c
        session.c
        image.c
        state.c
        console.c
        render.c
        protocol.c
        requests.c
        ${DISPLAY_SERVER_SOURCES}
)
add_dependencies (ddk-display contract_servers)

if (VALI_BUILD)
    # os/convert/grants.h includes the generated process service header. The
    # host harness generates that header as part of its contract_servers.
    add_dependencies (ddk-display service_clients)
    target_link_libraries (ddk-display PUBLIC ddk-system)
    target_include_directories (ddk-display SYSTEM PUBLIC "$<BUILD_INTERFACE:${DISPLAY_GENERATED_DIR}>")
    target_include_directories (ddk-display
        PUBLIC
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../libos/include>"
        PRIVATE
            ../../libgracht/include
            ../../libc/include
    )
else ()
    target_include_directories (ddk-display SYSTEM PUBLIC ${DISPLAY_GENERATED_DIR})
    target_link_libraries (ddk-display PUBLIC ${DISPLAY_GRACHT_TARGET})
endif ()
