/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Downward translated address-space API exposed from kernel/memory/dma/space/
 * to kernel/memory/dma/. Keeps DMAAddressSpace and DMAAddressMapping opaque.
 */

#ifndef __DMA_SPACE_TRANSLATED_H__
#define __DMA_SPACE_TRANSLATED_H__

#include <dma/address.h>
#include <dma/iommu/backend.h>
#include <dma/iommu/unit.h>

#include "iova.h"

// The size of the device register page that DMAAddressMappingPrepareRegisterPage
// maps. A space whose granule is larger refuses it.
#define DMA_REGISTER_PAGE_SIZE 0x1000ULL

/**
 * @brief Creates a translated address space with an IOVA allocator and a top-level table.
 *
 * All devices in a domain share one address space. The space holds the device
 * addresses (IOVAs) those devices can use and the page tables that translate them
 * into physical memory. No device hardware ID is routed to the new table yet.
 *
 * The granule size in config must match the unit's granularity, and its Bounds
 * must fit within the unit's address limit. Reserved IOVA ranges follow the
 * rules of DMAIOVAAllocatorCreate and are copied during this call. An
 * attachment added later must keep a reference to this space until its hardware
 * ID is disconnected and the hardware has finished all table lookups.
 *
 * @param unit     Live unit that stays valid throughout this call.
 * @param config   IOVA allocator settings, kept unchanged until this returns.
 * @param spaceOut Address of a NULL pointer that receives the space with one
 *                 reference on success. Unchanged on error.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs, OS_EBUSY if
 *         *spaceOut is not NULL, OS_ECANCELLED if the unit has failed,
 *         OS_EOVERFLOW for a count or size overflow, or an allocator or backend
 *         error. If the backend fails while the unit also fails, the backend
 *         error is returned.
 */
KERNELAPI oserr_t KERNELABI
DMAAddressSpaceCreateTranslated(
    _In_    DMAIOMMUUnit_t*        unit,
    _In_    const DMAIOVAConfig_t* config,
    _InOut_ DMAAddressSpace_t**    spaceOut);

/**
 * @brief Prepare a mapping of one 4 KiB page of device registers in a translated space.
 *
 * Only kernel code calls this, for a page that the kernel itself found, such
 * as the doorbell of an interrupt controller. No system call can name the
 * page, so the DMA calls never become a way to reach device registers. The
 * page is mapped as device memory (DMAIOMMUPageDeviceRegister). The mapping is
 * installed and released with DMAAddressMappingInstall and
 * DMAAddressMappingRelease, as a buffer mapping is, and holds its own space
 * reference until it is released.
 *
 * @param space        Translated space. Hold a reference until the call returns.
 * @param physicalPage Physical address of the page, 4 KiB aligned.
 * @param addressLimit Highest device address the mapping may use, inclusive.
 * @param direction    DMAFromDevice for a page that devices only write.
 * @param mappingOut   Address of a NULL pointer. Receives the Prepared mapping.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument, an invalid direction or
 *         a space that does not translate, OS_EBUSY if *mappingOut is not NULL,
 *         or an error of DMATranslatedMappingPrepare. *mappingOut is unchanged on failure.
 */
KERNELAPI oserr_t KERNELABI
DMAAddressMappingPrepareRegisterPage(
    _In_    DMAAddressSpace_t*    space,
    _In_    uint64_t              physicalPage,
    _In_    uint64_t              addressLimit,
    _In_    enum DMADirection     direction,
    _InOut_ DMAAddressMapping_t** mappingOut);

