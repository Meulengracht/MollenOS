add_module_target(ehci ""
    structures/itd.c
    structures/sitd.c
    structures/qh.c
    structures/td.c
    controller.c
    interrupt.c
    port.c
    queue.c
    transfer.c
)
target_link_libraries(ehci PRIVATE ddk-usb-hci)
deploy_file_to_initrd(ehci "modules" ehci.yaml)
