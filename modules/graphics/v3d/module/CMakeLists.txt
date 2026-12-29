# The V3D module: the driver of the GPU of the Raspberry Pi 4 (V3D 4.2) and
# the Raspberry Pi 5 (V3D 7.1). It runs the hardware library
# (graphics-v3d-hardware), the V3D extension and the graphics core. The files
# platform.c, interrupt.c, service.c and session_handle.c hold every decision
# and call only DDK functions, the graphics libraries and the session-handle
# library, so the host harness in testing/graphics builds them unchanged. main.c holds what needs the module
# runtime.

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(v3d "" ${GENERATED_SOURCES}
    interrupt.c
    main.c
    platform.c
    service.c
    session_handle.c
)
add_dependencies(v3d contract_servers service_clients)
target_link_libraries(v3d PRIVATE graphics-v3d-hardware ddk-session-handle)

deploy_file_to_initrd(v3d "modules" v3d.yaml)
