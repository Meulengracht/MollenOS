# Layer 6: x86 IOMMU hooks and AMD64 DMAR/VT-d unit management.
set(X86_IOMMU_SOURCES
    iommu.c
)

if (VALI_ARCH STREQUAL "amd64")
    add_subdirectory(vtd)
    list(APPEND X86_IOMMU_SOURCES
        dmar.c
        units.c
    )
endif ()

add_x86_module(vali-x86-iommu LAYER 6
    SOURCES
        ${X86_IOMMU_SOURCES}
)

if (VALI_ARCH STREQUAL "amd64")
    target_link_libraries(vali-x86-iommu PRIVATE vali-x86-vtd)
endif ()

if (VALI_X86_IOMMU AND VALI_ARCH STREQUAL "amd64")
    target_compile_definitions(vali-x86-iommu PRIVATE VALI_X86_IOMMU)
    if (VALI_X86_IOMMU_RESERVED_MEMORY)
        target_compile_definitions(vali-x86-iommu PRIVATE VALI_X86_IOMMU_RESERVED_MEMORY)
    endif ()
endif ()
