/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 * Service - Usb Manager
 * - Contains the implementation of the usb-manager which keeps track
 *   of all usb-controllers and their devices
 */

#define __TRACE

#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ddk/devices/device.h>
#include <os/syslog.h>
#include "manager.h"
#include <stdlib.h>
#include <threads.h>

static const struct {
    uint8_t     Class;
    const char* IdentificationString;
} g_deviceIdentifications[22] = {
    { 0x00, "Generic (Usb)" },
    { 0x01, "Audio (Usb)" },
    { 0x02, "Communications and CDC Control Device" },
    { 0x03, "Human Input Device" },
    { 0x05, "Physical (Usb)" },
    { 0x06, "Imaging (Usb)" },
    { 0x07, "Printer (Usb)" },
    { 0x08, "Mass Storage (Usb)" },
    { 0x09, "Hub Controller (Usb)" },
    { 0x0A, "CDC Data Device" },
    { 0x0B, "Smart Card (Usb)" },
    { 0x0D, "Content Security (Usb)" },
    { 0x0E, "Video (Usb)" },
    { 0x0F, "Personal Healthcare (Usb)" },
    { 0x10, "Audio/Video (Usb)" },
    { 0x11, "Billboard (Usb)" },
    { 0x12, "Usb Type-C Bridge (Usb)" },
    { 0xDC, "Diagnostics (Usb)" },
    { 0xE0, "Wireless Controller (Usb)" },
    { 0xEF, "Miscellaneous (Usb)" },
    { 0xFE, "Application Specific (Usb)" },
    { 0xFF, "Vendor Specific (Usb)" }
};

static const char* g_vendorString = "Vendor-specific device (Usb)";
static bool        g_coreInitialized;

static uint16_t
GetMaxPacketSizeControl(
    _In_ enum USBSpeed speed)
{
    switch (speed) {
        case USBSPEED_FULL:
        case USBSPEED_HIGH:
            return 64;
        case USBSPEED_SUPER:
        case USBSPEED_SUPER_PLUS:
            return 512;
        default:
            return 8;
    }
}

/**
 * @brief Sets the packet size of the device's control endpoint from the
 * bMaxPacketSize0 field of its device descriptor.
 *
 * The field means different things at different speeds:
 * - SuperSpeed and SuperSpeedPlus: the size is 2^value bytes. The size must be
 *   512, so the only valid value is 9.
 * - Low, full and high speed: the value is the size in bytes. It must be 8, 16,
 *   32 or 64.
 *
 * The controller driver puts this size into the control endpoint's context,
 * and a real xHCI controller refuses the Address Device command when the size
 * does not fit the speed.
 *
 * @param device The device to update. device->Base.Speed must be set.
 * @param descriptorValue The bMaxPacketSize0 field of the device descriptor.
 * @return OS_EOK on success, or OS_EINVALPARAMS if the value is not valid for
 *         the speed. device->Base.DeviceMps is unchanged on failure. The
 *         caller logs the failure with the step that read the value.
 */
static oserr_t
__SetControlPacketSize(
    _In_ UsbPortDevice_t* device,
    _In_ uint8_t          descriptorValue)
{
    uint16_t packetSize;
    bool     valid;

    if (device->Base.Speed == USBSPEED_SUPER || device->Base.Speed == USBSPEED_SUPER_PLUS) {
        // 2^9 = 512 is the only size allowed at these speeds.
        valid      = descriptorValue == 9;
        packetSize = 512;
    } else {
        valid = descriptorValue == 8 || descriptorValue == 16 ||
                descriptorValue == 32 || descriptorValue == 64;
        packetSize = descriptorValue;
    }

    if (!valid) {
        return OS_EINVALPARAMS;
    }

    device->Base.DeviceMps = packetSize;
    return OS_EOK;
}

/**
 * @brief Gives a short name for a USB speed, for log lines.
 */
static const char*
__SpeedName(
    _In_ enum USBSpeed speed)
{
    switch (speed) {
        case USBSPEED_LOW:        return "low-speed";
        case USBSPEED_FULL:       return "full-speed";
        case USBSPEED_HIGH:       return "high-speed";
        case USBSPEED_SUPER:      return "super-speed";
        case USBSPEED_SUPER_PLUS: return "super-speed-plus";
        default:                  return "unknown-speed";
    }
}

/**
 * @brief Gives a short reason for a failed transfer, for the error line of the
 * enumeration step that made the request.
 */
