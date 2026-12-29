# include sub-directories which the primary project relies on
add_subdirectory(threads)
add_subdirectory(uthreads)
add_subdirectory(services)

# setup primary library
add_library(libos STATIC
    async_queue.c
    buffer_access.c
    device.c
    error_codes.c
    event.c
    fence.c
    fence_pool.c
    fence_storage.c
    futex.c
    grants.c
    handles.c
    handle_provider.c
    ipc.c
    memory.c
    memory_space.c
    notification_queue.c
    sha1.c
    shm.c
    shm_access.c
    shm_region.c
    spinlock.c
    syscalls.c
    syslog.c
    system.c
    time.c
    unwind.c
    volatile.c
)
add_dependencies(libos service_clients contract_clients)
target_include_directories(libos PUBLIC
        include
)
target_compile_definitions(libos PRIVATE -D__OSLIB_C_IMPLEMENTATION)
target_link_libraries(libos PUBLIC libos-threads libos-uthreads libos-services libc-api)

install(DIRECTORY include/ DESTINATION include
        FILES_MATCHING
        PATTERN "*.h"
)

# create an interface library for libos as targets are not meant
# to include this library themselves
add_library(libos-api INTERFACE)
target_include_directories(libos-api INTERFACE include)
