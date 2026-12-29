# fb-display: the display contract on the framebuffer that the firmware set up, for
# machines without a display driver. framebuffer.c, storage.c, service.c and
# session_handle.c hold the backend for display-common. main.c holds the module
# entry points, the worker job and the calls to syslogd.
set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/sys_log_service_client.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(fb-display "" ${GENERATED_SOURCES}
    framebuffer.c
    main.c
    service.c
    session_handle.c
    storage.c
)
add_dependencies(fb-display contract_servers contract_clients service_clients)
target_link_libraries(fb-display PRIVATE ddk-display ddk-session-handle)

deploy_file_to_initrd(fb-display "modules" fb-display.yaml)