/**
 * @brief Prepare a mapping of physical memory at the same device address in a translated space.
 *
 * Such a mapping is called one to one: the device address equals the physical
 * address. It is for memory that firmware keeps in use through a device, as
 * firmware told the device the physical address. The device may read and write
 * all of it.
 *
 * Only kernel code calls this, for a range that the kernel itself found in a
 * firmware table. No system call can name the range, so the DMA calls never
 * become a way to reach memory of the caller's choice.
 *
 * Nothing is taken from the address allocator of the space. The range must
 * therefore be one that the allocator can never hand out: outside its bounds,
 * inside its reserved ranges, or partly the one and partly the other
 * (DMAIOVARangeIsKeptOut). Two fixed mappings of one space must not overlap.
 * This call does not check that, and the backend refuses to install the second
 * one.
 *
 * The mapping is installed and released with DMAAddressMappingInstall and
 * DMAAddressMappingRelease, as a buffer mapping is, and holds its own space
 * reference until it is released.
 *
 * @param space        Translated space. Hold a reference until the call returns.
 * @param physicalBase First physical address, and first device address. It must
 *                     start on a granule of the unit.
 * @param length       Length in bytes, a whole number of granules and not 0.
 * @param kind         What the memory holds. DMAIOMMUPageRam for memory.
 * @param mappingOut   Address of a NULL pointer. Receives the Prepared mapping.
 * @return OS_EOK. OS_EINVALPARAMS for a NULL argument, a space that does not
 *         translate, a range that is empty, not made of whole granules or above
 *         a limit of the unit, or a range with an address that the allocator
 *         could hand out. OS_EBUSY if *mappingOut is not NULL. OS_ECANCELLED if
 *         the unit has failed. OS_EOOM, or an error of the backend.
 *         *mappingOut is unchanged on failure.
 */
KERNELAPI oserr_t KERNELABI
DMAAddressMappingPrepareFixed(
    _In_    DMAAddressSpace_t*    space,
    _In_    uint64_t              physicalBase,
    _In_    uint64_t              length,
    _In_    enum DMAIOMMUPageKind kind,
    _InOut_ DMAAddressMapping_t** mappingOut);

/**
 * @brief Destroy a translated space that has no mappings left and lower the unit's space count.
 *
 * The caller must already have dropped the last space reference. Only on
 * success may the caller free the space struct. If the IOVA allocator reports
 * an inconsistency, the space stays allocated and must not be freed.
 *
 * @param space Translated space whose references have dropped to zero.
 * @return OS_EOK on success, or an IOVA allocator destroy error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedSpaceDestroy(
    _In_ DMAAddressSpace_t* space);

/**
 * @brief Reserves hardware IDs on a translated space's IOMMU unit.
 *
 * @param space           Translated address space.
 * @param hardwareIDs     Array of unit-local hardware IDs.
 * @param hardwareIDCount Number of entries in hardwareIDs.
 * @param connectionOut   Receives the backend connection record on success.
 * @return OS_EOK, OS_EINVALPARAMS, OS_ECANCELLED if the unit failed, or backend error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedSpacePrepareHardwareIDs(
    _In_    DMAAddressSpace_t* space,
    _In_    const uint32_t*    hardwareIDs,
    _In_    uint32_t           hardwareIDCount,
    _InOut_ void**             connectionOut);

/**
 * @brief Routes prepared hardware IDs to a translated space on its IOMMU unit.
 *
 * @param space      Translated address space.
 * @param connection Prepared connection record from DMATranslatedSpacePrepareHardwareIDs.
 * @return OS_EOK, OS_EINVALPARAMS, OS_ECANCELLED if the unit failed, or backend error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedSpaceConnectHardwareIDs(
    _In_ DMAAddressSpace_t* space,
    _In_ void*              connection);

/**
 * @brief Optionally disconnects and destroys a hardware ID connection for a translated space.
 *
 * @param space      Translated address space.
 * @param connection Address of the connection handle, cleared on completion.
 * @param mode       Whether hardware disconnect must run before software destroy.
 * @param outcomeOut Optional output receiving operation progress.
 * @return OS_EOK, OS_EINVALPARAMS, OS_ECANCELLED, or backend disconnect error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedSpaceDestroyHardwareIDs(
    _In_      DMAAddressSpace_t*             space,
    _InOut_   void**                         connection,
    _In_      enum DMAIOMMUDisconnectMode    mode,
    _Out_Opt_ enum DMAIOMMUOperationOutcome* outcomeOut);

#endif //!__DMA_SPACE_TRANSLATED_H__
