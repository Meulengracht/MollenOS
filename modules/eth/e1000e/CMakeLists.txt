# vali Intel e1000e ethernet driver

set(GENERATED_SOURCES
    ${CMAKE_BINARY_DIR}/protocols/ctt_driver_service_server.c
)
set_source_files_properties(${GENERATED_SOURCES} PROPERTIES GENERATED TRUE)

add_module_target(e1000e "" ${GENERATED_SOURCES}
    main.c
    controller.c
    diagnostics.c
    family.c
    family-82574.c
    family-pch.c
    family-pch-phy.c
    interrupt.c
    link.c
    mac.c
    mdio.c
    process.c
    queues.c
    transfer.c
)
add_dependencies(e1000e contract_servers service_clients)
target_link_libraries(e1000e PRIVATE eth-common)

# The kinds of interrupt the driver asks for. "any" is MSI, then INTx. The other
# values are for test images on QEMU, where MSI always works: "intx" asks for
# INTx only, and "none" polls. The numbers are INTERRUPT_STRATEGY_* bits from
# ddk/types/interrupt-pci.h.
set(VALI_E1000E_INTERRUPTS "any" CACHE STRING "Interrupts the e1000e driver asks for (any, intx or none)")
set_property(CACHE VALI_E1000E_INTERRUPTS PROPERTY STRINGS any intx none)
if (VALI_E1000E_INTERRUPTS STREQUAL "intx")
    target_compile_definitions(e1000e PRIVATE E1000E_INTERRUPT_MODES=0x1)
elseif (VALI_E1000E_INTERRUPTS STREQUAL "none")
    target_compile_definitions(e1000e PRIVATE E1000E_INTERRUPT_MODES=0x0)
elseif (NOT VALI_E1000E_INTERRUPTS STREQUAL "any")
    message(FATAL_ERROR "VALI_E1000E_INTERRUPTS must be any, intx or none")
endif ()

deploy_file_to_initrd(e1000e "modules" e1000e.yaml)
