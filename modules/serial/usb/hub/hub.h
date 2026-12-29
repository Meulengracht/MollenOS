/**
 * MollenOS
 *
 * Copyright 2021, Philip Meulengracht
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
 * Usb Hub Device Driver
 */

#ifndef __USB_HUB_H__
#define __USB_HUB_H__

#include <ddk/devices/device.h>
#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ds/list.h>
#include <os/osdefs.h>

/**
 * HUB Class Definitions
 * Contains generic magic constants and definitions
 */
#define HUB_CLASS                           0x9

/**
 * HUB Subclass Definitions
 * Contains generic magic constants and definitions
 */
#define HUB_SUBCLASS_NONE                   0x0

/**
 * HUB Protocol Definitions
 * Contains generic magic constants and definitions
 */
#define HUB_PROTOCOL_FULLSPEED              0x0
#define HUB_PROTOCOL_HISPEED_SINGLE_TT      0x1
#define HUB_PROTOCOL_HISPEED_MULTI_TT       0x2

/**
 * HUB bRequest Definitions
 * Contains generic magic constants and definitions
 */
#define HUB_REQUEST_CLEAR_TT_BUFFER 0x8
#define HUB_REQUEST_RESET_TT        0x9
#define HUB_REQUEST_GET_TT_STATE    0xA
#define HUB_REQUEST_STOP_TT         0xB
#define HUB_REQUEST_SET_DEPTH       0xC

/**
 * HUB Class Features Definitions
 * Contains generic magic constants and definitions
 */
#define HUB_FEATURE_C_HUB_LOCAL_POWER  0
#define HUB_FEATURE_C_HUB_OVER_CURRENT 1

#define HUB_FEATURE_PORT_CONNECTION     0
#define HUB_FEATURE_PORT_ENABLE         1
#define HUB_FEATURE_PORT_SUSPEND        2
#define HUB_FEATURE_PORT_OVER_CURRENT   3
#define HUB_FEATURE_PORT_RESET          4
#define HUB_FEATURE_PORT_POWER          8
#define HUB_FEATURE_PORT_LOW_SPEED      9
#define HUB_FEATURE_C_PORT_CONNECTION   16
#define HUB_FEATURE_C_PORT_ENABLE       17
#define HUB_FEATURE_C_PORT_SUSPEND      18
#define HUB_FEATURE_C_PORT_OVER_CURRENT 19
#define HUB_FEATURE_C_PORT_RESET        20
#define HUB_FEATURE_PORT_TEST           21
#define HUB_FEATURE_PORT_INDICATOR      22

/**
 * HUB Descriptor Definitions
 * Contains generic magic constants and definitions
 */
#define DESCRIPTOR_TYPE_HUB                 0x29
#define DESCRIPTOR_TYPE_HUB_SUPERSPEED      0x2A

/**
 * UsbHubDescriptor
 * A descriptor containing the setup of the HUB device
 */
PACKED_TYPESTRUCT(UsbHubDescriptor, {
    uint8_t                         Length;
    uint8_t                         Type;
    uint8_t                         NumberOfPorts;
    uint16_t                        HubCharacteristics;
    uint8_t                         PowerOnDelay;        // Time in 2ms units that are needed before power on is done
    uint8_t                         MaxMilliAmpsDraw;
    uint8_t                         BitmapRemovable[8];  // Bit 0 is reserved. Not zero indexing
});

#define HUB_CHARACTERISTICS_POWERMODE(value)     (value & 0x3)
#define HUB_CHARACTERISTICS_POWERMODE_GLOBAL      0 // All ports are powered at once
#define HUB_CHARACTERISTICS_POWERMODE_INDIVIDUAL  1 // Each port can be powered individually

#define HUB_CHARACTERISTICS_COMPOUND_DEVICE       0x4

#define HUB_CHARACTERISTICS_OCMODE(value)        ((value >> 3) & 0x3)
#define HUB_CHARACTERISTICS_OCMODE_GLOBAL        0 // Overcurrent is reported as a summation of all ports power draw
#define HUB_CHARACTERISTICS_OCMODE_INDIVIDUAL    1 // Overcurrent is reported on individual port basis

#define HUB_CHARACTERISTICS_TTMODE(value)        ((value >> 5) & 0x3)
#define HUB_CHARACTERISTICS_TTMODE_8FS           0 // TT requires at most 8 FS bit times of inter transaction gap on a full-/low-speed downstream bus.
#define HUB_CHARACTERISTICS_TTMODE_16FS          1
#define HUB_CHARACTERISTICS_TTMODE_24FS          2
#define HUB_CHARACTERISTICS_TTMODE_32FS          3

