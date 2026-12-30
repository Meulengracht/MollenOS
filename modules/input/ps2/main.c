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
 * X86 PS2 Controller (Controller) Driver
 * http://wiki.osdev.org/PS2
 *
 * The controller is found in one of two ways:
 *   Legacy  deviced registers a fixed BusDevice_t with the two ports
 *           (bus/legacy/fixed.c) on a machine without the ACPI device bus.
 *           The ports use ISA IRQ 1 and 12.
 *   ACPI    the ACPI device bus binds the keyboard device (PNP0303) and the
 *           mouse device (PNP0F13) of the namespace to this driver. The
 *           keyboard device gives the two ports and the interrupt of the
 *           first port, the mouse device the interrupt of the second. They
 *           may arrive in either order.
 * Each device found on a port is registered as a child device once the line
 * of its port's interrupt is known, and comes back here as a port device.
 */

#include <ddk/devices/resources.h>
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <ddk/convert/device.h>
#include <errno.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/usched/mutex.h>
#include <string.h>
#include <stdlib.h>
#include <threads.h>

#include "ps2.h"

#include <ctt_driver_service_server.h>
#include <ctt_input_service_server.h>

extern gracht_server_t* __crt_get_module_server(void);

static PS2Controller_t* Ps2Controller = NULL;

// Held for the whole of each device registration call. See
// ctt_driver_register_device_invocation for why.
static struct usched_mtx g_registrationLock;

uint8_t
PS2ReadStatus(void)
{
    return (uint8_t)DeviceIoRead(Ps2Controller->Command, PS2_REGISTER_STATUS, 1);
}

oserr_t
WaitForPs2StatusFlagsSet(
    _In_ uint8_t Flags)
{
    int Timeout = 100; // 100 ms
    while (Timeout > 0) {
        if (PS2ReadStatus() & Flags) {
            return OS_EOK;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 5 * NSEC_PER_MSEC }, NULL);;
        Timeout -= 5;
    }
    return OS_EUNKNOWN; // If we reach here - it never set
}

oserr_t
WaitForPs2StatusFlagsClear(
    _In_ uint8_t Flags)
{
    int Timeout = 100; // 100 ms
    while (Timeout > 0) {
        if (!(PS2ReadStatus() & Flags)) {
            return OS_EOK;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = 5 * NSEC_PER_MSEC }, NULL);
        Timeout -= 5;
    }
    return OS_EUNKNOWN; // If we reach here - it never set
}

uint8_t
PS2ReadData(
    _In_ int Dummy)
{
    // Only wait for input to be full in case we don't do dummy reads
    if (Dummy == 0) {
        if (WaitForPs2StatusFlagsSet(PS2_STATUS_OUTPUT_FULL) == OS_EUNKNOWN) {
            return 0xFF;
        }
    }
    return (uint8_t)DeviceIoRead(Ps2Controller->Data, PS2_REGISTER_DATA, 1);
}

oserr_t
PS2WriteData(
    _In_ uint8_t Value)
{
    if (WaitForPs2StatusFlagsClear(PS2_STATUS_INPUT_FULL) != OS_EOK) {
        return OS_EUNKNOWN;
    }
    DeviceIoWrite(Ps2Controller->Data, PS2_REGISTER_DATA, Value, 1);
    return OS_EOK;
}

void
PS2SendCommand(
    _In_ uint8_t Command)
{
    // Wait for flag to clear, then write data
    if (WaitForPs2StatusFlagsClear(PS2_STATUS_INPUT_FULL) != OS_EOK) {
        ERROR("PS2: controller command 0x%x is sent although the last byte was not taken", Command);
    }
    DeviceIoWrite(Ps2Controller->Command, PS2_REGISTER_COMMAND, Command, 1);
}

oserr_t
PS2WriteConfiguration(
    _In_ uint8_t configuration)
{
    PS2SendCommand(PS2_SET_CONFIGURATION);
    if (PS2WriteData(configuration) != OS_EOK) {
        return OS_EUNKNOWN;
    }
    Ps2Controller->Configuration = configuration;
    return OS_EOK;
}

oserr_t
PS2EnablePortInterrupt(
    _In_ int portIndex)
{
    uint8_t interrupt = portIndex == 0 ? PS2_CONFIG_PORT1_IRQ : PS2_CONFIG_PORT2_IRQ;

    // The configuration is not read here. Its answer would come through the same
    // buffer as the keys, and the handler of the other port could take it.
    return PS2WriteConfiguration(Ps2Controller->Configuration | interrupt);
}

