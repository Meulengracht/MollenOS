# The same core is built by Vali and the isolated host acceptance harness.
if(NOT DEFINED GRAPHICS_GENERATED_DIR)
    set(GRAPHICS_GENERATED_DIR ${CMAKE_BINARY_DIR}/protocols)
endif()
if(NOT DEFINED GRAPHICS_GRACHT_TARGET)
    set(GRAPHICS_GRACHT_TARGET gracht)
endif()

add_library(graphics-core STATIC service.c session.c context.c
    resources.c buffer.c cpu_access.c transfer.c collection.c admission.c completion.c progress.c
    mapping.c client_view.c wait.c progress_record.c)
target_include_directories(graphics-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(GRAPHICS_SERVER_SOURCES
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_service_server.c
    ${GRAPHICS_GENERATED_DIR}/ctt_graphics_v3d_service_server.c
)
set_source_files_properties(${GRAPHICS_SERVER_SOURCES} PROPERTIES GENERATED TRUE)
# The existing generator emits unused helpers and signed array-copy indices.
# Keep these exceptions on generated translation units, not handwritten code.
set_source_files_properties(${GRAPHICS_SERVER_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-function;-Wno-unused-parameter;-Wno-sign-compare")
add_library(graphics-common STATIC protocol.c requests.c requests_resources.c requests_mappings.c
    requests_client_views.c requests_waits.c requests_v3d.c requests_progress.c wait_replies.c
    ${GRAPHICS_SERVER_SOURCES})
add_dependencies(graphics-common contract_servers)
if(VALI_BUILD)
    # os/convert/grants.h includes the generated process service header. The
    # host harness generates that header as part of its contract_servers.
    add_dependencies(graphics-common service_clients)
endif()
target_include_directories(graphics-common SYSTEM PUBLIC ${GRAPHICS_GENERATED_DIR})
target_link_libraries(graphics-common PUBLIC graphics-core ${GRAPHICS_GRACHT_TARGET})
if(VALI_BUILD)
    # libddk gives the layout of the progress record (ddk/graphics/progress-record.h).
    target_link_libraries(graphics-core PUBLIC libos-api c librt libddk)
endif()
