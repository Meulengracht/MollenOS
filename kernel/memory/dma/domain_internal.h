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
 * Internal translated DMA domain, hardware ID connection, doorbell mapping,
 * firmware range mapping, and fault-reporting declarations shared across files
 * in kernel/memory/dma/.
 */

#ifndef __DMA_DOMAIN_INTERNAL_H__
#define __DMA_DOMAIN_INTERNAL_H__

#include <dma/domain.h>
#include <dma/iommu/backend.h>

#include "manager_internal.h"
#include "space/iova.h"
#include "space/translated.h"

/**
 * @brief Increments a saturating fault counter and reports whether the new count is a power of two.
 *
 * Counts stop at UINT64_MAX (which is not a power of two). Used to log and
 * report faults at counts 1, 2, 4, 8, and so on without flooding logs or events.
 */
static inline bool
__DMACountFaultPowerOfTwo(
    _InOut_ uint64_t* count)
{
    if (*count != UINT64_MAX) {
        (*count)++;
    }
    return (*count & (*count - 1)) == 0;
}

// Lifecycle states for a translated domain.
// Ready:   accepting attachments and bindings (once its connection is Connected).
// Closing: destruction started. Keeps its IDs reserved until cleanup succeeds.
enum DMATranslatedDomainState {
    DMATranslatedDomainReady,
    DMATranslatedDomainClosing
};

// Whether a system call is working on a translated domain. System calls name
// a domain by its ID, and this keeps two of them from working on one domain at
// the same time.
// Idle:    no system call uses the domain. A call may start.
// Running: one system call uses the domain. Other calls get OS_EBUSY. A new
//          domain starts here, so no other call can reach it before the call
//          that creates it has finished.
enum DMADomainCallState {
    DMADomainCallIdle,
    DMADomainCallRunning
};

// Hardware routing state for a domain's reserved hardware IDs.
// Prepared:      IDs reserved in software. No hardware routes changed yet.
// Connecting:    ConnectHardwareIDs is running (or failed partway through).
// Connected:     every hardware ID points to the domain's address space.
// Disconnecting: DisconnectHardwareIDs is running (or failed partway through).
// Disconnected:  hardware routes are cleared. Ready for software-only cleanup.
enum DMAConnectionState {
    DMAConnectionPrepared,
    DMAConnectionConnecting,
    DMAConnectionConnected,
    DMAConnectionDisconnecting,
    DMAConnectionDisconnected
};

/**
 * @brief Settings for a translated domain: a set of devices sharing one IOMMU address space.
 *
 * Devices in a translated domain use device addresses (IOVAs) for DMA instead of
 * raw physical addresses. The IOMMU translates those IOVAs into physical RAM
 * addresses. All devices in one domain share a single IOVA space, so one
 * allocator hands out addresses for all of them.
 *
 * HardwareIDs lists the hardware tags the IOMMU sees on DMA requests from
 * these devices, such as a PCI bus, device, and function number. A hardware ID
 * only has meaning on one IOMMU unit, and zero is a valid ID. Devices lists the
 * device IDs from the device manager registry. Both lists are copied in any
 * order, and neither may hold duplicates.
 *
 * Host is the device manager ID of the parent controller or host bridge these
 * devices sit behind. RequesterGroup is a nonzero key for devices that share a
 * hardware bus path and cannot be isolated from one another. The manager keeps
 * the Devices list and RequesterGroup reserved until the domain is destroyed,
 * preventing any other domain or direct attachment from using them.
 *
 * All members must use the same CachePolicy and be bound by the same process
 * security identity (OwnerSecurityID), fixed by the first member that binds.
 * It goes back to 0 when the binding of the last member that has one is
 * deleted, and the next member that binds fixes it again.
 * AddressLimit is the highest device address any member may reach.
 * AddressSpace.Bounds.Last cannot exceed AddressLimit, and AddressLimit cannot
 * exceed the IOMMU unit's limit.
 *
 * ID is the number that system calls use to name the domain, taken from
 * DMAManagerAllocateDomainID. Use 0 for a domain that no system call may
 * reach. Two domains of one manager never share a nonzero ID.
 */
