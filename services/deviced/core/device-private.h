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
 * The device registry as the files in core/ see it: the record of one device,
 * the request count that keeps a record alive outside the registry lock, and
 * the request handlers that requests.c calls for the device protocol.
 */

#ifndef __DEVICED_DEVICE_PRIVATE_H__
#define __DEVICED_DEVICE_PRIVATE_H__

#include <device-bus.h>
#include <dma-types.h>
#include <ds/list.h>
#include <gracht/types.h>
#include <os/usched/mutex.h>

// Forward declarations
struct gracht_message;

/**
 * @brief Where a registered device is in its life inside deviced.
 */
enum DmDeviceState {
    // No driver has been asked for. A driver refresh may start a lookup.
    DmDeviceNoDriver = 0,
    // A driver lookup is running or has matched. No second lookup is started.
    // DriverId says whether the driver has registered for the device yet.
    DmDeviceDriverRequested,
    // Removal has started and the device never leaves this state. New requests
    // and leases are turned away while existing ones finish and drain.
    DmDeviceRemoving,
    // The process of the driver has ended, and DmDeviceDriverLost undoes what
    // it left behind. New requests, DMA binds and driver lookups are turned
    // away as in removal. The device goes back to DmDeviceNoDriver once the
    // cleanup is done, or stays in removal when that started meanwhile. When
    // a request of the ended driver never returns, the cleanup stops and the
    // device stays in this state with its driver set, and only its removal
    // ends it.
    DmDeviceDriverEnded
};

/**
 * @brief The process that registers a device.
 * Principal is the kernel's identity of the process. Only that process may remove
 * the device. Client is its connection to deviced, which gets the driver_ended
 * event of the device. It must be registered with the server of deviced. It is
 * GRACHT_CONN_INVALID when the process cannot get the event.
 */
struct DmDeviceRegistrant {
    uint64_t      Principal;
    gracht_conn_t Client;
};

/**
 * @brief Whether the clients of deviced still have to hear that a device is gone
 * (device_update).
 */
enum DmClientNotice {
    // No. The driver announced no protocol, or it still runs, or the clients
    // were told.
    DmClientNoticeNone = 0,
    // The driver had announced a protocol and is cleared, but nothing proved that
    // DMA has ended. The removal of the device sends the event with the proof of
    // the bus.
    DmClientNoticeDue
};

/**
 * @brief One registered device inside deviced, protected by g_dmDevicesLock.
 *
 * ActiveRequests counts in-flight operations (such as ioctls or DescribeDma)
 * that run without g_dmDevicesLock held, so the entry and its Bus.Context stay
 * valid until those calls finish.
 *
 * DmaLeases counts the DMA leases on the device (struct DmDmaLease). It is the
 * only count of DMA users, and the buses read it with DmDeviceDmaInUse. It goes
 * up before the bus is asked to prepare DMA, and down when the bus refuses or
 * the lease is released. The DMA request holds an ActiveRequests count until
 * the bus has answered.
 *
 * RegistrantPrincipal names the process that registered the device, or is 0 for
 * a device that deviced published itself. A device with a registering process
 * is in DmDeviceRemoving only while DmDeviceUnregister runs for it, or after
 * that failed. RegistrantClient is the connection of that process, which gets
 * driver_ended. It is only used with a registering process.
 */
typedef struct DmDevice {
    element_t                 Header;
    uuid_t                    DriverId;
    uint64_t                  DriverPrincipal;
    enum DmDeviceState        State;
    unsigned int              Flags;
    Device_t*                 Device;
    list_t                    Protocols; // list<struct __DmDeviceProtocol>
    enum DmClientNotice       ClientNotice;
    DmDeviceDescriptionKind_t Kind;
    DmDeviceBus_t             Bus;
    uint64_t                  RegistrantPrincipal;
    gracht_conn_t             RegistrantClient;
    unsigned int              ActiveRequests;
    unsigned int              DmaLeases;
} DmDevice_t;

/**
 * @brief Holds an active DMA lease on a device and a copy of its DMA settings.
 * As long as this lease exists, Device->DmaLeases stays nonzero and the device
 * cannot be destroyed. Leases have no timeout and stay active until released.
 */
struct DmDmaLease {
    DmDevice_t*             Device;
    struct DmDmaDescription Description;
};

// Protects the device list in devices.c and per-device fields above. Drop this
// lock before invoking Bus.Operations callbacks, since bus code may take its
// own locks or trigger device removal.
extern struct usched_mtx g_dmDevicesLock;

/**
 * @brief Looks up a registered device by ID while g_dmDevicesLock is held.
 * Does not increment any reference count. Keep g_dmDevicesLock held, or acquire
 * a request or DMA lease before unlocking, so the entry cannot be freed.
 *
 * @param deviceId Registered device ID.
 * @return Device entry, or NULL if no matching device is registered.
 */
__EXTERN DmDevice_t*
DmDeviceFindLocked(
    _In_ uuid_t deviceId);

