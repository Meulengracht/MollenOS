# bcm-display module: native Raspberry Pi 4 (BCM2711) and Raspberry Pi 5 / CM5
# (BCM2712) display driver. storage.c, interrupt.c, platform.c, service.c,
# render.c, render_wait.c, record_futex.c, session_handle.c, edid_read.c and
# detect.c call only DDK, OS, gracht and display-common APIs so host tests can
# build them with stubs. main.c holds the module entry points, event descriptor,
# worker job and the start of the detection job, the render source setup job,
# the render wait job and the cleanup job of the session handles, whose code is
# the session-handle library. render.c is a client of the graphics contract
# (open, open_progress and close), and edid_read.c one of the I2C contract
# (transfer_list), so the module builds the client code of both.

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_graphics_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/ctt_i2c_service_client.c
    ${CMAKE_BINARY_DIR}/protocols/sys_log_service_client.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(bcm-display "" ${GENERATED_SOURCES}
    detect.c
    edid_read.c
    interrupt.c
    main.c
    platform.c
    record_futex.c
    render.c
    render_wait.c
    service.c
    session_handle.c
    storage.c
)
add_dependencies(bcm-display contract_servers contract_clients service_clients)
target_link_libraries(bcm-display PRIVATE bcm-display-hardware ddk-display ddk-graphics-headers ddk-session-handle)

deploy_file_to_initrd(bcm-display "modules" bcm-display.yaml)