typedef struct DMATranslatedDomainConfig {
    uint64_t                  ID;
    uuid_t                    Host;
    uint64_t                  RequesterGroup;
    enum SHMDeviceCachePolicy CachePolicy;
    uint64_t                  AddressLimit;
    const uint32_t*           HardwareIDs;
    uint32_t                  HardwareIDCount;
    const uuid_t*             Devices;
    uint32_t                  DeviceCount;
    DMAIOVAConfig_t           AddressSpace;
} DMATranslatedDomainConfig_t;

/**
 * @brief Per-device settings when joining an existing translated domain.
 *
 * Device must already appear in the domain's Devices list. ResetGroup is a
 * nonzero key shared by devices that can only be reset together. AddressLimit
 * is the highest device address this device can reach; the attachment keeps the
 * lower of this value and the domain's AddressLimit.
 */
typedef struct DMATranslatedAttachmentParameters {
    uuid_t   Device;
    uint64_t ResetGroup;
    uint64_t AddressLimit;
} DMATranslatedAttachmentParameters_t;

/**
 * @brief One interrupt doorbell page that a translated domain maps for its devices.
 *
 * PhysicalPage is the 4 KiB page that holds the doorbell, as
 * InterruptPciMessageGetDoorbellPage names it. DeviceAddress is the address the
 * domain gave the page. Mapping is the write-only device-register mapping.
 */
typedef struct DMADoorbellMapping {
    uint64_t             PhysicalPage;
    uint64_t             DeviceAddress;
    DMAAddressMapping_t* Mapping;
} DMADoorbellMapping_t;

/**
 * @brief One range of memory that firmware keeps in use through a device of a translated domain.
 *
 * Mapped one to one (device address equals physical address). First and Last
 * are inclusive bounds. Mapping is the read/write fixed mapping.
 */
typedef struct DMAFirmwareMapping {
    uint64_t             First;
    uint64_t             Last;
    DMAAddressMapping_t* Mapping;
} DMAFirmwareMapping_t;

/**
 * @brief A registered domain: devices and hardware IDs that share one IOMMU address space.
 *
 * Manager->Lock protects State, Members, FaultCount, CallState, and
 * OwnerSecurityID. Hold UpdateLock to change membership or destroy the domain.
 * The HardwareIDs and Devices arrays, AddressLimit, and CachePolicy never
 * change after creation.
 *
 * A Closing domain has zero member attachments. Its device IDs, hardware IDs,
 * and RequesterGroup stay reserved while DMATranslatedDomainDestroy tears down
 * the connection and address space outside manager locks. Recovery code must
 * skip any Closing domain before reading AddressSpace, because the space may
 * already be freed.
 *
 * The domain holds one manager reference and the creator's reference to
 * AddressSpace. ConnectionSpace holds a second address-space reference until
 * hardware ID cleanup finishes, so page tables stay allocated while hardware
 * may still use them.
 */
struct DMATranslatedDomain {
    element_t                     Link;
    DMAManager_t*                 Manager;
    DMAIOMMUUnit_t*               Unit;
    DMAAddressSpace_t*            AddressSpace;
    enum DMATranslatedDomainState State;
    enum DMAConnectionState       ConnectionState;
    void*                         Connection;
    DMAAddressSpace_t*            ConnectionSpace;
    uuid_t                        Host;
    uint64_t                      RequesterGroup;
    enum SHMDeviceCachePolicy     CachePolicy;
    uint64_t                      AddressLimit;
    uint64_t                      OwnerSecurityID;
    uint32_t                      Members;
    uint32_t                      HardwareIDCount;
    uint32_t*                     HardwareIDs;
    uint32_t                      DeviceCount;
    uuid_t*                       Devices;
    uint64_t                      FaultCount;
    uint64_t                      ID;
    enum DMADomainCallState       CallState;
    DMADoorbellMapping_t*         Doorbells;
    uint32_t                      DoorbellCount;
    DMAFirmwareMapping_t*         FirmwareMappings;
    uint32_t                      FirmwareMappingCount;
};