#define HUB_CHARACTERISTICS_PORT_INDICATORS      0x80

/**
 * UsbHubSuperDescriptor
 * A descriptor containing the setup of the super-speed HUB device
 */
PACKED_TYPESTRUCT(UsbHubSuperDescriptor, {
    uint8_t                         Length;
    uint8_t                         Type;
    uint8_t                         NumberOfPorts;
    uint16_t                        HubCharacteristics;
    uint8_t                         PowerOnDelay;        // Time in 2ms units that are needed before power on is done
    uint8_t                         MaxMilliAmpsDraw;
    uint8_t                         HeaderDecLat;        // Hub Packet Header Decode Latency
    uint16_t                        HubDelay;            // This field defines the maximum delay in nanoseconds a hub introduces while forwarding packets in either direction.
    uint8_t                         BitmapRemovable[8];  // Bit 0 is reserved. Not zero indexing
});

PACKED_TYPESTRUCT(HubStatus, {
    uint16_t Status;
    uint16_t Change;
});

#define HUB_STATUS_LOCAL_POWER_ACTIVE 0x1
#define HUB_STATUS_OVERCURRENT_ACTIVE 0x2

#define HUB_CHANGE_LOCAL_POWER        0x1  // Local Power Status has changed.
#define HUB_CHANGE_OVERCURRENT        0x2  // Over-Current Status has changed

PACKED_TYPESTRUCT(PortStatus, {
    uint16_t Status;
    uint16_t Change;
});

#define HUB_PORT_STATUS_CONNECTED   0x1
#define HUB_PORT_STATUS_ENABLED     0x2
#define HUB_PORT_STATUS_SUSPENDED   0x4 // Suspended or resuming
#define HUB_PORT_STATUS_OVERCURRENT 0x8
#define HUB_PORT_STATUS_RESET       0x10
#define HUB_PORT_STATUS_POWER       0x100
#define HUB_PORT_STATUS_LOWSPEED    0x200
#define HUB_PORT_STATUS_HIGHSPEED   0x400
#define HUB_PORT_STATUS_TESTMODE    0x800
#define HUB_PORT_STATUS_INDICATOR   0x1000 // 0 = Default Colors, 1 = Software controlled colors

#define HUB_PORT_CHANGE_CONNECTED   0x1
#define HUB_PORT_CHANGE_DISABLE     0x2 // This field is set to one when a port is disabled because of a Port_Error condition
#define HUB_PORT_CHANGE_SUSPEND     0x4 // If set, Resume complete.
#define HUB_PORT_CHANGE_OVERCURRENT 0x8 // Over-Current Indicator has changed.
#define HUB_PORT_CHANGE_RESET       0x10 // Reset complete.

/**
 * The port of a SuperSpeed hub has another status word. Connected, enabled,
 * over-current and reset are the bits above. Bits 5 to 8 hold the state of
 * the link, bit 9 says that the port has power (on a USB 2 hub bit 9 means
 * "low speed"), and bits 10 to 12 hold the speed, where 0 is 5 Gbit/s. The
 * values are the ones of Linux (include/uapi/linux/usb/ch11.h).
 */
#define HUB_SS_PORT_STATUS_LINK_STATE(status) (((status) >> 5) & 0xF)
#define HUB_SS_PORT_STATUS_POWER              0x200

// More change bits of a SuperSpeed port.
#define HUB_SS_PORT_CHANGE_BH_RESET     0x20 // A warm reset has finished.
#define HUB_SS_PORT_CHANGE_LINK_STATE   0x40 // The link changed its state.
#define HUB_SS_PORT_CHANGE_CONFIG_ERROR 0x80 // The link partners could not agree on a configuration.

// Features of a SuperSpeed port. PORT_LINK_STATE takes the new state in the
// high byte of wIndex, above the port number.
#define HUB_FEATURE_PORT_LINK_STATE     5
#define HUB_FEATURE_C_PORT_LINK_STATE   25
#define HUB_FEATURE_C_PORT_CONFIG_ERROR 26
#define HUB_FEATURE_BH_PORT_RESET       28
#define HUB_FEATURE_C_BH_PORT_RESET     29

// A route string names a port with four bits, so a SuperSpeed hub can have
// at most this many ports (Linux: USB_SS_MAXPORTS).
#define HUB_SS_PORTS_MAX 15

