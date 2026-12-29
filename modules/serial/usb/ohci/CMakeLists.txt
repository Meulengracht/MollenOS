add_module_target(ohci ""
    structures/itd.c
    structures/qh.c
    structures/td.c
    controller.c
    interrupts.c
    port.c
    queue.c
    transfer.c
)
target_link_libraries(ohci PRIVATE ddk-usb-hci)
deploy_file_to_initrd(ohci "modules" ohci.yaml)
