# display-common: the display contract's sessions, images, state checks and
# lists, with no hardware code. Vali builds it, and so does the host test
# harness in testing/graphics/display, which sets DISPLAY_GENERATED_DIR and
# DISPLAY_GRACHT_TARGET itself.
if(NOT DEFINED DISPLAY_GENERATED_DIR)
    set(DISPLAY_GENERATED_DIR ${CMAKE_BINARY_DIR}/protocols)
endif()
if(NOT DEFINED DISPLAY_GRACHT_TARGET)
    set(DISPLAY_GRACHT_TARGET gracht)
endif()

set(DISPLAY_SERVER_SOURCES ${DISPLAY_GENERATED_DIR}/ctt_display_service_server.c)
set_source_files_properties(${DISPLAY_SERVER_SOURCES} PROPERTIES GENERATED TRUE)
# The generator emits unused helpers and signed array-copy indices. The
# exceptions stay on the generated file, not on the handwritten ones.
set_source_files_properties(${DISPLAY_SERVER_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")

add_library(display-common STATIC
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
add_dependencies(display-common contract_servers)
if(VALI_BUILD)
    # os/convert/grants.h includes the generated process service header. The
    # host harness generates that header as part of its contract_servers.
    add_dependencies(display-common service_clients)
endif()
target_include_directories(display-common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(display-common SYSTEM PUBLIC ${DISPLAY_GENERATED_DIR})
target_link_libraries(display-common PUBLIC ${DISPLAY_GRACHT_TARGET})
if(VALI_BUILD)
    target_link_libraries(display-common PUBLIC libos-api c librt)
endif()