// Most features one set of port change bits can ask to be cleared.
#define HUB_PORT_CHANGE_FEATURES_MAX 8

/**
 * @brief The two kinds of hub. A hub that was enumerated at SuperSpeed or
 * above is a SuperSpeed hub. Its port status, its reset and the way a port
 * is disabled differ from a USB 2 hub.
 */
enum HubKind {
    // Low, full and high speed.
    HUB_KIND_USB2,
    // 5 Gbit/s and above.
    HUB_KIND_SUPERSPEED
};

/**
 * @brief State of the link of a SuperSpeed port, as bits 5 to 8 of its
 * status word hold it. A USB 2 port has no link state and reads as U0.
 */
enum HubLinkState {
    HUB_LINK_U0 = 0,
    HUB_LINK_U1 = 1,
    HUB_LINK_U2 = 2,
    // Suspended. Also the state a port is put in to disable it.
    HUB_LINK_U3 = 3,
    HUB_LINK_SS_DISABLED = 4,
    HUB_LINK_RX_DETECT = 5,
    // The link failed. Only a warm reset brings it back.
    HUB_LINK_SS_INACTIVE = 6,
    HUB_LINK_POLLING = 7,
    HUB_LINK_RECOVERY = 8,
    HUB_LINK_HOT_RESET = 9,
    // A test mode a link can fall into. Only a warm reset ends it.
    HUB_LINK_COMPLIANCE = 10,
    HUB_LINK_LOOPBACK = 11
};

/**
 * @brief What the status word of a port says, the same for both kinds of
 * hub. See HubPortStateDecode.
 */
struct HubPortState {
    bool              Connected;
    bool              Enabled;
    bool              Powered;
    bool              Resetting;
    bool              OverCurrent;
    // Speed of the device on the port. Only valid when one is connected.
    enum USBSpeed     Speed;
    enum HubLinkState Link;
};

enum HubEventsState {
    HUB_EVENTS_INITIAL_SCAN,
    HUB_EVENTS_RUNNING,
    HUB_EVENTS_STOPPING
};

typedef struct HubEvents {
    uuid_t              Job;
    uint8_t             Changes[32];
    enum HubEventsState State;
    bool                Pending;
    bool                Stalled;
} HubEvents_t;

/**
 * @brief Where a hub is in its life in this driver. main.c changes it.
 * HUB_DEVICE_STARTING:    the job that got the hub sets it up. Its status
 *     reports are not read yet.
 * HUB_DEVICE_REGISTERING: the setup waits until usbd has registered the hub.
 *     The hub holds nothing but memory of this driver then, so a removal does
 *     not wait for that answer.
 * HUB_DEVICE_READY:       the hub is set up. Its ports are served.
 * HUB_DEVICE_LEAVING:     the hub is torn down, or will be by the job that
 *     still sets it up. It gets no more requests.
 */
enum HubDeviceState {
    HUB_DEVICE_STARTING,
    HUB_DEVICE_REGISTERING,
    HUB_DEVICE_READY,
    HUB_DEVICE_LEAVING
};

/**
 * @brief Whether usbd has a record of the hub that this driver must take back.
 * HUB_NOT_REGISTERED: nothing was registered. After a failed UsbHubRegister there is
 *     nothing to take back either, as that call cleans up after itself.
 * HUB_REGISTERED:     UsbHubRegister has succeeded.
 */
enum HubRegistration {
    HUB_NOT_REGISTERED,
    HUB_REGISTERED
};

/**
 * @brief One USB hub that the driver serves.
 *
 * RunState, RemoveReason and PortCalls belong to main.c. RemoveReason is valid when
 * a removal has set HUB_DEVICE_LEAVING during the setup. PortCalls is the number of
 * port calls of usbd that run now. The hub is not freed before it is 0. Subscription is the
 * controller driver whose events the hub needs, or UUID_INVALID while the hub is
 * not counted as a user of them (HubSubscribe).
 */
typedef struct HubDevice {
    UsbDevice_t*            Base;
    element_t               Header;
    enum HubDeviceState     RunState;
    enum DeviceRemoveReason RemoveReason;
    unsigned int            PortCalls;
    enum HubRegistration    Registration;
    uuid_t                  Subscription;
    // Set when the hub is created and never changed.
    enum HubKind  Kind;
    // One bit per port: a failed link setup has been logged for it.
    uint16_t      ConfigErrorsLogged;
    USBTransfer_t Transfer;
    uuid_t        TransferId;
    HubEvents_t   Events;

    uint8_t       PortCount;
    uint8_t       DescriptorLength;
    uint16_t      HubCharacteristics;
    unsigned int  PowerOnDelay;

    uintptr_t*                 Buffer;
    uint8_t                    InterfaceId;
    usb_endpoint_descriptor_t* Interrupt;
} HubDevice_t;