static const char*
__TransferCodeName(
    _In_ enum USBTransferCode code)
{
    switch (code) {
        case USBTRANSFERCODE_SUCCESS:            return "success";
        case USBTRANSFERCODE_CANCELLED:          return "transfer cancelled";
        case USBTRANSFERCODE_NOBANDWIDTH:        return "no bandwidth";
        case USBTRANSFERCODE_STALL:              return "device stalled the request";
        case USBTRANSFERCODE_NORESPONSE:         return "no response from the device";
        case USBTRANSFERCODE_DATATOGGLEMISMATCH: return "data toggle mismatch";
        case USBTRANSFERCODE_BUFFERERROR:        return "buffer error";
        case USBTRANSFERCODE_NAK:                return "device answered NAK";
        case USBTRANSFERCODE_BABBLE:             return "babble";
        case USBTRANSFERCODE_TIMEOUT:            return "no answer from the controller within 5 seconds";
        default:                                 return "transfer failed in the controller";
    }
}

/**
 * @brief Tells if a failed request is worth one more try. A request that ran
 * out of time is not tried again: the controller did not answer within the
 * time limit, and a second try would only double the wait.
 */
static bool
__ShouldRetry(
    _In_ enum USBTransferCode code)
{
    return code != USBTRANSFERCODE_SUCCESS && code != USBTRANSFERCODE_TIMEOUT;
}

/**
 * @brief Get the description for a USB class, or the vendor-specific description
 * if the class is unknown.
 */
const char*
UsbGetIdentificationString(
    _In_ uint8_t ClassCode)
{
    for (int i = 0; i < 22; i++) {
        if (g_deviceIdentifications[i].Class == ClassCode) {
            return g_deviceIdentifications[i].IdentificationString;
        }
    }
    return g_vendorString;
}

oserr_t
UsbCoreInitialize(void)
{
    oserr_t status;

    if (g_coreInitialized) {
        return OS_EBUSY;
    }

    UsbCoreHubsInitialize();
    
    status = UsbInitialize();
    if (status != OS_EOK) {
        UsbCoreHubsCleanup();
        return status;
    }
    
    status = UsbTopologyStart();
    if (status != OS_EOK) {
        UsbCoreHubsCleanup();
        UsbCleanup();
    } else {
        g_coreInitialized = true;
    }
    return status;
}

oserr_t
UsbCoreDestroy(void)
{
    oserr_t status;

    if (!g_coreInitialized) {
        return OS_EOK;
    }

    status = UsbTopologyStop();
    if (status != OS_EOK) {
        return status;
    }
    
    UsbCoreControllersCleanup();
    UsbCoreHubsCleanup();
    UsbCleanup();

    g_coreInitialized = false;
    return OS_EOK;
}

oserr_t
__LoadDeviceDriver(
    _In_ UsbController_t* controller,
    _In_ UsbPortDevice_t* device)
{
    UsbDevice_t coreDevice;

    TRACE("[usb] [load_driver] %u:%u %u:%u",
        device->VendorId, device->ProductId, device->Class, device->Subclass);

    memset(&coreDevice, 0, sizeof(UsbDevice_t));
    memcpy(&coreDevice.DeviceContext, &device->Base, sizeof(UsbDeviceContext_t));

    coreDevice.Base.Id       = UUID_INVALID;
    coreDevice.Base.Kind     = DeviceDescriptionUsb;
    coreDevice.Base.Length   = sizeof(UsbDevice_t);
    coreDevice.Base.ParentId = controller->Device->Id;
    coreDevice.Base.VendorId = device->VendorId;
    coreDevice.Base.ProductId = device->ProductId;
    coreDevice.Base.Class    = USB_DEVICE_CLASS;
    coreDevice.Base.Subclass = (device->Class << 16) | 0; // Subclass

    coreDevice.Base.Identification.Description  = (char*)UsbGetIdentificationString(device->Class);
    coreDevice.Base.Identification.Manufacturer = device->Manufacturer == NULL ? NULL : mstr_u8(device->Manufacturer);
    coreDevice.Base.Identification.Product      = device->Product == NULL ? NULL : mstr_u8(device->Product);
    coreDevice.Base.Identification.Serial       = device->Serial == NULL ? NULL : mstr_u8(device->Serial);

    {
        oserr_t registerStatus = DeviceRegister(
            &coreDevice.Base,
            DEVICE_REGISTER_FLAG_LOADDRIVER,
            &device->DeviceId
        );

        // Free the UTF-8 strings created for device registration.
        free(coreDevice.Base.Identification.Manufacturer);
        free(coreDevice.Base.Identification.Product);
        free(coreDevice.Base.Identification.Serial);
        return registerStatus;
    }
}

/**
 * @brief Reads the full 18-byte device descriptor and takes the identity of
 * the device from it. Logs one error line on failure.
 */
