# vali RP1 GEM ethernet driver

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(rp1-gem "" ${GENERATED_SOURCES}
    main.c
    axi.c
    controller.c
    diagnostics.c
    interrupt.c
    link.c
    mac.c
    mdio.c
    process.c
    queues.c
    transfer.c
)
add_dependencies(rp1-gem contract_servers service_clients)
target_link_libraries(rp1-gem PRIVATE eth-common)

deploy_file_to_initrd(rp1-gem "modules" rp1-gem.yaml)
