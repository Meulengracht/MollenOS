add_module_target(xhci ""
    command.c
    controller.c
    dma.c
    dwc3.c
    endpoint.c
    hub.c
    interrupt.c
    port.c
    queue.c
    ring.c
    transfer.c
)
target_link_libraries(xhci PRIVATE ddk-usb-hci)
deploy_file_to_initrd(xhci "modules" xhci.yaml)
