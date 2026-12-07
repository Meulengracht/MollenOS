add_library(graphics-shm STATIC storage.c)
target_link_libraries(graphics-shm PUBLIC graphics-core)
