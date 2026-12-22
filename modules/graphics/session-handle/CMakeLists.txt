# session-handle: the kernel handle service behind the session handles of the
# graphics and display modules (docs/display-session-end-design.md). The
# bcm-display and the V3D module link it. The host tests build service.c with
# stand-ins for the kernel calls.
add_library(session-handle STATIC service.c)
target_include_directories(session-handle PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(VALI_BUILD)
    target_link_libraries(session-handle PUBLIC libddk libos-api c librt)
endif()