/**
 * @brief Increments ActiveRequests on a device so it stays valid outside the lock.
 * Takes and releases g_dmDevicesLock internally, and leaves deviceOut unchanged
 * if the call fails. Fails with OS_EBUSY once device removal, or the cleanup
 * after the exit of its driver (DmDeviceDriverEnded), has started.
 *
 * @param deviceId Registered device ID.
 * @param deviceOut Receives the device pointer, valid until DmDeviceRequestRelease.
 * @return OS_EOK on success, OS_ENOENT if missing, OS_EBUSY if removing or
 *         its driver has ended, or
 *         OS_EOVERFLOW if ActiveRequests would wrap.
 */
__EXTERN oserr_t
DmDeviceRequestAcquire(
    _In_  uuid_t       deviceId,
    _Out_ DmDevice_t** deviceOut);

/**
 * @brief Decrements ActiveRequests on a device acquired via DmDeviceRequestAcquire.
 * Takes and releases g_dmDevicesLock internally. Once this returns, another
 * thread may destroy device unless another request or DMA lease is active.
 *
 * @param device Entry returned by DmDeviceRequestAcquire.
 */
__EXTERN void
DmDeviceRequestRelease(
    _In_ DmDevice_t* device);

/**
 * @brief Checks that principal is the driver assigned to a device.
 * Takes and releases g_dmDevicesLock internally and needs no other lock. The
 * driver of a device is set once. It is cleared by DmDeviceDriverLost after the
 * driver's process has ended, or by the removal of the device
 * (DmDeviceUnregister), and both wait for its last request first. Removal
 * and that cleanup can still start after a passed check, and
 * DmDeviceRequestAcquire checks for both again.
 *
 * @param deviceId Registered device ID.
 * @param principal Sender identity supplied by the kernel. All 64 bits are compared.
 * @return OS_EOK, OS_ENOENT if the device is missing, OS_EBUSY if its removal
 *         or the cleanup after its driver's exit has started, or
 *         OS_EPERMISSIONS if principal is 0 or not its driver.
 */
__EXTERN oserr_t
DmDeviceCheckDriver(
    _In_ uuid_t   deviceId,
    _In_ uint64_t principal);

/**
 * @brief The driver of a device when its removal started, for
 * DmDeviceUnregister. DriverId is UUID_INVALID without a driver, which is also
 * so for a device that waits for a driver that still starts.
 */
struct DmDeviceRemoval {
    uuid_t   DriverId;
    uint64_t DriverPrincipal;
};

/**
 * @brief Removes a device that another process has registered (sys_device
 * unregister). See core/removal.c for the steps. The call waits for the driver
 * of the device and must be made with no lock held, from a job of its own.
 *
 * @param deviceId Device to remove.
 * @param principal Sender identity supplied by the kernel, or 0 without one.
 * @param flags DEVICE_UNREGISTER_FLAG values of the request.
 * @return The answer to the request, as listed at unregister in
 *         protocols/device.gr.
 */
__EXTERN oserr_t
DmDeviceUnregister(
    _In_ uuid_t       deviceId,
    _In_ uint64_t     principal,
    _In_ unsigned int flags);

/**
 * @brief Starts the removal of a device: checks the caller and the device, and
 * then sets DmDeviceRemoving. A refused removal changes nothing. Takes
 * g_dmDevicesLock internally. Call it through DmDriverBeginRemoval.
 *
 * @param deviceId Device to remove.
 * @param principal Sender identity supplied by the kernel, or 0 without one.
 * @param removalOut Receives the driver on success.
 * @return OS_EOK, OS_ENOENT if the device is missing, OS_EPERMISSIONS if
 *         principal is 0 or did not register the device, or OS_EBUSY if the
 *         device is being removed already or has child devices.
 */
__EXTERN oserr_t
DmDeviceBeginRemoval(
    _In_  uuid_t                  deviceId,
    _In_  uint64_t                principal,
    _Out_ struct DmDeviceRemoval* removalOut);

/**
 * @brief What tells deviced that the DMA of a device has ended when its driver
 * is cleared. Clients get device_update only with such a proof, as they free
 * the memory they shared with the driver.
 */
enum DmDmaProof {
    // Nothing. The device is removed, and its bus could not stop it.
    DmDmaProofNone,
    // The DMA lease of the driver was released. This proves nothing for a USB
    // device, which has no lease.
    DmDmaProofLease,
    // The process that removes the device says that its bus has ended the DMA
    // (DEVICE_UNREGISTER_FLAG_DMA_ENDED).
    DmDmaProofBus
};

/**
 * @brief Clears the driver of a device whose removal has started, with the
 * steps 2 to 6 of DmDeviceDriverLost. When a cleanup after the driver's exit
 * was running already, it is waited for first, and only what it left is done.
 * Must be called with no lock held, by the removal.
 *
 * Clients get device_update when the proof is DmDmaProofBus, no DMA lease is
 * left and the driver had announced a protocol. This also holds for a driver that
 * ended earlier, when the clients were not told then.
 *
 * @param deviceId Device in DmDeviceRemoving.
 * @param proof DmDmaProofBus or DmDmaProofNone.
 * @return OS_EOK when the device has no driver and no request any more,
 *         OS_ENOENT if the device is missing, or OS_ETIMEOUT when a request
 *         that runs inside deviced did not return in 30 seconds.
 */
