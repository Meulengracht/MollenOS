/**
 * Copyright 2023, Philip Meulengracht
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
 * USB Definitions and Structures
 * Common types and functions for USB devices and transfers.
 */

#ifndef _USB_INTERFACE_H_
#define _USB_INTERFACE_H_

#include <ddk/ddkdefs.h>
#include <ddk/bufferpool.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/usb.h>
#include <ddk/service.h>
#include <ds/mstring.h>
#include <usb/definitions.h>

// USB constants and flags.
#define USB_DEVICE_CLASS     0x0000CABB
#define USB_TRANSACTIONCOUNT 3

// Time limit of a control request made with UsbExecutePacket, in milliseconds.
#define USB_CONTROL_TIMEOUT_MS 5000

enum USBTransferCode {
    USBTRANSFERCODE_INVALID,

    // HCD Error Codes
    USBTRANSFERCODE_SUCCESS,
    USBTRANSFERCODE_CANCELLED,
    USBTRANSFERCODE_NOBANDWIDTH,

    // Transaction Error Codes
    USBTRANSFERCODE_STALL,
    USBTRANSFERCODE_NORESPONSE,
    USBTRANSFERCODE_DATATOGGLEMISMATCH,
    USBTRANSFERCODE_BUFFERERROR,
    USBTRANSFERCODE_NAK,
    USBTRANSFERCODE_BABBLE, // CRC/Bitstuffing

    // Client Error Codes. These never cross the controller protocol.
    USBTRANSFERCODE_TIMEOUT // No answer before the time limit of the request
};

enum USBControllerKind {
    USBCONTROLLER_KIND_UHCI,
    USBCONTROLLER_KIND_OHCI,
    USBCONTROLLER_KIND_EHCI,
    USBCONTROLLER_KIND_XHCI
};

enum USBSpeed {
    USBSPEED_LOW,       // 1.0 / 1.1
    USBSPEED_FULL,      // 1.0 / 1.1 / 2.0 (HID)
    USBSPEED_HIGH,      // 2.0
    USBSPEED_SUPER,     // 3.0
    USBSPEED_SUPER_PLUS // 4.0
};

enum USBTransferDirection {
    USBTRANSFER_DIRECTION_IN,
    USBTRANSFER_DIRECTION_OUT
};

enum USBTransferType {
    USBTRANSFER_TYPE_CONTROL,
    USBTRANSFER_TYPE_BULK,
    USBTRANSFER_TYPE_INTERRUPT,
    USBTRANSFER_TYPE_ISOC,
};

/**
 * @brief Connection state and speed of a USB controller port.
 */
typedef struct USBPortDescriptor {
    enum USBSpeed Speed;
	int           Enabled;
	int           Connected;
} USBPortDescriptor_t;

/**
 * @brief USB controller type, bus device and port states.
 */
typedef struct USBControllerDevice {
    BusDevice_t            Device;
    enum USBControllerKind Kind;
    USBPortDescriptor_t    Ports[USB_MAX_PORTS];
} USBControllerDevice_t;

/**
 * @brief Hub, port, device and endpoint addresses for a USB packet.
 */
typedef struct USBAddress {
    uint8_t HubAddress;
    uint8_t PortAddress;
    uint8_t DeviceAddress;
    uint8_t EndpointAddress;
} USBAddress_t;

typedef struct usb_device_interface_setting {
	usb_interface_descriptor_t base;
	usb_endpoint_descriptor_t* endpoints;
} usb_device_interface_setting_t;

typedef struct usb_device_interface {
	usb_device_interface_setting_t* settings;
	int                             settings_count;
} usb_device_interface_t;

typedef struct usb_device_configuration {
	usb_config_descriptor_t base;
	usb_device_interface_t* interfaces;
} usb_device_configuration_t;

/**
 * @brief Position in the bytes of a configuration descriptor, for
 * UsbDescriptorWalkNext.
 */
typedef struct usb_descriptor_walk {
    const uint8_t* bytes;
    size_t         length;
    size_t         offset;
} usb_descriptor_walk_t;

typedef struct USBTransfer {
    USBAddress_t              Address;
    enum USBTransferType      Type;
    enum USBTransferDirection Direction;
    enum USBSpeed             Speed;
	uint16_t                  MaxPacketSize;
	uint16_t                  Flags;
    uuid_t                    BufferHandle;
    uint32_t                  BufferOffset;
    uint32_t                  Length;
    uint8_t                   PeriodicBandwith;
    uint8_t                   PeriodicInterval;
} USBTransfer_t;

