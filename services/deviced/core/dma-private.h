/**
 * Copyright 2026, Philip Meulengracht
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
 *
 * The DMA service as the files in core/ see it: the saved routes, the driver
 * bindings, the leases that keep a bus alive and the recovery of a host. Code
 * outside core/ includes core/dma.h instead.
 */

#ifndef __DEVICED_DMA_PRIVATE_H__
#define __DEVICED_DMA_PRIVATE_H__

#include <core/dma.h>
#include <ddk/dma/manager.h>
#include <os/types/device.h>
#include <os/types/dma_attachment.h>
#include <os/types/time.h>
#include <os/usched/mutex.h>
#include <dma-types.h>

// Forward declarations
struct DmDmaLease;

/**
 * @brief The steps of stopping a host, in the order they happen.
 * StopPending still needs a ticket from the kernel. StopPrepared has the ticket
 * and needs the bus to stop its hardware. HardwareStopped needs the kernel to
 * confirm the stop. Stopped and StopUnsupported are final until the host's
 * devices are removed.
 */
enum DmDmaHostState {
    DmDmaHostReady,
    DmDmaHostStopPending,
    DmDmaHostStopPrepared,
    DmDmaHostHardwareStopped,
    DmDmaHostStopped,
    DmDmaHostStopUnsupported
};

/**
 * @brief DMA registration and recovery state for one host.
 * All fields are protected by g_dmDmaLock. Device is the registry ID that the
 * bus reports as HostId in its DMA description, not a host number that only
 * the bus understands. It names one recovery group: a PCI function on its own,
 * the lowest function of a PCI function group for all of its members, the RP1
 * function for its children, a platform or ACPI device with a direct route on
 * its own, or the platform bus for all of its devices with a translated route.
 * New DMA work is only allowed in the Ready state. Once a stop has been
 * requested the host stays blocked until its devices are removed, even after
 * the stop has finished. RetryAt is when a stop that did not finish is tried
 * again, and RetryDelay is the delay in milliseconds that led to it. RetryDelay
 * is zero while no attempt has failed.
 */
typedef struct DmDmaHost {
    struct DmDmaHost*   Next;
    uuid_t              Device;
    unsigned int        Devices;
    enum DmDmaHostState State;
    OSDmaStopTicket_t   Ticket;
    OSTimestamp_t       RetryAt;
    unsigned int        RetryDelay;
} DmDmaHost_t;

/**
 * @brief The last binding request for a device, and the lease that keeps its bus alive.
 * RequestId and Principal are kept when the binding goes idle, so the driver
 * cannot reopen a retired request and no other driver can bind. They are
 * cleared only once the process of the driver has ended and its lease is gone
 * (DmDmaForgetDriver). Result and Lease only describe the current generation.
 * Idle is remembered until any host stop that is needed has finished.
 */
typedef struct DmDmaBinding {
    uint64_t             Principal;
    uint64_t             RequestId;
    OSDmaBindingResult_t Result;
    struct DmDmaLease*   Lease;
    bool                 Idle;
} DmDmaBinding_t;

enum DmDmaRouteState {
    DmDmaRouteUnavailable,
    DmDmaRouteReady,
    DmDmaRouteChanged
};

/**
 * @brief How far the DMA domain of a domain record has come in the kernel.
 * NotCreated means that the kernel has no domain yet, so creating it can be
 * tried, or tried again. Created means that the domain exists in the kernel.
 * Refused means that the kernel turned the domain down. The devices of a
 * refused domain get no DMA, and the kernel is not asked again.
 */
enum DmDmaDomainState {
    DmDmaDomainNotCreated,
    DmDmaDomainCreated,
    DmDmaDomainRefused
};

/**
 * @brief One DMA domain of translated routes, and the devices that use it.
 * A domain is a set of device addresses in the kernel that an IOMMU translates
 * to memory. All fields are protected by g_dmDmaLock.
 *
 * LowestDevice names the record: it is the lowest device ID among the device
 * and the other members of its route. The members of a PCI function group all
 * find the same record this way, whichever of them registers first. A device
 * without other members names a record of its own. The recovery host cannot
 * name the record, because the devices of a platform bus with a translated
 * route share one host and each have their own domain.
 *
 * Id names the domain in the kernel and is only valid in the Created state. It
 * is saved as soon as the domain is created, so a retried registration only
 * registers the device into the same domain again. Creating a second domain
 * would fail, because the first one still reserves the device's requester ID.
 *
 * Members counts the device records that point at this record. A device on its
 * own is the only member. The PCI functions of a group share one record
 * (docs/iommu-patch-5d.md). When the last member is removed, a Created domain
 * is destroyed in the kernel and the record is freed.
 */
