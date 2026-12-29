add_module_target(uhci ""
    structures/qh.c
    structures/td.c
    controller.c
    interrupts.c
    io.c
    port.c
    queue.c
    transfer.c
)
target_link_libraries(uhci PRIVATE ddk-usb-hci)
deploy_file_to_initrd(uhci "modules" uhci.yaml)
