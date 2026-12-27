add_subdirectory(common)
add_subdirectory(display-common)
add_subdirectory(edid)
add_subdirectory(session-handle)
add_subdirectory(shm)

# The V3D module drives the GPU of the Raspberry Pi 4 and 5, and bcm-display their
# display, so only the Raspberry Pi images have them. Every other image has the display
# on the framebuffer of the firmware. The two display modules must never be in one image:
# bcm-display takes the framebuffer's memory away from the firmware.
if (VALI_PLATFORM STREQUAL "rpi")
    add_subdirectory(v3d)
    add_subdirectory(v3d/hardware)
    add_subdirectory(v3d/module)
    add_subdirectory(bcm-display)
else ()
    add_subdirectory(fb-display)
endif ()