typedef struct DmDmaDomain {
    struct DmDmaDomain*   Next;
    uuid_t                LowestDevice;
    enum DmDmaDomainState State;
    OSDmaDomainId_t       Id;
    unsigned int          Members;
} DmDmaDomain_t;

/**
 * @brief Everything deviced remembers about one device's DMA for its whole lifetime.
 * This is the saved route, the kernel's attachment ID and the binding history.
 * A Ready route with a zero ID means registration failed. It can be retried
 * using the saved description, and until then the device has no DMA.
 * DmPublicationPrepareDma does not try again after a permanent error, and the
 * record then stays like this. Changed blocks any new binding until the device
 * is removed. If the first registration fails, the kernel side is cancelled, so
 * removal can simply drop a record whose ID is still zero.
 *
 * Domain is the domain record of a translated route. It is set when this record
 * is created and stays set until the device is removed, also when the kernel
 * refused the domain and the route became Unavailable. It is NULL for a direct
 * route and for a device that never had a route.
 */
typedef struct DmDmaAttachment {
    struct DmDmaAttachment* Next;
    uuid_t                  Device;
    enum DmDmaRouteState    RouteState;
    DmDmaDescription_t      Description;
    OSDmaAttachmentId_t     Id;
    DmDmaDomain_t*          Domain;
    DmDmaHost_t*            Host;
    DmDmaBinding_t          Binding;
} DmDmaAttachment_t;

enum DmDmaManagerState {
    DmDmaManagerNotStarted,
    DmDmaManagerUnavailable,
    DmDmaManagerReady
};

/**
 * @brief All DMA state in the service, protected by g_dmDmaLock.
 * When the manager is Unavailable, all records and bus leases are kept until
 * they can be removed safely.
 *
 * Devices lists the record of every device that was registered here.
 * DeviceCount counts only the ones with a DMA route, which are the ones that
 * have a host record. It is at most DMA_MANAGER_MAX_ATTACHMENTS, the size of
 * the kernel's table.
 */
typedef struct DmDmaState {
    enum DmDmaManagerState ManagerState;
    uuid_t                 Manager;
    unsigned int           DeviceCount;
    DmDmaAttachment_t*     Devices;
    DmDmaHost_t*           Hosts;
    DmDmaDomain_t*         Domains;
} DmDmaState_t;

extern struct usched_mtx g_dmDmaLock;
extern DmDmaState_t      g_dmDmaState;

/**
 * @brief Read pending kernel events. Needs g_dmDmaLock. Does not stop any hardware.
 */
__EXTERN oserr_t
DmDmaDrainEventsLocked(void);

/** 
 * @brief Fail if a different principal has already bound this device. Needs g_dmDmaLock.
 * The saved principal stays until DmDmaForgetDriver clears it after the exit
 * of that driver.
 */
__EXTERN oserr_t
DmDmaCheckAssignmentLocked(
    _In_ uuid_t   device,
    _In_ uint64_t principal);

/**
 * @brief Check that a request may turn DMA on for a device. Needs g_dmDmaLock.
 * The caller must be the driver of the device (DmDeviceCheckDriver) and hold a
 * live DMA binding for it, on a host that has not been stopped. The binding is
 * asked of the kernel again, because a saved grant does not prove the driver
 * still holds it. Keep the lock held until the bus has run the request, so
 * DMA recovery cannot retire the binding in between.
 *
 * @param device Registered device the request is for.
 * @param principal Sender identity supplied by the kernel.
 * @return OS_EOK, the error of DmDeviceCheckDriver, OS_ENOTSUPPORTED when the
 *         device has no DMA route, OS_ECANCELLED when the binding is missing,
 *         retired or blocked, or the kernel's error from the binding check.
 */
__EXTERN oserr_t
DmDmaCheckControlLocked(
    _In_ uuid_t   device,
    _In_ uint64_t principal);

/**
 * @brief Subscribe to kernel events. Call once while the manager starts, before any registration.
 */
__EXTERN oserr_t
DmDmaRecoveryInitialize(
    _In_ uuid_t manager);

/**
 * @brief Register a device's fixed DMA route with the kernel, once. If the error
 * is temporary, the saved route is kept so registration can be retried.
 * A translated route first gets a DMA domain, which the members of a PCI
 * function group share. The first member that registers creates it for all of
 * them. When the kernel refuses that domain with OS_ENOTSUPPORTED, OS_ENOENT,
 * OS_ETIMEOUT or OS_EBUSY, every member is kept without DMA and OS_EOK is
 * returned for each. A device with a route gets OS_EOVERFLOW and no record when
 * DMA_MANAGER_MAX_ATTACHMENTS devices have one already.
 */