/**
 * USBTransfer_t::Flags bits.
 */
#define USB_TRANSFER_NO_NOTIFICATION 0x01
#define USB_TRANSFER_SHORT_NOT_OK    0x02

#define USB_TRANSFER_ENDPOINT_CONTROL NULL

extern oserr_t       UsbInitialize(void);
extern void          UsbCleanup(void);
extern BufferPool_t* UsbRetrievePool(void);

/**
 * @brief Initialize the fields common to all USB transfers.
 *
 * @param transfer
 * @param device
 * @param endpoint
 * @param type
 * @param direction
 * @param flags
 * @param dataBufferHandle
 * @param dataBufferOffset
 * @param dataLength
 */
extern void
UsbTransferInitialize(
        _In_ USBTransfer_t*             transfer,
        _In_ usb_device_context_t*      device,
        _In_ usb_endpoint_descriptor_t* endpoint,
        _In_ enum USBTransferType       type,
        _In_ enum USBTransferDirection  direction,
        _In_ unsigned int               flags,
        _In_ uuid_t                     dataBufferHandle,
        _In_ size_t                     dataBufferOffset,
        _In_ size_t                     dataLength);

/**
 * @brief Queues a control or bulk transfer and waits for the controller to
 * answer it. The pipe and the driver must exist.
 *
 * With a time limit, a transfer that is not answered in time is cancelled
 * through the controller's dequeue call, the same way UsbExecutePacket cancels
 * a control request. The controller answers the cancelled transfer once it has
 * stopped the endpoint, and only then may the transfer buffer be used again.
 *
 * @param deviceContext The device to queue the transfer for.
 * @param transfer The transfer description, see UsbTransferInitialize.
 * @param timeoutMs The longest wait for the answer, in milliseconds. 0 means
 *        no time limit: the call waits until the controller answers.
 * @param transferResultOut Receives the transfer code. USBTRANSFERCODE_TIMEOUT
 *        when the answer did not come in time.
 * @param bytesTransferredOut Receives the number of bytes transferred.
 * @return OS_EOK when the controller answered. OS_ETIMEOUT when it did not
 *         answer in time and confirmed the cancel: the buffer is free again.
 *         OS_EINPROGRESS when it did not answer in time and did not confirm
 *         the cancel either: the controller may still write into the buffer,
 *         so the caller must never reuse or free it. Any other error comes
 *         from the request itself. Without a time limit neither OS_ETIMEOUT
 *         nor OS_EINPROGRESS is returned.
 */
extern oserr_t
UsbTransferQueue(
        _In_  usb_device_context_t* deviceContext,
        _In_  USBTransfer_t*        transfer,
        _In_  uint32_t              timeoutMs,
        _Out_ enum USBTransferCode* transferResultOut,
        _Out_ size_t*               bytesTransferredOut);

/**
 * Queues a new Interrupt or Isochronous transfer. This transfer is
 * persistant untill device is disconnected or Dequeue is called.
 * Returns TransferFinished on success.
 * @param deviceContext
 * @param transfer
 * @param transferIdOut
 * @return
 */
extern oserr_t
UsbTransferQueuePeriodic(
        _In_  usb_device_context_t* deviceContext,
        _In_  USBTransfer_t*        transfer,
        _Out_ uuid_t*               transferIdOut);

/**
 * @brief Reset an interrupt or isochronous transfer after clearing its stall. The
 * controller driver must answer within USB_CONTROL_TIMEOUT_MS, and a later answer is
 * dropped.
 *
 * @param deviceContext The device the transfer was queued for.
 * @param transferId The ID from UsbTransferQueuePeriodic.
 * @return The answer of the controller driver, or OS_ETIMEOUT when none came in time. The
 *         transfer may run again all the same then.
 */
extern oserr_t
UsbTransferResetPeriodic(
        _In_ usb_device_context_t* deviceContext,
        _In_ uuid_t                transferId);

/**
 * Dequeues an existing periodic transfer from the given controller. The transfer
 * and the controller must be valid. The controller driver must answer within 2
 * seconds, and a later answer is dropped.
 * @param deviceContext The device the transfer was queued for.
 * @param transferId The ID from UsbTransferQueuePeriodic.
 * @return OS_EOK when the controller driver took the request. After any error, also
 *         OS_ETIMEOUT, the controller may still use the transfer buffer, so it must
 *         not be freed.
 */