/**
 * @brief Whether the hub is being removed. Every step that has waited looks here
 * before it goes on, as a hub that leaves gets no more requests and logs nothing.
 */
static inline bool
HubIsLeaving(
    _In_ const HubDevice_t* hubDevice)
{
    return hubDevice->RunState == HUB_DEVICE_LEAVING;
}

/**
 * @brief Creates the record of a hub in the state HUB_DEVICE_STARTING. Sends no
 * request.
 *
 * @param usbDevice Description of the device. The hub frees it, also when this
 *                  fails.
 * @return The hub, or NULL without memory.
 */
__EXTERN HubDevice_t*
HubDeviceCreate(
    _In_ UsbDevice_t* usbDevice);

/**
 * @brief Reads the descriptors of the hub and resets its status endpoint. Holds
 * nothing but memory of the driver afterwards.
 *
 * @return OS_EOK, OS_ECANCELLED when a removal came in meanwhile, or the error of
 *         the step that failed.
 */
__EXTERN oserr_t
HubDeviceSetup(
    _In_ HubDevice_t* hubDevice);

/**
 * @brief Allocates the status buffer and starts the status transfer. The hub must
 * be registered with usbd and subscribed to the controller driver.
 *
 * @return OS_EOK, OS_ECANCELLED when a removal came in meanwhile, or the error of
 *         the step that failed.
 */
__EXTERN oserr_t
HubDeviceStartTransfer(
    _In_ HubDevice_t* hubDevice);

/**
 * @brief Counts the hub as a user of the events of its controller driver, and
 * subscribes to them for the first one. The caller holds the lock of the hub list,
 * so that the requests of two hubs are sent in the order they are counted.
 *
 * @return OS_EOK, OS_EOOM when the driver serves too many controller drivers, or
 *         OS_EUNKNOWN when the request could not be sent.
 */
__EXTERN oserr_t
HubSubscribe(
    _In_ HubDevice_t* hubDevice);

/**
 * @brief Takes back the count of HubSubscribe, and ends the subscription with the
 * last hub. Does nothing for a hub that is not counted. The caller holds the lock
 * of the hub list.
 */
__EXTERN void
HubUnsubscribe(
    _In_ HubDevice_t* hubDevice);

/**
 * @brief Power and discover ports after publishing the hub's local lookup entry.
 * 
 * @param hubDevice Initialized hub that can answer incoming port queries.
 */
__EXTERN void
HubEnumeratePorts(
    _In_ HubDevice_t* hubDevice);

/**
 * @brief Waits for the event job of a hub and ends its status transfer.
 *
 * The reason says what may still be done:
 * - DeviceRemoveGone: the controller has ended the transfer. No request is sent,
 *   and the buffer is freed.
 * - DeviceRemoveGoneBusNotStopped: no request is sent. The buffer is kept in the
 *   pool, as the controller may still write into it.
 * - DeviceRemoveLeaving: the transfer is ended, and usbd is told if it has
 *   registered the hub. If the controller does not confirm the end, the buffer is
 *   kept.
 *
 * @param hubDevice Hub to stop, also one whose setup failed.
 * @param reason Why the hub goes.
 */
__EXTERN void
HubDeviceStop(
    _In_ HubDevice_t*            hubDevice,
    _In_ enum DeviceRemoveReason reason);

/**
 * @brief Frees the memory of a hub that is stopped, or that was never started.
 */
__EXTERN void
HubDeviceDestroy(
    _In_ HubDevice_t* hubDevice);

/**
 *
 * @param hubDevice
 * @param portIndex
 * @return
 */
__EXTERN oserr_t
HubPowerOnPort(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex);

/**
 *
 * @param hubDevice
 * @param status
 * @return
 */
__EXTERN oserr_t
HubGetStatus(
        _In_ HubDevice_t* hubDevice,
        _In_ HubStatus_t* status);

/**
 *
 * @param hubDevice
 * @param change
 * @return
 */
__EXTERN oserr_t
HubClearChange(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       change);

/**
 *
 * @param hubDevice
 * @param portIndex
 * @param status
 * @return
 */
