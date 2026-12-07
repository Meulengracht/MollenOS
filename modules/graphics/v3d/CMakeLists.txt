# The V3D extension. A V3D hardware module links it and supplies the hardware
# callbacks. graphics-common does not depend on it.
add_library(graphics-v3d STATIC extension.c command_list.c key.c submit.c requests.c)
target_include_directories(graphics-v3d PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# The handlers read the generated V3D wire types.
add_dependencies(graphics-v3d contract_servers)
target_link_libraries(graphics-v3d PUBLIC graphics-common)