extern oserr_t
UsbTransferDequeuePeriodic(
        _In_ usb_device_context_t* deviceContext,
        _In_ uuid_t                transferId);

/**
 * @brief Reset a hub port and return its status after the reset. The hub
 * driver must answer within 10 seconds, otherwise the call returns OS_ETIMEOUT.
 *
 * @param hubDriverId
 * @param deviceId
 * @param portAddress
 * @param portDescriptor
 * @return
 */
extern oserr_t
UsbHubResetPort(
        _In_ uuid_t               hubDriverId,
        _In_ uuid_t               deviceId,
        _In_ uint8_t              portAddress,
        _In_ USBPortDescriptor_t* portDescriptor);

/**
 * @brief Query the status of a hub port. The hub driver must answer within
 * 10 seconds, otherwise the call returns OS_ETIMEOUT.
 *
 * @param hubDriverId
 * @param deviceId
 * @param portAddress
 * @param portDescriptor
 * @return
 */
extern oserr_t
UsbHubQueryPort(
        _In_ uuid_t               hubDriverId,
        _In_ uuid_t               deviceId,
        _In_ uint8_t              portAddress,
        _In_ USBPortDescriptor_t* portDescriptor);

/**
 * @brief Disable a hub port before allowing another device to use address zero.
 *
 * @param hubDriverId Driver serving the hub.
 * @param deviceId Hub device identifier.
 * @param portAddress Port index on the hub, using the same numbering as reset.
 * @return OS_EOK when the port is disabled, OS_ETIMEOUT when the hub driver did
 *         not answer within 10 seconds, otherwise a transport or device error.
 */
__EXTERN oserr_t
UsbHubDisablePort(
    _In_ uuid_t  hubDriverId,
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress);

/**
 * UsbSetAddress
 * * Changes the address of the usb-device. This permanently updates the address. 
 * * It is not possible to change the address once enumeration is done.
 */
extern enum USBTransferCode
UsbSetAddress(
	_In_ usb_device_context_t* deviceContext,
    _In_ int                   address);

/**
 * Pipes: bulk transfers on a pool of memory that the host controller driver
 * maps once (the pipe calls of the usbhost contract).
 *
 * A pipe binds one bulk endpoint to one pool. The pool is cut into slots of
 * one size, and a transfer is named by the index of its slot. Nothing is
 * mapped or allocated for a transfer, and one message carries up to
 * USB_PIPE_REQUESTS_MAX requests.
 *
 * The results do not come back through these calls. The host controller
 * driver sends them in pipe_results events, which the driver receives with
 * the pipe_results handler of the event table it registers
 * (ctt_usbhost_client_register). Each event carries the ID of its pipe and a
 * round number. The ID is unique in the controller driver, also across its
 * controllers. A new pipe starts in round 0, and a driver must drop an event
 * whose round is not the one its last UsbPipeFlush returned.
 */

// Most requests in one UsbPipeSubmit call.
#define USB_PIPE_REQUESTS_MAX 32

struct ctt_usb_pipe_request;

/**
 * @brief What UsbPipeOpen needs to know about the endpoint and the pool.
 */
typedef struct UsbPipeDescription {
    uint8_t  EndpointAddress; // bEndpointAddress of a bulk endpoint, with its direction bit.
    uint16_t MaxPacketSize;   // wMaxPacketSize of the endpoint.
    uint8_t  MaxBurst;        // bMaxBurst of the SuperSpeed companion descriptor, else 0.
    uuid_t   PoolHandle;      // Shared memory handle this program holds on the pool.
    size_t   PoolOffset;      // First byte of slot 0 in that memory.
    uint32_t SlotSize;        // Bytes per slot. Must divide the page size.
    uint32_t SlotCount;       // Number of slots, one after the other.
} UsbPipeDescription_t;

/**
 * @brief An open pipe. SlotLimit is the number of slots the controller can
 * hold in transfers at once. The driver keeps the rest waiting itself.
 */
typedef struct UsbPipe {
    uuid_t   ControllerDriverId;
    uuid_t   ControllerDeviceId;
    uint32_t ID;
    uint32_t SlotLimit;
} UsbPipe_t;

/**
 * @brief Opens a pipe on a bulk endpoint of the device. The host controller
 * driver attaches the pool and maps every slot for its controller.
 *
 * The first byte of slot 0 must lie on a multiple of the slot size within
 * its memory page, so that no slot crosses a page.
 *
 * @return OS_EOK, OS_ENOTSUPPORTED when the controller driver has no pipes,
 *         OS_EEXISTS when the endpoint has a pipe already, or another error.
 *         After OS_ETIMEOUT it is not known whether the pipe exists: the
 *         caller must treat the pool as still in use by the controller.
 */