__EXTERN oserr_t
DmDmaRegisterDevice(
    _In_ uuid_t device);

/**
 * @brief Fills the memory window list of a DMA domain request from the
 * translated routes of the domain's requesters.
 *
 * The kernel keeps these windows out of the device addresses of the domain.
 * It cannot look them up itself, so a window left out here stays usable as a
 * device address, and DMA to it can reach another device instead of memory.
 * Each route lists the memory windows of the PCI root above its requester.
 * Every window is added once: a window equal in every field to one already in
 * the list, as when two requesters sit below one root, is skipped. A root
 * without memory windows adds nothing.
 *
 * @param routes     Translated routes, one for each requester of the domain.
 * @param routeCount Number of entries in routes.
 * @param parameters Request whose Windows and WindowCount are filled in. It
 *                   must come zeroed, with WindowCount 0.
 * @return OS_EOK on success. OS_EINVALPARAMS if a route is not translated or
 *         lists more than DM_DMA_MAX_ROOT_WINDOWS windows, or if WindowCount
 *         is not 0. OS_ENOTSUPPORTED if the routes have more than
 *         DMA_DOMAIN_MAX_WINDOWS different windows. On failure the window
 *         list of parameters is zero again.
 */
__EXTERN oserr_t
DmDmaGatherDomainWindows(
    _In_    const DmDmaDescription_t* routes,
    _In_    uint32_t                  routeCount,
    _InOut_ OSDmaDomainParameters_t*  parameters);

/**
 * @brief One step of the DMA cleanup after the process of a device's driver
 * has ended (DmDeviceDriverLost). Reads the pending kernel events, which
 * releases the lease of a binding that went idle through the existing path
 * (DmDmaLeaseRelease). When the device holds no
 * lease any more, the saved principal, request ID and result of the binding
 * are cleared, so DmDmaCheckAssignmentLocked accepts the next driver. Takes
 * g_dmDmaLock. The caller retries with a bound while OS_EBUSY is returned.
 *
 * @param device Registered device whose driver has ended.
 * @param principal Principal of the driver that has ended. A binding saved for
 *                  another principal is left as it is.
 * @return OS_EOK when no lease is held (or the device has no DMA record),
 *         OS_EBUSY while the lease is still held, OS_ENOTSUPPORTED when the
 *         lease stays because the host cannot stop its hardware
 *         (DmDmaHostStopUnsupported), or the error of the event read. The
 *         saved binding is kept unless OS_EOK is returned.
 */
__EXTERN oserr_t
DmDmaForgetDriver(
    _In_ uuid_t   device,
    _In_ uint64_t principal);

/**
 * @brief Remove the kernel's DMA state for a device once its removal has started.
 * On error the record is kept, so the removal can be tried again. The DMA
 * domain of a translated route is destroyed after the attachment of its last
 * member is removed. A failed destroy is logged and does not keep the record,
 * so the domain then stays in the kernel until reboot.
 */
__EXTERN oserr_t
DmDmaRemoveDevice(
    _In_ uuid_t device);

/**
 * @brief Stop all DMA below a registered host, using the bus's own stop callback.
 * This takes a temporary request on the host, so it also works while the host is
 * being removed. If the bus has no stop callback, this returns OS_ENOTSUPPORTED.
 * Only the PCI bus can stop, by turning bus mastering off on the function that
 * is the host and on the other members of its function group (__PciStopDma).
 */
__EXTERN oserr_t
DmDeviceStopDma(
    _In_ uuid_t host);

/**
 * @brief Bind a registered device to its assigned driver. Each attempt carries a
 * request ID, so the same request can be repeated safely.
 * The sender is identified by its full principal from the transport. The kernel
 * checks the same live request again. A request that was retired, or that is
 * older than the saved one, cannot be reopened.
 * @param principal Sender identity supplied by the kernel, never read from the request.
 * @param device Registered device that is assigned to this sender.
 * @param requestId Nonzero and increasing with each new request. Must be below UINT64_MAX.
 * @param bindingOut Receives the driver's grant and generation. Only set on success.
 * @param flagsOut Receives the DMA_CONTEXT_* flags (ddk/dma/dma.h) of the device's
 * route. Only set on success.
 * @return OS_EOK, OS_EBUSY if an earlier request is still live, OS_ECANCELLED if
 * the request was retired or the route is blocked, or an authentication,
 * preparation or kernel error.
 */
