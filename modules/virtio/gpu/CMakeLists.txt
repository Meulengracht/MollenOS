# virtio-gpu: native VirtIO-GPU 2D display driver implementing the display
# contract through ddk-display on modern VirtIO PCI devices (QEMU AMD64 and
# AArch64).
set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
    ${CMAKE_BINARY_DIR}/protocols/sys_log_service_client.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(virtio-gpu ""
    ${GENERATED_SOURCES}
    command.c
    device.c
    interrupt.c
    main.c
    modes.c
    service.c
    session_handle.c
    storage.c
)
add_dependencies(virtio-gpu contract_servers contract_clients service_clients)
target_link_libraries(virtio-gpu PRIVATE ddk-virtio ddk-display ddk-edid ddk-session-handle)

deploy_file_to_initrd(virtio-gpu "modules" virtio-gpu.yaml)