extern oserr_t
UsbPipeOpen(
    _In_  usb_device_context_t*       deviceContext,
    _In_  const UsbPipeDescription_t* description,
    _Out_ UsbPipe_t*                  pipeOut);

/**
 * @brief Queues one transfer per request. A request names a slot and the
 * bytes inside it (offset and length). There is no answer to wait for.
 *
 * Every request ends in exactly one result in a pipe_results event, unless a
 * flush takes its slot back first. A slot must not be named again before its
 * result has arrived.
 *
 * @param count Number of requests, from 1 to USB_PIPE_REQUESTS_MAX.
 * @return OS_EOK when the message was sent.
 */
extern oserr_t
UsbPipeSubmit(
    _In_ const UsbPipe_t*                   pipe,
    _In_ const struct ctt_usb_pipe_request* requests,
    _In_ uint32_t                           count);

/**
 * @brief Takes every queued slot back from the controller and waits until
 * that is done, at most USB_CONTROL_TIMEOUT_MS.
 *
 * After OS_EOK no slot of the pipe is with the controller and the device
 * access of every slot has ended. The slots that were taken back get no
 * result, and results that were on their way must be dropped: they carry a
 * round number below roundOut.
 *
 * @param roundOut The round number of the pipe after the flush.
 * @return OS_EOK, OS_EBUSY when another flush of the pipe is not done yet,
 *         OS_ENOENT when the controller driver no longer has the pipe (it
 *         has then no mapping of the pool either), or OS_ETIMEOUT. After a
 *         timeout the slots may still be with the controller.
 */
extern oserr_t
UsbPipeFlush(
    _In_  const UsbPipe_t* pipe,
    _Out_ uint32_t*        roundOut);

/**
 * @brief Closes the pipe. The host controller driver unmaps every slot and
 * releases the pool.
 *
 * @return OS_EOK when the controller driver can no longer reach the pool,
 *         OS_ENOENT when it no longer had the pipe, which means the same,
 *         or OS_EBUSY while a slot is queued (flush first). After any other
 *         value the pool may still be mapped.
 */
extern oserr_t
UsbPipeClose(
    _In_ const UsbPipe_t* pipe);

/**
 * UsbGetDeviceDescriptor
 * * Queries the device descriptor of an usb device on a given port.
 */
extern enum USBTransferCode
UsbGetDeviceDescriptor(
	_In_ usb_device_context_t*    deviceContext,
    _In_ usb_device_descriptor_t* deviceDescriptor);

/**
 * @brief Reads one configuration descriptor together with everything that
 * follows it (interface, endpoint and class descriptors) as the bytes the
 * device sent.
 *
 * The bytes come from the device. A caller must check every length and index
 * in them, for example with UsbDescriptorWalkNext.
 *
 * @param configurationIndex Position of the configuration, counted from 0.
 *                           This is not bConfigurationValue.
 * @param bytesOut           The bytes, allocated with malloc. The caller
 *                           frees them. NULL on failure.
 * @param lengthOut          Number of bytes, the wTotalLength of the
 *                           configuration. A device may have sent fewer, in
 *                           which case the rest is zero.
 */
extern enum USBTransferCode
UsbGetConfigDescriptorBytes(
    _In_  usb_device_context_t* deviceContext,
    _In_  uint8_t               configurationIndex,
    _Out_ uint8_t**             bytesOut,
    _Out_ uint16_t*             lengthOut);

/**
 * @brief Starts a walk over the descriptors in the given bytes.
 */
extern void
UsbDescriptorWalkStart(
    _In_ usb_descriptor_walk_t* walk,
    _In_ const uint8_t*         bytes,
    _In_ size_t                 length);

/**
 * @brief Returns the next descriptor and moves the walk past it.
 *
 * Byte 0 of a descriptor is its length and byte 1 its type. The returned
 * descriptor lies within the bytes of the walk with its full length, so the
 * caller only has to compare that length with the size of the structure it
 * expects.
 *
 * @return The descriptor, or NULL at the end of the bytes. A descriptor
 *         whose length is below 2 or runs past the end also ends the walk.
 */
extern const uint8_t*
UsbDescriptorWalkNext(
    _In_ usb_descriptor_walk_t* walk);