/**
 * @brief Reserves the domain's full hardware ID set before registering the domain.
 *
 * Lock precondition: call with manager->Lock and unit->Lock unlocked.
 *
 * @param domain Unpublished domain with AddressSpace already created.
 * @return OS_EOK, OS_ECANCELLED if the unit failed, or backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAConnectionPrepare(
    _In_ DMATranslatedDomain_t* domain);

/**
 * @brief Disconnects hardware IDs, frees connection tracking, and drops ConnectionSpace.
 *
 * Lock precondition: call with manager->Lock and unit->Lock unlocked.
 *
 * @param domain Domain whose hardware IDs are being released.
 * @return OS_EOK on success, or backend disconnect error (keeps Connection for retry).
 */
KERNELAPI oserr_t KERNELABI
DMAConnectionDestroy(
    _In_ DMATranslatedDomain_t* domain);

/**
 * @brief Registers a domain and allocates the shared IOMMU address space for its devices.
 *
 * Lock precondition: call with manager->UpdateLock, manager->Lock, and unit->Lock unlocked.
 *
 * @param manager   Live manager owning the domain.
 * @param unit      Live IOMMU unit serving all hardware IDs in config.
 * @param config    Domain settings and IOVA configuration.
 * @param domainOut Receives the registered domain in DMADomainCallRunning state.
 * @return OS_EOK, or validation, conflict, unit, or allocation error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainCreate(
    _In_    DMAManager_t*                      manager,
    _In_    DMAIOMMUUnit_t*                    unit,
    _In_    const DMATranslatedDomainConfig_t* config,
    _InOut_ DMATranslatedDomain_t**            domainOut);

/**
 * @brief Hands out the next nonzero domain ID of a manager.
 *
 * Lock precondition: call with manager->Lock unlocked.
 *
 * @param manager Manager whose NextDomainID counter is incremented.
 * @param idOut   Receives the allocated domain ID on success.
 * @return OS_EOK, OS_EINVALPARAMS, or OS_EOVERFLOW if exhausted.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerAllocateDomainID(
    _In_  DMAManager_t* manager,
    _Out_ uint64_t*     idOut);

/**
 * @brief Finds a domain by its ID and marks it as used by one system call.
 *
 * Lock precondition: call with manager->Lock unlocked.
 *
 * @param manager   Live manager owning the domain.
 * @param id        Nonzero domain ID.
 * @param domainOut Receives the domain with CallState set to DMADomainCallRunning.
 * @return OS_EOK, OS_EINVALPARAMS, OS_ENOENT, or OS_EBUSY if another call holds it.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainBeginCall(
    _In_  DMAManager_t*           manager,
    _In_  uint64_t                id,
    _Out_ DMATranslatedDomain_t** domainOut);

/**
 * @brief Marks that the system call working on a domain is done with it.
 *
 * Lock precondition: call with manager->Lock unlocked.
 *
 * @param domain Domain returned by DMATranslatedDomainBeginCall or creation.
 * @return OS_EOK, OS_EINVALPARAMS, or OS_EBUSY if CallState was not Running.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainEndCall(
    _In_ DMATranslatedDomain_t* domain);

/**
 * @brief Routes every reserved hardware ID in the domain to its IOMMU address space.
 *
 * Lock precondition: call with manager->UpdateLock, manager->Lock, and unit->Lock unlocked.
 *
 * @param domain Prepared domain with zero members.
 * @return OS_EOK, OS_EINVALPARAMS, OS_EBUSY, OS_ECANCELLED, or backend error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainConnect(
    _In_ DMATranslatedDomain_t* domain);

/**
 * @brief Maps the interrupt doorbell pages that the devices of a domain write to.
 *
 * Lock precondition: call during domain creation before DMATranslatedDomainConnect.
 *
 * @param domain    Prepared domain with Doorbells == NULL.
 * @param pages     Array of 4 KiB-aligned physical doorbell page addresses.
 * @param pageCount Number of entries in pages.
 * @return OS_EOK, OS_EINVALPARAMS, OS_EBUSY, OS_EOOM, or mapping error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainMapDoorbells(
    _In_ DMATranslatedDomain_t* domain,
    _In_ const uint64_t*        pages,
    _In_ uint32_t               pageCount);

/**
 * @brief Maps the memory that firmware keeps in use through the devices of a domain.
 *
 * Lock precondition: call during domain creation before DMATranslatedDomainConnect.
 *
 * @param domain     Prepared domain with FirmwareMappings == NULL.
 * @param ranges     Array of granule-aligned reserved firmware ranges.
 * @param rangeCount Number of entries in ranges.
 * @return OS_EOK, OS_EINVALPARAMS, OS_EBUSY, OS_EOOM, or mapping error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainMapFirmwareMemory(
    _In_ DMATranslatedDomain_t*         domain,
    _In_ const DMAIOMMUReservedRange_t* ranges,
    _In_ uint32_t                       rangeCount);

/**
 * @brief Tears down an unused domain's hardware connection, address space, and registration.
 *
 * Lock precondition: call with manager->UpdateLock, manager->Lock, and unit->Lock unlocked.
 *
 * @param domain Pointer to the domain to destroy, cleared to NULL on success.
 * @return OS_EOK, OS_EBUSY if members remain, or cleanup error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainDestroy(
    _InOut_ DMATranslatedDomain_t** domain);

/**
 * @brief Finds the Ready domain on unit that holds hardwareID.
 *
 * Lock precondition: hold manager->Lock. Only compares the unit pointer; never
 * dereferences it.
 *
 * @param manager    Manager whose domain list is searched.
 * @param unit       IOMMU unit pointer identifying the hardware ID namespace.
 * @param hardwareID Unit-local hardware ID.
 * @return Matching Ready domain, or NULL if none matches.
 */