oserr_t
PS2SetScanning(
    _In_ int     Index,
    _In_ uint8_t Status)
{
    // Always select port if neccessary
    if (Index != 0) {
        PS2SendCommand(PS2_SELECT_PORT2);
    }

    if (PS2WriteData(Status) != OS_EOK ||
        PS2ReadData(0)   != PS2_ACK) {
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Runs the self test of the controller. Only a controller that does not answer
// is given up. A wrong answer is logged and the setup goes on, as the keyboard may
// work anyway. Linux does the same on x86 (i8042_controller_selftest).
static oserr_t
__RunSelfTest(void)
{
    uint8_t response = 0;
    int     i;

    // Iterate through 5 tries
    for (i = 0; i < 5; i++) {
        PS2SendCommand(PS2_SELFTEST);
        response = PS2ReadData(0);
        if (response == PS2_SELFTEST_OK) {
            return OS_EOK;
        }
    }

    if (response == PS2_FAILED_COMMAND) {
        ERROR("PS2: the controller does not answer its self test (0x%x)", PS2_SELFTEST);
        return OS_ETIMEOUT;
    }
    WARNING("PS2: the controller self test (0x%x) got 0x%x instead of 0x%x, going on",
        PS2_SELFTEST, response, PS2_SELFTEST_OK);
    return OS_EOK;
}

// Sets up the interrupt of a port for the line of its ACPI device: source 0
// of that device, which the ACPI device bus answers with the GSIV of its
// _CRS. Legacy ports keep the ISA line that PS2PortInitialize set.
static oserr_t
__UseAcpiInterrupt(
    _InOut_ PS2Port_t* port,
    _In_    uuid_t     deviceId)
{
    Device_t source = { .Id = deviceId, .Kind = DeviceDescriptionBase, .Length = sizeof(Device_t) };
    oserr_t  status;

    DeviceInterruptInitialize(&port->Interrupt, &source);
    port->Interrupt.Flags = INTERRUPT_EXCLUSIVE;
    status = DeviceInterruptSelectSource(&port->Interrupt, 0);
    if (status != OS_EOK) {
        ERROR("PS2: port %i can't use the interrupt of ACPI device %u (%u)", port->Index, deviceId, status);
    }
    return status;
}

// Registers the device found on a port, once the line of its interrupt is
// known. A port of an ACPI controller whose ACPI device has not arrived yet
// waits for it (__RegisterAuxDevice).
static void
__StartPort(
    _InOut_ PS2Port_t* port)
{
    uuid_t  source = UUID_INVALID;
    oserr_t status;

    if (port->State != PortStateConnected || port->DeviceState == PS2PortDeviceRegistered) {
        return;
    }

    if (Ps2Controller->Source == PS2ControllerAcpi) {
        source = port->Index == 0 ? Ps2Controller->Device->Id : Ps2Controller->AuxDevice;
        if (source == UUID_INVALID) {
            TRACE("PS2: port %i waits for the ACPI device of its interrupt", port->Index);
            port->DeviceState = PS2PortDeviceWaiting;
            return;
        }

        status = __UseAcpiInterrupt(port, source);
        if (status != OS_EOK) {
            return;
        }
    }

    status = PS2RegisterDevice(port);
    if (status != OS_EOK) {
        ERROR("PS2: the device of port %i could not be registered (%u)", port->Index, status);
    }
}

// Brings up the controller once its two I/O spaces are in DataSpace and
// CommandSpace: acquire them, run the self test, initialize both ports and
// register the device found on each port whose line is known.
static oserr_t
__InitializeController(void)
{
    oserr_t oserr;
    uint8_t temp;
    int     i;

    if (DeviceIoAcquire(&Ps2Controller->DataSpace) != OS_EOK) {
        ERROR("PS2: failed to acquire the data port");
        return OS_EUNKNOWN;
    }
    Ps2Controller->Data = &Ps2Controller->DataSpace;

    if (DeviceIoAcquire(&Ps2Controller->CommandSpace) != OS_EOK) {
        ERROR("PS2: failed to acquire the command port");
        return OS_EUNKNOWN;
    }
    Ps2Controller->Command = &Ps2Controller->CommandSpace;

    // Disable Devices
    PS2SendCommand(PS2_DISABLE_PORT1);
    PS2SendCommand(PS2_DISABLE_PORT2);

    // Dummy reads, empty it's buffer
    PS2ReadData(1);
    PS2ReadData(1);

    // Get Controller Configuration
    PS2SendCommand(PS2_GET_CONFIGURATION);
    temp = PS2ReadData(0);
    if (temp == PS2_FAILED_COMMAND) {
        WARNING("PS2: reading the configuration (0x%x) got 0x%x", PS2_GET_CONFIGURATION, temp);
    }

    // Discover port status - initially both ports should be enabled
    // we will detect this later on
    Ps2Controller->Ports[0].State = PortStateEnabled;
    Ps2Controller->Ports[1].State = PortStateEnabled;

    // Clear all irqs and translations. The interrupt of a port is turned on once
    // its handler has the line (PS2PortRegisterInterrupt).
    temp &= ~(PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ | PS2_CONFIG_TRANSLATION);

    // Write back the configuration
    oserr = PS2WriteConfiguration(temp);
    if (oserr != OS_EOK) {
        ERROR("PS2: the controller does not take its configuration 0x%x, giving up", temp);
        return OS_EUNKNOWN;
    }

    // Perform Self Test
    oserr = __RunSelfTest();
    if (oserr != OS_EOK) {
        ERROR(" > failed to initialize ps2 controller, giving up");
        return OS_EUNKNOWN;
    }

    // Initialize the ports
    for (i = 0; i < PS2_MAXPORTS; i++) {
        Ps2Controller->Ports[i].Index   = i;
        oserr = PS2PortInitialize(&Ps2Controller->Ports[i]);
        if (oserr != OS_EOK) {
            // A port without a device has logged that already.
            if (oserr != OS_ENOENT) {
                WARNING(" > port %i is in disabled state", i);
            }
            Ps2Controller->Ports[i].State = PortStateDisabled;
        }
    }

    for (i = 0; i < PS2_MAXPORTS; i++) {
        __StartPort(&Ps2Controller->Ports[i]);
    }
    return OS_EOK;
}

oserr_t
PS2Initialize(
    _In_ Device_t* device)
{
    BusDevice_t* bus = (BusDevice_t*)device;

    // Data is at 0x60, the first space. Command is at 0x64, the second.
    Ps2Controller->Device = device;
    Ps2Controller->Source = PS2ControllerLegacy;
    Ps2Controller->DataSpace = bus->IoSpaces[0];
    Ps2Controller->CommandSpace = bus->IoSpaces[1];
    return __InitializeController();
}

// Finds the I/O space of one controller port among the resources of the
// ACPI keyboard device. Each port is matched by its address, in any order.
static oserr_t
__FindPortSpace(
    _In_  const struct DeviceResources* resources,
    _In_  uint16_t                      port,
    _Out_ DeviceIo_t*                   spaceOut)
{
    for (uint32_t i = 0; i < resources->Count && i < DEVICE_MAX_REGISTERS; i++) {
        const DeviceIo_t* space = &resources->Registers[i];

        if (space->Type == DeviceIoPortBased && space->Access.Port.Base == port && space->Access.Port.Length >= 1) {
            *spaceOut = *space;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

// Brings up the controller from the ACPI keyboard device: its I/O ports at
// 0x60 and 0x64 come from the device's _CRS through the ACPI device bus.
static oserr_t
__InitializeAcpiController(
    _In_ AcpiDevice_t* device)
{
    struct DeviceResources resources;
    oserr_t                status;

    Ps2Controller->Device = &device->Base;
    Ps2Controller->Source = PS2ControllerAcpi;

    status = DeviceGetResources(device->Base.Id, &resources);
    if (status != OS_EOK) {
        ERROR("PS2: the resources of %s could not be read (%u)", device->Path, status);
        return status;
    }

    status = __FindPortSpace(&resources, PS2_DATA_PORT, &Ps2Controller->DataSpace);
    if (status == OS_EOK) {
        status = __FindPortSpace(&resources, PS2_COMMAND_PORT, &Ps2Controller->CommandSpace);
    }
    if (status != OS_EOK) {
        ERROR("PS2: %s does not list the ports 0x%x and 0x%x (%u ranges)", device->Path, PS2_DATA_PORT,
              PS2_COMMAND_PORT, resources.Count);
        return status;
    }

    NOTICE("PS2: controller of %s at ports 0x%x and 0x%x", device->Path, PS2_DATA_PORT, PS2_COMMAND_PORT);
    return __InitializeController();
}

// The ACPI mouse device holds the interrupt of the second port. It may come
// before the keyboard device, so it is only noted then.
static void
__RegisterAuxDevice(
    _In_ AcpiDevice_t* device)
{
    if (Ps2Controller->AuxDevice != UUID_INVALID) {
        WARNING("PS2: a second ACPI mouse device %s is not used", device->Path);
        free(device);
        return;
    }

    Ps2Controller->AuxDevice = device->Base.Id;
    NOTICE("PS2: the second port uses the interrupt of %s", device->Path);
    free(device);
    if (Ps2Controller->Source == PS2ControllerAcpi) {
        __StartPort(&Ps2Controller->Ports[1]);
    }
}

// An ACPI device of ps2.yaml: the keyboard device (the controller) or the
// mouse device.
static void
__RegisterAcpiDevice(
    _In_ AcpiDevice_t* device)
{
    oserr_t status;

    if (AcpiDeviceHasId(device, PS2_ACPI_KEYBOARD_ID)) {
        if (Ps2Controller->Source != PS2ControllerNotFound) {
            WARNING("PS2: a second controller %s is not used", device->Path);
            free(device);
            return;
        }

        status = __InitializeAcpiController(device);
        if (status != OS_EOK) {
            ERROR("PS2: the controller of %s could not be started (%u)", device->Path, status);
        }
        return;
    }

    if (AcpiDeviceHasId(device, PS2_ACPI_AUX_ID)) {
        __RegisterAuxDevice(device);
        return;
    }

    WARNING("PS2: ACPI device %s is no PS/2 keyboard or mouse", device->Path);
    free(device);
}

oserr_t
OnLoad(void)
{
    usched_mtx_init(&g_registrationLock, USCHED_MUTEX_PLAIN);

    // Install supported protocols
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_input_server_protocol);

    // Allocate a new instance of the ps2-data
    Ps2Controller = (PS2Controller_t*)malloc(sizeof(PS2Controller_t));
    if (!Ps2Controller) {
        return OS_EOOM;
    }
    memset(Ps2Controller, 0, sizeof(PS2Controller_t));
    Ps2Controller->Source = PS2ControllerNotFound;
    Ps2Controller->AuxDevice = UUID_INVALID;

    if (OSServiceWaitForDevice(1000) != OS_EOK) {
        ERROR(" => Failed to start ps2 driver, as device service never became available.");
        return OS_ETIMEOUT;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    // Destroy the io-spaces we created
    if (Ps2Controller->Command != NULL) {
        DeviceIoRelease(Ps2Controller->Command);
    }

    if (Ps2Controller->Data != NULL) {
        DeviceIoRelease(Ps2Controller->Data);
    }
    free(Ps2Controller->Device);
    free(Ps2Controller);
}

oserr_t OnEvent(struct ioset_event* event)
{
    if (event->events & IOSETSYN) {
        PS2Port_t*   port = event->data.context;
        unsigned int value;
        int          raised = 0;

        // Take the event counter before reading the response buffer. The
        // counter is 0 or 1, and only a signal that raises it queues an I/O
        // set event. A handler on another core can raise the counter just
        // before we read it and queue its event just after. We then read its
        // bytes here, and its event finds the counter at 0, so an empty
        // counter is normal. Only the module loop reads the counter, and the
        // descriptor is non-blocking. A raised counter that cannot be read is
        // a fault. libc does not set errno when this read fails, so errno is
        // cleared first.
        if (ioctl(port->event_descriptor, FIONREAD, &raised)) {
            WARNING("PS2 port %i: querying the interrupt event failed: %i", port->Index, errno);
        } else if (raised > 0) {
            errno = 0;
            if (read(port->event_descriptor, &value, sizeof(unsigned int)) != sizeof(unsigned int)) {
                WARNING("PS2 port %i: taking the raised interrupt event failed: %i", port->Index, errno);
            }
        }

        // Always read the response buffer, also when the counter could not be
        // read. The fast handler stores its bytes before it signals.
        if (SIGNATURE_IS_KEYBOARD(port->Signature)) {
            PS2KeyboardInterrupt(port);
        }
        else if (SIGNATURE_IS_MOUSE(port->Signature)) {
            PS2MouseInterrupt(port);
        }
        return OS_EOK;
    }
    return OS_ENOENT;
}

static void
__RegisterDevice(
    _In_ Device_t* device)
{
    oserr_t    oserr;
    PS2Port_t* port;

    // An ACPI device is the controller or the device that holds the
    // interrupt of the second port.
    if (device->Length == sizeof(AcpiDevice_t)) {
        __RegisterAcpiDevice((AcpiDevice_t*)device);
        return;
    }

    // Without ACPI devices, the first register call is the controller of
    // fixed.c, and every later one a port device.
    if (Ps2Controller->Source == PS2ControllerNotFound) {
        oserr = PS2Initialize(device);
        if (oserr != OS_EOK) {
            ERROR(" > failed to initialize ps2 driver: %u", oserr);
        }
        return;
    }

    // Select port from device-id
    if (Ps2Controller->Ports[0].DeviceId == device->Id) {
        port = &Ps2Controller->Ports[0];
    } else if (Ps2Controller->Ports[1].DeviceId == device->Id) {
        port = &Ps2Controller->Ports[1];
    } else {
        WARNING("OnRegister unknown ps2 device");
        free(device);
        return;
    }

    // Ok .. It's a new device
    // - What kind of device?
    if (port->Signature == 0xAB41 || port->Signature == 0xABC1) { // MF2 Keyboard Translation
        oserr = PS2KeyboardInitialize(Ps2Controller, port->Index, 1);
        if (oserr != OS_EOK) {
            ERROR(" > failed to initialize ps2-keyboard on port %i: %u", port->Index, oserr);
        }
    } else if (port->Signature == 0xAB83) { // MF2 Keyboard
        oserr = PS2KeyboardInitialize(Ps2Controller, port->Index, 0);
        if (oserr != OS_EOK) {
            ERROR(" > failed to initialize ps2-keyboard on port %i: %u", port->Index, oserr);
        }
    } else if (port->Signature != 0xFFFFFFFF) {
        oserr = PS2MouseInitialize(Ps2Controller, port->Index);
        if (oserr != OS_EOK) {
            ERROR(" > failed to initialize ps2-mouse on port %i: %u", port->Index, oserr);
        }
    } else {
        WARNING("OnRegister unknown ps2 device");
    }
    free(device); // not used for ports atm
}

void ctt_driver_register_device_invocation(struct gracht_message* message, const struct sys_device* sysDevice)
{
    Device_t* device;

    device = from_sys_device(sysDevice);
    if (device == NULL) {
        ERROR("OnRegister failed to read the device description");
        return;
    }

    // The module server runs each message in its own job, and a job lets the
    // others run while it sleeps or waits for a reply. PS2Initialize registers
    // each port device with deviced, and deviced sends that device back to us
    // before DeviceRegister returns the device id. Without the lock, the port
    // registration would run while PS2Initialize still waits for that id, find
    // no port with a matching DeviceId and drop the device. The lock makes it
    // wait until PS2Initialize has stored the ids of both ports. It also keeps
    // two registrations from sending controller commands at the same time.
    usched_mtx_lock(&g_registrationLock);
    __RegisterDevice(device);
    usched_mtx_unlock(&g_registrationLock);
}

void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    // announce the protocols we support for the individual devices, which
    // are neither the controller nor the ACPI mouse device
    if (Ps2Controller->Device != NULL && deviceId != Ps2Controller->Device->Id &&
        deviceId != Ps2Controller->AuxDevice) {
        ctt_driver_event_device_protocol_single(__crt_get_module_server(), message->client, deviceId,
                "input", SERVICE_CTT_INPUT_ID);
    }
}

void ctt_input_stat_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    PS2Port_t* port = NULL;

    if (Ps2Controller->Ports[0].DeviceId == deviceId) {
        port = &Ps2Controller->Ports[0];
    }
    else if (Ps2Controller->Ports[1].DeviceId == deviceId) {
        port = &Ps2Controller->Ports[1];
    }

    if (port) {
        if (port->Signature == 0xAB41 || port->Signature == 0xABC1 || port->Signature == 0xAB83) {
            ctt_input_event_stats_single(__crt_get_module_server(), message->client,
                                         deviceId, CTT_INPUT_TYPE_KEYBOARD);
        }
        else {
            ctt_input_event_stats_single(__crt_get_module_server(), message->client,
                                         deviceId, CTT_INPUT_TYPE_MOUSE);
        }
    }
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The devices of this driver are not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

void ctt_driver_ioctl_invocation(
        _In_ struct gracht_message* message,
        _In_ const uuid_t           deviceId,
        _In_ const unsigned int     request,
        _In_ const uint8_t*         out,
        _In_ const uint32_t         out_count)
{
    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}