/**
 * @brief Reads the configuration at the given position and parses its
 * interfaces, alternate settings and endpoints. Other descriptors are
 * skipped, use UsbGetConfigDescriptorBytes for those.
 *
 * Interfaces are indexed by bInterfaceNumber and every interface has at least
 * one setting, which is empty when the device did not describe it. On success
 * the caller frees the configuration with UsbFreeConfigDescriptor.
 *
 * @param configurationIndex Position of the configuration, counted from 0.
 */
extern enum USBTransferCode
UsbGetConfigDescriptor(
	_In_ usb_device_context_t*       deviceContext,
	_In_ int                         configurationIndex,
    _In_ usb_device_configuration_t* configuration);

/**
 * @brief Reads and parses the configuration that usbd selected for the
 * device (configuration_index of the device context).
 */
extern enum USBTransferCode
UsbGetActiveConfigDescriptor(
	_In_ usb_device_context_t*       deviceContext,
    _In_ usb_device_configuration_t* configuration);

extern void
UsbFreeConfigDescriptor(
    _In_ usb_device_configuration_t* configuration);

/**
 * @brief Selects a configuration of the device (SET_CONFIGURATION). This
 * changes which endpoints are active.
 *
 * @param configurationValue bConfigurationValue of the configuration
 *                           descriptor. This is not its position.
 */
extern enum USBTransferCode
UsbSetConfiguration(
	_In_ usb_device_context_t* deviceContext,
    _In_ int                   configurationValue);

/**
 * @brief Selects an alternate setting of an interface (SET_INTERFACE).
 *
 * @param interfaceNumber  bInterfaceNumber of the interface.
 * @param alternateSetting bAlternateSetting to select.
 */
extern enum USBTransferCode
UsbSetInterface(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               interfaceNumber,
    _In_ uint8_t               alternateSetting);
    
/* UsbGetStringLanguages
 * Gets the device string language descriptors (Index 0). The retrieved string descriptors are
 * stored in the given descriptor storage. */
extern enum USBTransferCode
UsbGetStringLanguages(
	_In_ usb_device_context_t*    deviceContext,
    _In_ usb_string_descriptor_t* descriptor);

/**
 * @brief Retrieves the string on the device with the given index. The string is
 * returned as an mstring. LanguageID 0 requests a list of languages.
 */
extern enum USBTransferCode
UsbGetStringDescriptor(
	_In_  usb_device_context_t* deviceContext,
    _In_  size_t                languageId,
    _In_  size_t                stringIndex,
    _Out_ mstring_t**           stringOut);

/* UsbClearFeature
 * Indicates to an usb-device that we want to request a feature/state disabled. */
extern enum USBTransferCode
UsbClearFeature(
	_In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               Target, 
    _In_ uint16_t              Index, 
    _In_ uint16_t              Feature);

/* UsbSetFeature
 * Indicates to an usb-device that we want to request a feature/state enabled. */
extern enum USBTransferCode
UsbSetFeature(
	_In_ usb_device_context_t* deviceContext,
	_In_ uint8_t               Target, 
	_In_ uint16_t              Index, 
    _In_ uint16_t              Feature);

/**
 * @brief Executes a control request with or without a data stage. Use this for
 * class and vendor-specific requests.
 *
 * The request has a time limit of USB_CONTROL_TIMEOUT_MS. When the controller
 * gives no answer in time, the transfer is cancelled through the controller's
 * dequeue call and the function returns USBTRANSFERCODE_TIMEOUT. If the
 * controller does not confirm the cancel either, the transfer buffer is kept
 * out of the pool, because the controller may still write into it.
 *
 * A failed request is not logged here. The caller logs it with the request it
 * was making, so one failure gives one log line.
 *
 * @return USBTRANSFERCODE_SUCCESS, the controller's transfer code, or
 *         USBTRANSFERCODE_TIMEOUT when there was no answer in time.
 */
extern enum USBTransferCode
UsbExecutePacket(
        _In_ usb_device_context_t* deviceContext,
        _In_ uint8_t               direction,
        _In_ uint8_t               type,
        _In_ uint8_t               valueLow,
        _In_ uint8_t               valueHigh,
        _In_ uint16_t              index,
        _In_ uint16_t              length,
        _In_ void*                 buffer);