static oserr_t
__GetDeviceDescriptor(
    _In_ UsbPortDevice_t* device)
{
    usb_device_descriptor_t deviceDescriptor;
    enum USBTransferCode    transferStatus;
    oserr_t                 oserr;

    transferStatus = UsbGetDeviceDescriptor(&device->Base, &deviceDescriptor);
    if (__ShouldRetry(transferStatus)) {
        transferStatus = UsbGetDeviceDescriptor(&device->Base, &deviceDescriptor);
    }
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        ERROR("[usb] [%u:%u] enumeration stopped at device descriptor: %s",
              device->Base.HubAddress, device->Base.PortAddress,
              __TransferCodeName(transferStatus));
        return OS_EUNKNOWN;
    }

    // Debug Information
    TRACE("__GetDeviceDescriptor descriptor length 0x%x, vendor id 0x%x, product id 0x%x",
          deviceDescriptor.Length, deviceDescriptor.VendorId, deviceDescriptor.ProductId);
    TRACE("__GetDeviceDescriptor configurations 0x%x, mps 0x%x",
          deviceDescriptor.ConfigurationCount, deviceDescriptor.MaxPacketSize);

    TRACE("USB string indexes: manufacturer=%u product=%u serial=%u",
        deviceDescriptor.StringIndexManufactor, deviceDescriptor.StringIndexProduct,
        deviceDescriptor.StringIndexSerialNumber);

    // Update information from the device descriptor
    device->Descriptor = deviceDescriptor;
    oserr = __SetControlPacketSize(device, deviceDescriptor.MaxPacketSize);
    if (oserr != OS_EOK) {
        ERROR("[usb] [%u:%u] enumeration stopped at device descriptor: bMaxPacketSize0 %u is not valid at %s",
              device->Base.HubAddress, device->Base.PortAddress,
              deviceDescriptor.MaxPacketSize, __SpeedName(device->Base.Speed));
        return oserr;
    }
    device->ManufactorerIndex  = deviceDescriptor.StringIndexManufactor;
    device->ProductIndex       = deviceDescriptor.StringIndexProduct;
    device->SerialIndex        = deviceDescriptor.StringIndexSerialNumber;
    device->VendorId           = deviceDescriptor.VendorId;
    device->ProductId          = deviceDescriptor.ProductId;
    device->Class              = deviceDescriptor.Class;
    device->Subclass           = deviceDescriptor.Subclass;
    device->ConfigurationCount = deviceDescriptor.ConfigurationCount;
    return OS_EOK;
}

// TODO: Read the supported language list before requesting strings.
static enum USBTransferCode
__GetDeviceString(
    _In_  UsbPortDevice_t* device,
    _In_  uint8_t          stringIndex,
    _Out_ mstring_t**      stringOut)
{
    enum USBTransferCode transferStatus;

    // A zero index means this device has no string for the field. Descriptor
    // zero is the language table and must not be requested as an identity string.
    *stringOut = NULL;
    if (stringIndex == 0) {
        return USBTRANSFERCODE_SUCCESS;
    }

    TRACE("USB string request: address=%u index=%u language=%04x attempt=1",
        device->Base.DeviceAddress, stringIndex, USB_LANGUAGE_ENGLISH);

    transferStatus = UsbGetStringDescriptor(&device->Base, USB_LANGUAGE_ENGLISH, stringIndex, stringOut);
    if (__ShouldRetry(transferStatus)) {
        TRACE("USB string request: address=%u index=%u language=%04x attempt=2 previous=%u",
            device->Base.DeviceAddress, stringIndex, USB_LANGUAGE_ENGLISH, transferStatus);
        transferStatus = UsbGetStringDescriptor(&device->Base, USB_LANGUAGE_ENGLISH, stringIndex, stringOut);
    }
    TRACE("USB string result: address=%u index=%u status=%u",
        device->Base.DeviceAddress, stringIndex, transferStatus);
    return transferStatus;
}

/**
 * @brief Reads the manufacturer, product and serial strings. Logs one error
 * line, naming the string index, on failure.
 */
static oserr_t
__GetDeviceIdentification(
    _In_ UsbPortDevice_t* device)
{
    struct {
        uint8_t     Index;
        mstring_t** String;
    } strings[3] = {
        { device->ManufactorerIndex, &device->Manufacturer },
        { device->ProductIndex,      &device->Product },
        { device->SerialIndex,       &device->Serial }
    };
    enum USBTransferCode transferStatus;

    for (int i = 0; i < 3; i++) {
        transferStatus = __GetDeviceString(device, strings[i].Index, strings[i].String);
        if (transferStatus != USBTRANSFERCODE_SUCCESS) {
            ERROR("[usb] [%u:%u] enumeration stopped at string descriptor %u: %s",
                  device->Base.HubAddress, device->Base.PortAddress,
                  strings[i].Index, __TransferCodeName(transferStatus));
            return OS_EUNKNOWN;
        }
    }
    return OS_EOK;
}

// Configurations a device may list before the choice stops reading. Devices
// with more than three are rare.
#define USB_CONFIGURATION_CHOICE_MAX 8

/**
 * @brief Reads the configurations of a device that has more than one and
 * returns the position of the one to select (UsbCoreChooseConfiguration).
 * A configuration that cannot be read is left out with one warning line. When
 * none can be read the answer is 0, and the read in __GetConfiguration
 * reports the error.
 */
