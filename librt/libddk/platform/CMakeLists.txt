# Shared controller-device host and per-contract adapters for platform drivers.
# Each adapter is a separate translation unit so a module links only the
# adapters for the contracts it serves.

include (${CMAKE_CURRENT_LIST_DIR}/../DDKLibrary.cmake)

add_ddk_library (ddk-platform
    SOURCES
        contract-clock.c
        contract-firmware.c
        contract-gpio.c
        contract-pins.c
        contract-power-domain.c
        contract-reset.c
        controller-host.c
        controller-module.c
)
if (VALI_BUILD)
    add_dependencies (ddk-platform contract_servers)
    # Match libusb/ddk-system: keep non-exported RT targets out of ddk_targets.
    target_link_libraries (ddk-platform PUBLIC ddk-system)
    target_include_directories (ddk-platform
        PRIVATE
            ${CMAKE_BINARY_DIR}/protocols
            ../../libgracht/include
            ../../libds/include
            ../../libos/include
            ../../libc/include
    )
endif ()
