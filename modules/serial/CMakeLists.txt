# build usb serial modules
add_subdirectory(usb/common)
add_subdirectory(usb/xhci)
add_subdirectory(usb/ehci)
add_subdirectory(usb/ohci)
add_subdirectory(usb/uhci)
add_subdirectory(usb/hub)

# build uart modules
add_subdirectory(uart/pl011)

# build i2c modules
add_subdirectory(i2c/common)
add_subdirectory(i2c/brcmstb)
add_subdirectory(i2c/qcom-geni)