static uint8_t
__ChooseConfiguration(
    _In_ UsbPortDevice_t* device)
{
    UsbConfigurationSummary_t  summaries[USB_CONFIGURATION_CHOICE_MAX];
    usb_device_configuration_t configuration;
    enum USBTransferCode       transferStatus;
    int                        summaryCount = 0;
    uint8_t                    chosen;
    uint8_t                    i;

    for (i = 0; i < device->ConfigurationCount && summaryCount < USB_CONFIGURATION_CHOICE_MAX; i++) {
        UsbConfigurationSummary_t* summary = &summaries[summaryCount];

        transferStatus = UsbGetConfigDescriptor(&device->Base, i, &configuration);
        if (transferStatus != USBTRANSFERCODE_SUCCESS) {
            WARNING("[usb] [%u:%u] configuration %u of %u could not be read and is left out: %s",
                    device->Base.HubAddress, device->Base.PortAddress,
                    i, device->ConfigurationCount, __TransferCodeName(transferStatus));
            continue;
        }

        *summary = (UsbConfigurationSummary_t) {
            .Index          = i,
            .InterfaceCount = configuration.base.NumInterfaces
        };
        if (configuration.base.NumInterfaces != 0) {
            summary->Class    = configuration.interfaces[0].settings[0].base.Class;
            summary->Subclass = configuration.interfaces[0].settings[0].base.Subclass;
            summary->Protocol = configuration.interfaces[0].settings[0].base.Protocol;
        }
        UsbFreeConfigDescriptor(&configuration);
        summaryCount++;
    }

    chosen = UsbCoreChooseConfiguration(device->Class, summaries, summaryCount);
    DEBUG("[usb] [%u:%u] device %04x:%04x has %u configurations, number %u is selected",
          device->Base.HubAddress, device->Base.PortAddress,
          device->VendorId, device->ProductId, device->ConfigurationCount, chosen);
    return chosen;
}

/**
 * @brief Chooses the configuration of the device and reads its descriptor.
 * When the device class is 0, the class and subclass of the first interface
 * are used instead. Logs one error line on failure.
 */
static oserr_t
__GetConfiguration(
    _In_ UsbPortDevice_t* device)
{
    usb_device_configuration_t configuration;
    enum USBTransferCode       transferStatus;

    // A device with one configuration needs no choice. The length is cleared
    // after the choice, because reading position 0 stored the length of that
    // configuration and another one may have been picked.
    device->Base.ConfigurationIndex = 0;
    if (device->ConfigurationCount > 1) {
        device->Base.ConfigurationIndex = __ChooseConfiguration(device);
    }
    device->Base.ConfigurationLength = 0;

    transferStatus = UsbGetActiveConfigDescriptor(&device->Base, &configuration);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        ERROR("[usb] [%u:%u] enumeration stopped at configuration descriptor: %s",
              device->Base.HubAddress, device->Base.PortAddress,
              __TransferCodeName(transferStatus));
        return OS_EUNKNOWN;
    }

    TRACE("__GetConfiguration current configuration=%u", configuration.base.ConfigurationValue);
    device->DefaultConfiguration = configuration.base.ConfigurationValue;

    // If the device class is 0, use the class and subclass of the first interface.
    if (device->Class == USB_CLASS_INTERFACE && configuration.base.NumInterfaces != 0) {
        device->Class    = configuration.interfaces[0].settings[0].base.Class;
        device->Subclass = configuration.interfaces[0].settings[0].base.Subclass;
    }
    UsbFreeConfigDescriptor(&configuration);
    return OS_EOK;
}

/**
 * @brief Selects the configuration read by __GetConfiguration with
 * SET_CONFIGURATION. Logs one error line on failure.
 */