/* UsbEndpointReset
 * Resets the data for the given endpoint. This includes the data-toggles.
 * This function is unavailable for control-endpoints. The address may keep
 * its direction bit (USB_ENDPOINT_ADDRESS_IN), so an xHCI controller can tell
 * bulk IN 0x81 from bulk OUT 0x01. Without it an xHCI controller resets the
 * halted endpoint of that number, or the first one it finds. The controller driver
 * must answer within USB_CONTROL_TIMEOUT_MS, otherwise the call returns
 * OS_ETIMEOUT.
 * An xHCI controller answers OS_EINPROGRESS when the endpoint is not halted and
 * has transfers queued. Nothing was reset, and there is nothing to recover. It
 * answers OS_EBUSY when it cannot do the reset right now, for example while
 * another command of the device is running. The caller can try again later. */
extern oserr_t
UsbEndpointReset(
	_In_ usb_device_context_t* deviceContext, 
    _In_ uint8_t               endpointAddress);

/**
 * @brief Register a controller and its root hub with the USB stack.
 *
 * @param device
 * @param type
 * @param portCount
 * @return
 */
DDKDECL(oserr_t,
UsbControllerRegister(
    _In_ Device_t*              device,
    _In_ enum USBControllerKind kind,
    _In_ int                    portCount));

/**
 * @brief Remove a controller and its devices from the USB stack.
 *
 * @param DeviceID the device ID of the controller to unregister
 */
DDKDECL(void,
UsbControllerUnregister(
        _In_ uuid_t deviceID));

/**
 * @brief Register a hub and wait until its controller-side configuration completes.
 *
 * The wait ends after 30 seconds. The caller must not call UsbHubUnregister when
 * this function fails. If the USB service got the request and no answer could be
 * read, the service may still register the hub, so this function has already sent
 * the unregister request itself. In every other failure there is no hub to
 * unregister.
 *
 * @param usbDevice Enumerated USB hub device.
 * @param portCount Number of downstream ports.
 * @param characteristics Hub descriptor characteristics.
 * @return OS_EOK when port operations may begin. OS_ETIMEOUT when the USB service
 *         did not answer in time, OS_EUNKNOWN when the request could not be sent
 *         or its answer could not be read, otherwise the error of the USB service.
 */
DDKDECL(oserr_t,
UsbHubRegister(
    _In_ UsbDevice_t* usbDevice,
    _In_ int          portCount,
    _In_ uint16_t     characteristics));

/**
 *
 * @param deviceId
 * @return
 */
DDKDECL(oserr_t,
UsbHubUnregister(
        _In_ uuid_t deviceId));

/**
 * @brief Notify the USB stack when a port status change needs to be handled.
 *
 * @param DeviceId
 * @param PortAddress
 * @return
 */
DDKDECL(oserr_t,
UsbEventPort(
    _In_ uuid_t  DeviceId,
    _In_ uint8_t PortAddress));

/**
 *
 * @param deviceId
 * @param portAddress
 * @return
 */
DDKDECL(oserr_t,
UsbPortError(
        _In_ uuid_t  deviceId,
        _In_ uint8_t portAddress));

/* UsbQueryControllerCount
 * Queries the available number of usb controllers. */
DDKDECL(oserr_t,
UsbQueryControllerCount(
    _Out_ int* ControllerCount));

/* UsbQueryController
 * Queries the controller with the given index. Index-max is
 * the controller count - 1. */
DDKDECL(oserr_t,
UsbQueryController(
    _In_ int                    Index,
    _In_ USBControllerDevice_t* Controller));

/* UsbQueryPipes 
 * Queries the available interfaces and endpoints on a given
 * port and controller. Querying with NULL pointers returns the count
 * otherwise fills the array given with information */

 /* UsbQueryDescriptor
  * Queries a common usb-descriptor from the given usb port and 
  * usb controller. The given array is filled with the descriptor information */


/**
 * @brief Detach a USB device from the given controller. This is also sent for
 * a device that never got an address, so the controller can free what it set
 * up for the device's first request. The controller driver answers when the
 * detach is complete. This waits up to 20 seconds for it.
 *
 * @param controllerId Controller device ID to send in the detach request.
 * @param device USB device context containing the controller driver ID.
 * @return OS_EOK when the controller can no longer reach any memory that a
 *         driver shared for the device. Every other value proves nothing:
 *         OS_ENOENT when the controller did not know the device,
 *         OS_ENOTSUPPORTED from a controller driver that cannot tell,
 *         OS_ETIMEOUT when no answer came in time, or the error of a detach
 *         that was given up.
 */
DDKDECL(oserr_t,
UsbDetachDevice(
    _In_ uuid_t                controllerId,
    _In_ usb_device_context_t* device));

#endif //!_USB_INTERFACE_H_