__EXTERN oserr_t
DmDeviceReleaseDriver(
    _In_ uuid_t          deviceId,
    _In_ enum DmDmaProof proof);

/**
 * @brief Counts the registered devices. Takes g_dmDevicesLock internally.
 *
 * @return The number of devices, those that are being removed included.
 */
__EXTERN unsigned int
DmDevicesCount(void);

/**
 * @brief Runs a device control (ioctl) request from a driver on the bus of the device.
 * Only the driver assigned to the device may send requests. A request that
 * turns DMA on (bus mastering, or the DeviceStart stage) also needs a live DMA
 * binding for that driver, and runs under the DMA lock from the binding check
 * until the bus has run it. Every other request runs without the DMA lock.
 * The device is kept alive with a request count while the bus runs the request.
 *
 * @param principal Sender identity supplied by the kernel, never read from the request.
 * @param deviceId Registered device the request is for.
 * @param request Control request code to run.
 * @param buffer Input and output buffer whose layout depends on request.
 * @param length Size of buffer in bytes.
 * @return OS_EOK, OS_EPERMISSIONS if principal is not the assigned driver,
 *         OS_EOVERFLOW if principal does not fit the bus interface,
 *         OS_ENOTSUPPORTED if the bus has no Control operation, or the error
 *         of a lookup, the DMA check or the bus.
 */
__EXTERN oserr_t
DmHandleIoctl(
    _In_    uint64_t            principal,
    _In_    uuid_t              deviceId,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length);

/**
 * @brief Reads or writes one configuration register of a device for its driver.
 * Only the driver assigned to the device may send requests. The bus checks the
 * register offset and the width. Runs without the DMA lock, because no bus
 * lets a register write turn DMA on.
 *
 * @param principal Sender identity supplied by the kernel, never read from the request.
 * @param deviceId Registered device the register belongs to.
 * @param direction DEVICEMANAGER_IOCTL_EXT_READ or DEVICEMANAGER_IOCTL_EXT_WRITE.
 * @param command Register offset.
 * @param value Value to write. Ignored for a read.
 * @param width Access size in bytes.
 * @param valueOut Receives the value read. A write and a failed call leave value in it.
 * @return OS_EOK, OS_EINVALPARAMS if valueOut is NULL, OS_EPERMISSIONS if
 *         principal is not the assigned driver, OS_EOVERFLOW if principal does
 *         not fit the bus interface, OS_ENOTSUPPORTED if the bus has no
 *         AccessRegister operation, or the error of a lookup or the bus.
 */
__EXTERN oserr_t
DmHandleIoctl2(
    _In_  uint64_t     principal,
    _In_  uuid_t       deviceId,
    _In_  int          direction,
    _In_  unsigned int command,
    _In_  size_t       value,
    _In_  unsigned int width,
    _Out_ size_t*      valueOut);

/**
 * @brief Records that the driver of a device serves a protocol, and tells
 * every subscriber about it. A device without a driver, a device that is being
 * removed and a protocol the device already has are ignored.
 *
 * @param deviceID Registered device whose driver serves the protocol.
 * @param protocolName Name of the protocol. The registry keeps a copy.
 * @param protocolID ID of the protocol, unique within the device.
 */
__EXTERN void
DmHandleRegisterProtocol(
    _In_ uuid_t      deviceID,
    _In_ const char* protocolName,
    _In_ uint16_t    protocolID);

/**
 * @brief Sends the sender of a message one event for each device whose driver
 * serves a protocol. Devices that are being removed are left out.
 *
 * @param message Request whose client receives the events.
 * @param protocolID ID of the protocol to look for.
 */
__EXTERN void
DmHandleGetDevicesByProtocol(
    _In_ struct gracht_message* message,
    _In_ uint16_t               protocolID);

/**
 * @brief Called by DmDevicesDriverLinks for each pair of drivers where the
 * first serves a device below a device of the second.
 *
 * @param context The context given to DmDevicesDriverLinks.
 * @param driverHandle Endpoint of the driver of the lower device.
 * @param parentDriverHandle Endpoint of the driver of a device above it.
 */
typedef void (*DmDriverLinkFn)(
    _In_ void*  context,
    _In_ uuid_t driverHandle,
    _In_ uuid_t parentDriverHandle);

/**
 * @brief Report the parent links between drivers. For each device with a
 * driver, every device above it (ParentId, then that device's ParentId and so
 * on) that has another driver gives one call. A device that has no driver,
 * such as a PCI bridge that deviced serves itself, is passed through, so the
 * drivers on both sides of it are linked. The same pair may be reported more
 * than once. Takes g_dmDevicesLock and calls link with it held, so link must
 * not call back into the registry.
 *
 * @param link Called for each pair.
 * @param context Passed to link.
 */
__EXTERN void
DmDevicesDriverLinks(
    _In_ DmDriverLinkFn link,
    _In_ void*          context);

#endif //!__DEVICED_DEVICE_PRIVATE_H__
