if (__BUILD_UNIT_TESTS)
    set (KMEM_INCLUDES
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${CMAKE_SOURCE_DIR}/librt/libds/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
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

    dma/iommu/backend/deadline.c
    dma/iommu/backend/mapping.c
    dma/iommu/backend/memory.c
    dma/iommu/backend/page-table.c
    dma/iommu/backend/unit-base.c
    dma/iommu/boot-units.c
    dma/iommu/start.c
    dma/iommu/unit.c

    dma/space/address.c
    dma/space/direct.c
    dma/space/translated.c
    dma/space/iova.c

    dma/manager.c
    dma/attachment.c
    dma/domain.c
    dma/domain_create.c
    dma/domain_faults.c
    dma/domain_layout.c
    dma/doorbell.c
    dma/connection.c
    dma/binding.c
    dma/binding_context.c
    dma/region_operation.c
    dma/groups.c
    dma/recovery.c
    dma/events.c
    dma/faults.c

    shm/shm.c
    shm/backing.c
    shm/mapping.c
    shm/ipc.c
    shm/record.c
    shm/view.c
    shm/access.c
    shm/region.c
    shm/region_usage.c

    dma_shm/device.c
    dma_shm/cache.c
    dma_shm/transfer.c
    dma_shm/bounce.c
    dma_shm/layout.c
    dma_shm/cleanup.c
    dma_shm/attachment.c
    dma_shm/context.c
    dma_shm/region_mapping.c
    dma_shm/region_session.c
    dma_shm/region_use.c
)
