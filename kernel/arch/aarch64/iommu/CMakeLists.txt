# Layer 6: Selects the platform IOMMU backend.
if (VALI_PLATFORM STREQUAL "rpi")
    add_subdirectory(bcm2712)
else ()
    add_subdirectory(smmu)
endif ()