__EXTERN oserr_t
DmDmaBind(
    _In_  uint64_t              principal,
    _In_  uuid_t                device,
    _In_  uint64_t              requestId,
    _Out_ OSDmaBindingResult_t* bindingOut,
    _Out_ uint32_t*             flagsOut);

/**
 * @brief Reads a device's DMA settings without preparing hardware or taking a lease.
 *
 * Holds a temporary request on the device, so it cannot be freed while the bus
 * DescribeDma callback runs without the registry lock. If device removal
 * starts during the callback, the result is thrown away and this returns OS_EBUSY.
 *
 * @param deviceId Registered device ID whose DescribeDma callback should run.
 * @param descriptionOut Filled in only on success (with DeviceId set by the
 *                       device manager). No lease is kept, so this data does
 *                       not keep the bus alive and may go stale if the device
 *                       is reset. Callers that need the route to stay the same
 *                       during publication must watch for host changes.
 * @return OS_EOK on success, OS_EINVALPARAMS if descriptionOut is NULL, OS_ENOENT
 *         if the device is missing, OS_EBUSY if removal started, OS_EOVERFLOW if
 *         too many requests are active, OS_ENOTSUPPORTED if no DMA route exists,
 *         or the bus callback's error.
 */
__EXTERN oserr_t
DmDeviceDescribeDma(
    _In_  uuid_t              deviceId,
    _Out_ DmDmaDescription_t* descriptionOut);

/**
 * @brief Prepares DMA for a device and hands back a lease that keeps it alive.
 *
 * A lease is a hold on the device entry that stops it from being removed while
 * a driver is using DMA. It also keeps the bus from stopping the device
 * (DmDeviceDmaInUse). The lease is counted before PrepareDma runs, so a stop
 * can never miss it. This also takes a temporary request on the device, which
 * keeps the entry valid while PrepareDma runs without the registry lock. If
 * PrepareDma fails, or device removal starts during the call, the lease is
 * given back and *leaseOut stays NULL.
 *
 * Production callers hold the DMA lifecycle mutex from preparation until the
 * route has been checked, so assignment and recovery cannot change in between.
 *
 * @param deviceId Registered device ID that implements PrepareDma.
 * @param principal Calling process ID verified by the IPC server (never read
 *                  from the request payload).
 * @param leaseOut Address of a NULL lease pointer. Left unchanged on failure.
 *                 A lease only stops deviced from removing the device entry.
 *                 The caller must still stop the device from being reset while
 *                 it prepares and uses the description, and must stop DMA
 *                 before releasing the lease.
 * @return OS_EOK on success, OS_EPERMISSIONS for an unassigned principal,
 *         OS_EOVERFLOW if the principal cannot fit the existing bus interface,
 *         OS_EINVALPARAMS if leaseOut is NULL, OS_EBUSY if *leaseOut is already
 *         set or the device is being removed, or a lookup, memory, count
 *         overflow, or bus error.
 */
__EXTERN oserr_t
DmDevicePrepareDmaForPrincipal(
    _In_    uuid_t              deviceId,
    _In_    uint64_t            principal,
    _InOut_ struct DmDmaLease** leaseOut);

/**
 * @brief Returns the DMA description stored inside an active lease.
 *
 * @param lease Active lease pointer, or NULL.
 * @return Read-only description pointer, or NULL if lease is NULL. Do not
 *         use this pointer after DmDmaLeaseRelease, and do not keep copies of
 *         its addresses across a hardware reset.
 */
__EXTERN const struct DmDmaDescription*
DmDmaLeaseGetDescription(
    _In_ const struct DmDmaLease* lease);

/**
 * @brief Releases a DMA lease and clears the caller's pointer to NULL.
 *
 * Still works after device removal has started, so retiring a binding can
 * drop its lease and let a retried removal finish. Lowers the device's lease
 * count by one and frees the lease. Once the count is zero, the bus may stop
 * the device and release its clocks and supplies. Callers must stop any running
 * DMA and free DMA buffers first.
 *
 * @param lease Address of the caller's lease pointer. Passing NULL or a
 *              pointer to NULL does nothing. Do not release the same slot from
 *              two threads at once. Never copy the pointer to release it from
 *              two places, because a slot holds a single lease and is not
 *              reference counted.
 */
__EXTERN void
DmDmaLeaseRelease(
    _InOut_ struct DmDmaLease** lease);

#endif //!__DEVICED_DMA_PRIVATE_H__