KERNELAPI DMATranslatedDomain_t* KERNELABI
DMADomainFindReadyLocked(
    _In_ DMAManager_t*   manager,
    _In_ DMAIOMMUUnit_t* unit,
    _In_ uint32_t        hardwareID);

/**
 * @brief Marks the domain's IOMMU unit as failed and stops every dependent device.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param domain Domain whose unit failed.
 * @param reason Non-OS_EOK failure reason.
 * @return OS_EOK, OS_EINVALPARAMS, or propagation error.
 */
KERNELAPI oserr_t KERNELABI
DMATranslatedDomainFail(
    _In_ DMATranslatedDomain_t* domain,
    _In_ oserr_t                reason);

/**
 * @brief Logs a device fault and tells the device manager about it.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and unit->Lock unlocked.
 *
 * @param manager Live manager referenced by the caller.
 * @param unit    IOMMU unit that reported the fault.
 * @param fault   Fault record from the unit poll callback.
 * @return OS_EOK, OS_ENOENT if no Ready domain matches, OS_ECANCELLED, or OS_EINVALPARAMS.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerReportFault(
    _In_ DMAManager_t*          manager,
    _In_ DMAIOMMUUnit_t*        unit,
    _In_ const DMAIOMMUFault_t* fault);

/**
 * @brief Finds the device address of a doorbell page in the domain of one hardware ID.
 *
 * Lock precondition: call with manager->Lock unlocked.
 *
 * @param manager          Live manager referenced by the caller.
 * @param unit             IOMMU unit owning hardwareID.
 * @param hardwareID       Unit-local hardware ID.
 * @param physicalPage     Physical address of the 4 KiB doorbell page.
 * @param deviceAddressOut Receives the mapped device address on success.
 * @return OS_EOK, OS_ENOENT, OS_ECANCELLED, or OS_EINVALPARAMS.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerFindDoorbell(
    _In_  DMAManager_t*   manager,
    _In_  DMAIOMMUUnit_t* unit,
    _In_  uint32_t        hardwareID,
    _In_  uint64_t        physicalPage,
    _Out_ uint64_t*       deviceAddressOut);

/**
 * @brief Runs one fault-polling round over boot IOMMU units 0 through DMA_IOMMU_MAX_UNITS - 1.
 *
 * Lock precondition: call from the iommu worker thread with no locks held.
 */
KERNELAPI void KERNELABI
DMAIOMMUProcessFaults(void);

#endif //!__DMA_DOMAIN_INTERNAL_H__