__EXTERN oserr_t
HubGetPortStatus(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex,
        _In_ PortStatus_t* status);

/**
 *
 * @param hubDevice
 * @param portIndex
 * @param change
 * @return
 */
__EXTERN oserr_t
HubPortClearChange(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex,
        _In_ uint8_t       change);

/**
 *
 * @param hubDevice
 * @param portIndex
 * @return
 */
__EXTERN oserr_t
HubResetPort(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex);

/**
 * @brief Disables a port, so the device on it no longer answers.
 *
 * A USB 2 hub clears the enable of the port. A SuperSpeed hub has no such
 * request. Its port is suspended (link state U3), which keeps the device
 * quiet and still shows when the cable is pulled. Linux does the same
 * (hub_port_disable).
 *
 * @return OS_EOK when the hub took the request, otherwise OS_EDEVFAULT.
 */
__EXTERN oserr_t
HubDisablePort(
        _In_ HubDevice_t*  hubDevice,
        _In_ uint8_t       portIndex);

/**
 * @brief Reads the status word of a port. Makes no request.
 * @param kind The kind of hub the status comes from.
 * @param status The status word of the port.
 * @param state Receives what the word says. A port of a SuperSpeed hub
 *              reports USBSPEED_SUPER for its device. Higher speeds are not
 *              told apart.
 */
__EXTERN void
HubPortStateDecode(
        _In_  enum HubKind         kind,
        _In_  uint16_t             status,
        _Out_ struct HubPortState* state);

/**
 * @brief Whether only a warm reset can bring the port back: a SuperSpeed
 * port whose link is in SS.Inactive or in Compliance Mode. This is the rule
 * of Linux (hub_port_warm_reset_required). Never true for a USB 2 hub.
 */
__EXTERN bool
HubPortNeedsWarmReset(
        _In_ enum HubKind               kind,
        _In_ const struct HubPortState* state);

/**
 * @brief Lists the features to clear for the change bits of a port that need
 * no handling of their own. A hub reports a change until it is cleared, so
 * each of them must be cleared once.
 *
 * The connection change and the over-current change are left out. HubInterrupt
 * handles them itself.
 *
 * @param kind The kind of hub the change word comes from.
 * @param change The change word of the port.
 * @param features Receives the feature selectors, HUB_PORT_CHANGE_FEATURES_MAX
 *                 entries at least.
 * @return Number of features written.
 */
__EXTERN unsigned int
HubPortChangesToClear(
        _In_  enum HubKind kind,
        _In_  uint16_t     change,
        _Out_ uint8_t*     features);

__EXTERN void
HubInterrupt(
    _In_ HubDevice_t* hubDevice,
    _In_ const uint8_t* changeMap);

/**
 * @brief Copy a periodic status report and schedule its blocking port work.
 *
 * Only a transfer that succeeded has written a report. A stall is recovered. Any
 * other result is ignored, for example the cancel that a pulled hub gets.
 * 
 * @param hubDevice Published hub owning the periodic buffer.
 * @param transferStatus Result of the transfer.
 * @param dataIndex Completed packet's offset in the periodic buffer.
 */
__EXTERN void
HubEventsQueue(
    _In_ HubDevice_t*         hubDevice,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t               dataIndex);

/**
 * @brief Schedule initial enumeration after publishing the hub locally.
 * 
 * @param hubDevice Initialized hub that can answer incoming port queries.
 */
__EXTERN void
HubEventsStart(
    _In_ HubDevice_t* hubDevice);

/**
 * @brief Stop accepting status events and join port work before freeing the hub.
 *
 * The job ends after the request or the sleep it is in, when the hub leaves.
 * 
 * @param hubDevice Hub being removed from the local device lookup.
 */
__EXTERN void
HubEventsStop(
    _In_ HubDevice_t* hubDevice);


static inline int __IsHubPortsPoweredGlobal(
        _In_ HubDevice_t* hubDevice)
{
    if (HUB_CHARACTERISTICS_POWERMODE(hubDevice->HubCharacteristics) == HUB_CHARACTERISTICS_POWERMODE_GLOBAL) {
        return 1;
    }
    return 0;
}

static inline int __IsHubOverCurrentGlobal(
        _In_ HubDevice_t* hubDevice)
{
    if (HUB_CHARACTERISTICS_OCMODE(hubDevice->HubCharacteristics) == HUB_CHARACTERISTICS_OCMODE_GLOBAL) {
        return 1;
    }
    return 0;
}

#endif //!__USB_HUB_H__