static oserr_t
__SetDefaultConfiguration(
    _In_ UsbPortDevice_t* device)
{
    enum USBTransferCode transferStatus;

    transferStatus = UsbSetConfiguration(&device->Base, device->DefaultConfiguration);
    if (__ShouldRetry(transferStatus)) {
        transferStatus = UsbSetConfiguration(&device->Base, device->DefaultConfiguration);
    }
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        ERROR("[usb] [%u:%u] enumeration stopped at SET_CONFIGURATION %u: %s",
              device->Base.HubAddress, device->Base.PortAddress,
              device->DefaultConfiguration, __TransferCodeName(transferStatus));
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief Reads the first 8 bytes of the device descriptor at address zero, to
 * learn the control packet size before SET_ADDRESS. Only used below
 * SuperSpeed. Logs one error line on failure.
 */
static oserr_t
__QueryInitialDeviceDescriptor(
    _In_ UsbPortDevice_t* device)
{
    usb_device_descriptor_t deviceDescriptor = { 0 };
    enum USBTransferCode    status;
    oserr_t                 oserr;
    const uint8_t*          bytes = (const uint8_t*)&deviceDescriptor;

    // Read the first 8 bytes of the device descriptor to get the control endpoint's
    // maximum packet size. This keeps the initial request within one packet.
    status = UsbExecutePacket(
            &device->Base,
            USBPACKET_DIRECTION_IN,
            USBPACKET_TYPE_GET_DESC,
            0, USB_DESCRIPTOR_DEVICE,
            0,
            8,
            &deviceDescriptor
    );
    if (status != USBTRANSFERCODE_SUCCESS) {
        ERROR("[usb] [%u:%u] enumeration stopped at 8-byte device descriptor: %s",
              device->Base.HubAddress, device->Base.PortAddress,
              __TransferCodeName(status));
        return OS_EUNKNOWN;
    }

    TRACE("USB EP0 descriptor bytes: %02x %02x %02x %02x %02x %02x %02x %02x",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);

    // The address step gives this size to the controller, so it must be
    // valid for the speed before SET_ADDRESS is sent.
    oserr = __SetControlPacketSize(device, deviceDescriptor.MaxPacketSize);
    if (oserr != OS_EOK) {
        ERROR("[usb] [%u:%u] enumeration stopped at 8-byte device descriptor: bMaxPacketSize0 %u is not valid at %s",
              device->Base.HubAddress, device->Base.PortAddress,
              deviceDescriptor.MaxPacketSize, __SpeedName(device->Base.Speed));
        return oserr;
    }
    return OS_EOK;
}

/**
 * @brief Resets the port the device is on and checks that the device is still
 * connected and the port enabled afterwards. Logs one error line on failure.
 *
 * @param step Name of the reset for the error line, "first port reset" or
 *        "second port reset".
 * @param portDescriptorOut Receives the port status after the reset.
 */
static oserr_t
__ResetPort(
    _In_  UsbHub_t*            usbHub,
    _In_  UsbPortDevice_t*     device,
    _In_  const char*          step,
    _Out_ USBPortDescriptor_t* portDescriptorOut)
{
    oserr_t oserr;

    oserr = UsbHubResetPort(usbHub->DriverId, usbHub->DeviceId, device->Base.PortAddress, portDescriptorOut);
    if (oserr != OS_EOK) {
        ERROR("[usb] [%u:%u] enumeration stopped at %s: %s (error %u)",
              device->Base.HubAddress, device->Base.PortAddress, step,
              oserr == OS_ETIMEOUT ? "the reset did not finish in time" : "reset failed",
              oserr);
        return oserr;
    }

    // The device must still be connected and enabled after reset.
    if (portDescriptorOut->Connected != 1 || portDescriptorOut->Enabled != 1) {
        ERROR("[usb] [%u:%u] enumeration stopped at %s: port connected %u enabled %u after the reset",
              device->Base.HubAddress, device->Base.PortAddress, step,
              portDescriptorOut->Connected, portDescriptorOut->Enabled);
        return OS_ENOENT;
    }
    return OS_EOK;
}

static oserr_t
__ClearEnumerationRecovery(
    _In_ UsbController_t* controller)
{
    struct UsbEnumerationRecovery* pending = &controller->EnumerationRecovery;
    USBPortDescriptor_t            descriptor;
    oserr_t                        status;

    if (!pending->Pending) {
        return OS_EOK;
    }

    // If disabling the port failed, check its status before trying again.
    // A disconnected or disabled port allows address zero to be used again.
    status = UsbHubQueryPort(
        pending->HubDriverId,
        pending->HubDeviceId,
        pending->PortAddress,
        &descriptor
    );
    if (status == OS_EOK && (!descriptor.Connected || !descriptor.Enabled)) {
        pending->Pending = false;
        return OS_EOK;
    }

    status = UsbHubDisablePort(pending->HubDriverId, pending->HubDeviceId, pending->PortAddress);
    if (status == OS_EOK) {
        pending->Pending = false;
    } else {
        WARNING("USB: cannot disable hub %u port %u (%u); address-zero enumeration blocked",
            pending->HubDeviceId, pending->PortAddress, status);
    }
    return status;
}

void
UsbCoreDevicesDisablePort(
    _In_ UsbController_t* controller,
    _In_ UsbHub_t*        hub,
    _In_ UsbPort_t*       port)
{
    struct UsbEnumerationRecovery* pending = &controller->EnumerationRecovery;
    oserr_t                        oserr;

    oserr = UsbHubDisablePort(hub->DriverId, hub->DeviceId, port->Address);
    if (oserr == OS_EOK) {
        DEBUG("[usb] [%u:%u] the port is disabled until a device is plugged in again",
              hub->DeviceAddress, port->Address);
        return;
    }

    // There is one record per controller. It blocks every setup already, but only
    // the port it names is tried again.
    if (pending->Pending) {
        WARNING("[usb] [%u:%u] the port cannot be disabled (%u) and stays on, port %u of hub %u is waiting already",
                hub->DeviceAddress, port->Address, oserr, pending->PortAddress, pending->HubDeviceId);
        return;
    }

    WARNING("[usb] [%u:%u] the port cannot be disabled (%u), this is tried again before the next device is set up",
            hub->DeviceAddress, port->Address, oserr);
    *pending = (struct UsbEnumerationRecovery) {
        .HubDriverId = hub->DriverId,
        .HubDeviceId = hub->DeviceId,
        .PortAddress = port->Address,
        .Pending = true
    };
}

/**
 * @brief Enumerates the device on a port that has just been connected.
 *
 * The steps run in this order:
 *  1. Reset the port. The device answers at address zero afterwards.
 *  2. Below SuperSpeed only: read the first 8 bytes of the device descriptor
 *     to learn the control packet size, then reset the port again. This is the
 *     order older devices expect. SuperSpeed devices always use 512 bytes, so
 *     they skip both, like Linux does (its "old scheme" for SuperSpeed). A
 *     second reset of a USB 3 port is a hot reset, which is not needed there.
 *  3. Reserve an address and send SET_ADDRESS. An xHCI controller turns this
 *     into its Address Device command.
 *  4. Read the full device descriptor, the strings and the configuration
 *     descriptor, and select the configuration.
 *  5. Register the device with deviced, which loads the class driver.
 *
 * Every step either finishes or logs one error line that names the port
 * ([hub address:port]), the step and the reason. Every request has a time
 * limit (see UsbExecutePacket and UsbHubResetPort), so a step that gets no
 * answer ends in an error line instead of waiting forever. On success one
 * debug line describes the device.
 */
oserr_t
UsbCoreDevicesCreate(
    _In_ UsbController_t* usbController,
    _In_ UsbHub_t*        usbHub,
    _In_ UsbPort_t*       usbPort)
{
    USBPortDescriptor_t  portDescriptor;
    enum USBTransferCode usbStatus;
    oserr_t              oserr;
    UsbPortDevice_t*     device;
    int                  reservedAddress = 0;

    TRACE("[usb] [%u:%u] setting up", usbHub->DeviceAddress, usbPort->Address);

    // The port must not already have a connected device.
    if (usbPort->Connected && usbPort->Device != NULL) {
        ERROR("[usb] [%u:%u] enumeration stopped at setup: the port already has a device",
              usbHub->DeviceAddress, usbPort->Address);
        return OS_EUNKNOWN;
    }

    // Only the topology worker enumerates ports. If an earlier reset failed,
    // disable that port before another device can use address zero.
    oserr = __ClearEnumerationRecovery(usbController);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Allocate and clear the device state.
    device = (UsbPortDevice_t*)malloc(sizeof(UsbPortDevice_t));
    if (!device) {
        ERROR("[usb] [%u:%u] enumeration stopped at setup: out of memory",
              usbHub->DeviceAddress, usbPort->Address);
        return OS_EOOM;
    }
    memset(device, 0, sizeof(UsbPortDevice_t));

    usbPort->Device = device;

    // Use address zero until SET_ADDRESS succeeds.
    device->Base.ControllerDeviceId = usbController->Device->Id;
    device->Base.ControllerDriverId = usbController->DriverId;
    device->Base.HubDeviceId        = usbHub->DeviceId;
    device->Base.HubDriverId        = usbHub->DriverId;
    device->Base.HubAddress          = usbHub->DeviceAddress;
    device->Base.PortAddress         = usbPort->Address;
    device->Base.DeviceAddress       = 0;
    device->Base.Speed                = usbPort->Speed;
    device->Base.DeviceMps           = GetMaxPacketSizeControl(usbPort->Speed);
    device->Base.ConfigurationLength = 0;
    device->DeviceId                  = UUID_INVALID;

    // Record the port before reset can yield or fail. Clear Pending after the
    // SET_ADDRESS recovery delay. On failure, disable the port before the next
    // device is enumerated.
    usbController->EnumerationRecovery = (struct UsbEnumerationRecovery) {
        .HubDriverId = usbHub->DriverId,
        .HubDeviceId = usbHub->DeviceId,
        .PortAddress = usbPort->Address,
        .Pending = true
    };

    // Initialize the port by resetting it
    oserr = __ResetPort(usbHub, device, "first port reset", &portDescriptor);
    if (oserr != OS_EOK) {
        goto device_error;
    }
    TRACE("[usb] [%u:%u] first reset complete: connected=%u enabled=%u speed=%u",
        usbHub->DeviceAddress, usbPort->Address,
        portDescriptor.Connected, portDescriptor.Enabled, portDescriptor.Speed);

    // Update port
    usbPort->Connected = 1;
    usbPort->Enabled   = 1;
    usbPort->Speed     = portDescriptor.Speed;

    device->Base.Speed = usbPort->Speed;
    device->Base.DeviceMps = GetMaxPacketSizeControl(usbPort->Speed);

    // Wait 100 ms after reset. Devices have stalled when accessed sooner.
    thrd_sleep(&(struct timespec) { .tv_nsec = 100 * NSEC_PER_MSEC }, NULL);

    if (device->Base.Speed != USBSPEED_SUPER && device->Base.Speed != USBSPEED_SUPER_PLUS) {
        // The first request after an initial reset must be the Device Descriptor
        // request with a length less than or equal to max packet size.
        oserr = __QueryInitialDeviceDescriptor(device);
        if (oserr != OS_EOK) {
            goto device_error;
        }

        // Reset again after reading the initial descriptor bytes, then set the
        // address before requesting the full 18-byte descriptor.
        oserr = __ResetPort(usbHub, device, "second port reset", &portDescriptor);
        if (oserr != OS_EOK) {
            goto device_error;
        }

        // USB 2.0 gives a device 10 ms to recover from a reset before it must
        // answer SET_ADDRESS (TRSTRCY). Linux waits 50 ms, and so do we.
        thrd_sleep(&(struct timespec) { .tv_nsec = 50 * NSEC_PER_MSEC }, NULL);
    }

    // Allocate a device-address
    oserr = UsbCoreControllerReserveAddress(usbController, &reservedAddress);
    if (oserr != OS_EOK) {
        ERROR("[usb] [%u:%u] enumeration stopped at address reservation: no free address (error %u)",
              usbHub->DeviceAddress, usbPort->Address, oserr);
        goto device_error;
    }

    // Set device address for the new device
    TRACE("[usb] [%u:%u] new device address => %i",
          usbHub->DeviceAddress, usbPort->Address, reservedAddress);
    usbStatus = UsbSetAddress(&device->Base, reservedAddress);
    if (__ShouldRetry(usbStatus)) {
        usbStatus = UsbSetAddress(&device->Base, reservedAddress);
    }
    if (usbStatus != USBTRANSFERCODE_SUCCESS) {
        ERROR("[usb] [%u:%u] enumeration stopped at SET_ADDRESS %i: %s",
              usbHub->DeviceAddress, usbPort->Address, reservedAddress,
              __TransferCodeName(usbStatus));
        goto device_error;
    }

    // Allow 10 ms for the device to recover after SET_ADDRESS.
    device->Base.DeviceAddress = reservedAddress;
    thrd_sleep(&(struct timespec) { .tv_nsec = 10 * NSEC_PER_MSEC }, NULL);
    usbController->EnumerationRecovery.Pending = false;

    oserr = __GetDeviceDescriptor(device);
    if (oserr != OS_EOK) {
        goto device_error;
    }

    oserr = __GetDeviceIdentification(device);
    if (oserr != OS_EOK) {
        goto device_error;
    }

    oserr = __GetConfiguration(device);
    if (oserr != OS_EOK) {
        goto device_error;
    }

    oserr = __SetDefaultConfiguration(device);
    if (oserr != OS_EOK) {
        goto device_error;
    }

    TRACE("[usb] [%u:%u] setup success", usbHub->DeviceAddress, usbPort->Address);
    oserr = __LoadDeviceDriver(usbController, device);
    if (oserr != OS_EOK) {
        ERROR("[usb] [%u:%u] enumeration stopped at driver registration: deviced did not register the device",
              usbHub->DeviceAddress, usbPort->Address);
        goto device_error;
    }

    // The class driver is chosen by deviced, so usbd only knows the device id
    // it registered. The class is the interface class when the device class is 0.
    DEBUG("[usb] [%u:%u] %s device %04x:%04x class %02x at address %u, registered as device %u",
          usbHub->DeviceAddress, usbPort->Address, __SpeedName(device->Base.Speed),
          device->VendorId, device->ProductId, device->Class,
          device->Base.DeviceAddress, device->DeviceId);
    return OS_EOK;

    // All errors are handled here. The failed step has already logged its line.
device_error:
    TRACE("[usb] [%u:%u] setup failed", usbHub->DeviceAddress, usbPort->Address);

    // SET_ADDRESS may have reached the device even if the response failed.
    // Disable the port before its address is reused or another port is reset.
    // This is also required if descriptor reads, configuration, or driver
    // registration fail after the address was assigned.
    usbController->EnumerationRecovery.Pending = true;

    (void)__ClearEnumerationRecovery(usbController);

    // An address that SET_ADDRESS may have given to the device is freed after
    // the detach. UsbCoreDevicesDestroy frees the one the device has.
    if (device->Base.DeviceAddress != 0) {
        reservedAddress = 0;
    }
    UsbCoreDevicesDestroy(usbController, usbPort);
    if (reservedAddress != 0) {
        UsbCoreControllerReleaseAddress(usbController, reservedAddress);
    }
    usbPort->Connected = 0;
    usbPort->Enabled = 0;
    return OS_EUNKNOWN;
}

/**
 * @brief Removes a device from deviced after its detach, and frees its USB
 * address when nothing uses it any more.
 *
 * Two sides can still use the address of a pulled device:
 * - Its old driver. The controller driver finds a device by hub, port and USB
 *   address, so a late request could reach the next device on the port. deviced
 *   answers OS_EOK when the driver has let go.
 * - The controller. A detach without proof can leave a periodic transfer
 *   behind, which goes on polling the address (UHCI and OHCI). It would take the
 *   reports of the next device with this address.
 * So the address is freed only when both answered OS_EOK. Otherwise it stays
 * reserved until the controller is removed.
 *
 * @param detachStatus Result of the detach. Only OS_EOK proves that the
 *        controller has let go of the device and of the memory of the driver.
 */
static void
__UnregisterDevice(
    _In_ UsbController_t* controller,
    _In_ UsbPortDevice_t* device,
    _In_ oserr_t          detachStatus)
{
    unsigned int flags = 0;
    oserr_t      oserr;

    if (detachStatus == OS_EOK) {
        flags = DEVICE_UNREGISTER_FLAG_DMA_ENDED;
    }

    oserr = DeviceUnregister(device->DeviceId, flags);
    DEBUG("[usb] [%u:%u] device %u at address %u removed, detach status %u, deviced status %u",
          device->Base.HubAddress, device->Base.PortAddress, device->DeviceId,
          device->Base.DeviceAddress, detachStatus, oserr);
    if (oserr == OS_EOK && detachStatus == OS_EOK) {
        UsbCoreControllerReleaseAddress(controller, device->Base.DeviceAddress);
        return;
    }

    // The UHCI, OHCI and EHCI drivers prove nothing for every pull, and the
    // xHCI driver logs a detach that it gave up. So this is no warning.
    if (oserr == OS_EOK) {
        DEBUG("[usb] [%u:%u] the detach of device %u proved nothing, address %u stays reserved",
              device->Base.HubAddress, device->Base.PortAddress, device->DeviceId,
              device->Base.DeviceAddress);
        return;
    }

    // Some drivers cannot let go of a device yet and say so for every one.
    if (oserr != OS_ENOTSUPPORTED) {
        WARNING("[usb] [%u:%u] device %u was not let go by its driver (%u), address %u stays reserved",
                device->Base.HubAddress, device->Base.PortAddress, device->DeviceId, oserr,
                device->Base.DeviceAddress);
    }
}

oserr_t
UsbCoreDevicesDestroy(
    _In_ UsbController_t* controller,
    _In_ UsbPort_t*       port)
{
    UsbPortDevice_t* device;
    oserr_t          detachStatus;

    TRACE("UsbCoreDevicesDestroy()");

    if (port == NULL || port->Device == NULL) {
        return OS_EINVALPARAMS;
    }

    // Get the device attached to this port.
    device = port->Device;

    // The devices behind a hub go before the hub, the deepest first. The
    // controller needs the slot of a hub for the devices behind it, and nobody
    // else would remove them.
    if (device->DeviceId != UUID_INVALID && UsbCoreHubsGet(device->DeviceId) != NULL) {
        UsbCoreHubsUnregister(device->DeviceId);
    }

    // The detach comes first. It ends the transfers of the device, so the
    // class driver has nothing to wait for when deviced asks it to let go.
    detachStatus = UsbDetachDevice(controller->Device->Id, &device->Base);
    if (detachStatus != OS_EOK) {
        TRACE("UsbCoreDevicesDestroy: the detach of device %u proves nothing: %u",
              device->DeviceId, detachStatus);
    }

    if (device->DeviceId != UUID_INVALID) {
        __UnregisterDevice(controller, device, detachStatus);
    } else if (device->Base.DeviceAddress != 0) {
        // No driver ever knew this device, so nobody else uses its address.
        UsbCoreControllerReleaseAddress(controller, device->Base.DeviceAddress);
    }

    mstr_delete(device->Manufacturer);
    mstr_delete(device->Product);
    mstr_delete(device->Serial);
    free(device);
    port->Device = NULL;
    return OS_EOK;
}

bool
UsbCoreDevicesIsReplaced(
    _In_ UsbPort_t*                 port,
    _In_ const USBPortDescriptor_t* portDescriptor)
{
    usb_device_descriptor_t descriptor;
    enum USBTransferCode    transferStatus;

    // A USB 2 port is disabled when its device is pulled, and only a reset
    // enables it again. usbd did not reset it, so the device is another one.
    if (!portDescriptor->Enabled) {
        return true;
    }

    // A SuperSpeed port enables itself for a new device. That device has no
    // address yet and does not answer at the old one. Linux makes the same
    // check for every enabled port (hub_port_connect_change).
    transferStatus = UsbGetDeviceDescriptor(&port->Device->Base, &descriptor);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        TRACE("[usb] [%u:%u] the device does not answer any more: %s",
              port->Device->Base.HubAddress, port->Device->Base.PortAddress,
              __TransferCodeName(transferStatus));
        return true;
    }
    return memcmp(&descriptor, &port->Device->Descriptor, sizeof(descriptor)) != 0;
}
