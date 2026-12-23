# edid: reads the EDID of a monitor into a list of modes and a few facts
# (docs/display-modes-hotplug-design.md). It has no hardware code and calls no
# service, so every display driver can link it. The host tests in
# testing/graphics/edid build the same sources.
add_library(edid STATIC
    edid.c
    modes.c
    tables.c
)
target_include_directories(edid PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(VALI_BUILD)
    target_link_libraries(edid PUBLIC libos-api c librt)
endif()
