if (__BUILD_UNIT_TESTS)
    set (KMEM_INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${CMAKE_SOURCE_DIR}/librt/libds/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/include
        ${CMAKE_SOURCE_DIR}/librt/libos/include
        ${CMAKE_SOURCE_DIR}/boot/include
    )

    add_subdirectory(space)
    add_subdirectory(shm)
    return ()
endif ()

enable_language (C)

add_kernel_library (vali-core-memory ""
    heap.c
    memory.c
    memory_region.c

    space/allocations.c
    space/context.c
    space/create.c
    space/map.c
    space/mapping.c
    space/struct.c
    space/sync.c
    space/unmap.c
    space/usercopy.c
    space/utils.c

    dma/address.c
    dma/direct.c
    dma/translated.c
    dma/iova.c
    dma/iommu/boot-units.c
    dma/iommu/deadline.c
    dma/iommu/faults.c
    dma/iommu/mapping.c
    dma/iommu/memory.c
    dma/iommu/page-table.c
    dma/iommu/start.c
    dma/iommu/unit.c
    dma/iommu/unit-base.c

    dma/manager.c
    dma/domain.c
    dma/domain_layout.c
    dma/doorbell.c
    dma/connection.c
    dma/binding.c
    dma/region_operation.c
    dma/groups.c
    dma/recovery.c
    dma/events.c

    shm/shm.c
    shm/view.c
    shm/access.c
    shm/region.c
    shm/region_usage.c
    shm/device/device.c
    shm/device/layout.c
    shm/device/cleanup.c
    shm/device/attachment.c
    shm/device/context.c
    shm/device/region_mapping.c
    shm/device/region_session.c
    shm/device/region_use.c
)
