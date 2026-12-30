/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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
 * The fixed devices of a PC. No bus reports them, so the device manager
 * registers them itself, as a step of device startup (LegacyEnumerate). The
 * PS/2 keyboard and mouse controller is the only one registered today.
 *
 * The ACPI device bus binds the PS/2 driver to the keyboard and mouse
 * devices of the namespace. This file registers the controller only when the
 * namespace lists neither (D27 of docs/acpi-device-bus-design.md), so the
 * driver never gets it twice. Only builds with legacy PCI run this step
 * (main.c), and all of them have ACPI.
 */

//#define __TRACE

#include <ddk/firmware/acpi.h>
#include <ddk/devices/bus.h>
#include <ddk/interrupts/interrupt.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

#include <bus/legacy/fixed.h>
#include <devices.h>
#include <bus/acpi/bus.h>

// Class and subclass of a fixed device. Drivers match a fixed device by its
// vendor and product ID, so both hold a value no PCI class uses.
#define __FIXED_DEVICE_CLASS 0xFF0F

// The PS/2 controller uses two one-byte I/O ports: data at 0x60 and
// status/command at 0x64.
#define __PS2_DATA_PORT    0x60
#define __PS2_COMMAND_PORT 0x64

enum __LegacyStartup {
    // ACPI has not said yet which fixed devices the machine has.
    __LegacyStartupPending,
    // The devices were registered, or the machine has none. Nothing is left.
    __LegacyStartupDone
};

static enum __LegacyStartup g_legacyStartup = __LegacyStartupPending;

// The ACPI IDs of the PS/2 driver (modules/input/ps2/ps2.yaml). A namespace
// device with one of them is bound to the driver through the ACPI device
// bus. Keep both lists the same.
static const char* const g_ps2AcpiIds[] = { "PNP0303", "PNP0F13" };

// Registers a fixed device. On success the registry owns the description and
// its strings. On failure they still belong to the caller.
static oserr_t
__InstallFixedBusDevice(
    _InOut_ BusDevice_t* device,
    _In_    const char*  description)
{
    uuid_t  id;
    oserr_t oserr;

    TRACE("__InstallFixedBusDevice(description=%s)", description);

    device->Base.ParentId = UUID_INVALID;
    device->Base.Kind     = DeviceDescriptionBus;
    device->Base.Length   = sizeof(BusDevice_t);
    device->Base.VendorId = PCI_FIXED_VENDORID;
    device->Base.Class    = __FIXED_DEVICE_CLASS;
    device->Base.Subclass = __FIXED_DEVICE_CLASS;
    device->Base.Identification.Description = strdup(description);
    if (device->Base.Identification.Description == NULL) {
        // A missing description does not prevent registration.
        WARNING("__InstallFixedBusDevice: failed to copy description for %s", description);
    }

    // The fixed device driver must configure its interrupt routing.
    device->InterruptPin         = INTERRUPT_NONE;
    device->InterruptLine        = INTERRUPT_NONE;
    device->InterruptAcpiConform = 0;

    oserr = DmDeviceCreate(&device->Base, DEVICE_REGISTER_FLAG_LOADDRIVER, NULL, &id);
    if (oserr != OS_EOK) {
        ERROR("__InstallFixedBusDevice: registration of %s failed: %u", description, oserr);
        free(device->Base.Identification.Description);
        device->Base.Identification.Description = NULL;
        return oserr;
    }
    TRACE("__InstallFixedBusDevice: registered %s as device %u", description, id);
    return OS_EOK;
}

static oserr_t
__InstallPS2Controller(void)
{
    BusDevice_t* device;
    oserr_t      oserr;

    TRACE("__InstallPS2Controller()");

    device = calloc(1, sizeof(BusDevice_t));
    if (device == NULL) {
        ERROR("__InstallPS2Controller: failed to allocate controller description");
        return OS_EOOM;
    }

    // Identify the fixed PS/2 controller when matching its driver.
    device->Base.ProductId = PCI_PS2_DEVICEID;

    oserr = DeviceIoCreatePort(&device->IoSpaces[0], __PS2_DATA_PORT, 1);
    if (oserr != OS_EOK) {
        ERROR("__InstallPS2Controller: failed to initialize data port 0x%x: %u", __PS2_DATA_PORT, oserr);
        free(device);
        return oserr;
    }

    oserr = DeviceIoCreatePort(&device->IoSpaces[1], __PS2_COMMAND_PORT, 1);
    if (oserr != OS_EOK) {
        ERROR("__InstallPS2Controller: failed to initialize command/status port 0x%x: %u",
              __PS2_COMMAND_PORT, oserr);
        free(device);
        return oserr;
    }

    oserr = __InstallFixedBusDevice(device, "PS/2 Controller");
    if (oserr != OS_EOK) {
        ERROR("__InstallPS2Controller: failed to register controller: %u", oserr);
        free(device);
        return oserr;
    }
    return OS_EOK;
}

void
LegacyEnumerate(
    _Out_ struct DmStartupResult* result)
{
    AcpiDescriptor_t acpi = { 0 };
    oserr_t          status;

    __DmStartupFromStatus(OS_EOK, result);
    if (g_legacyStartup == __LegacyStartupDone) {
        return;
    }

    // The namespace decides first. The ACPI device bus runs before this
    // step, and tells when it has not walked the namespace yet.
    switch (AcpiBusListsId(g_ps2AcpiIds, SIZEOF_ARRAY(g_ps2AcpiIds))) {
        case AcpiBusIdNotKnownYet:
            __DmStartupRetryResult(OS_EBUSY, result);
            TRACE("LegacyEnumerate: the ACPI device bus has not walked the namespace yet");
            return;
        case AcpiBusIdListed:
            g_legacyStartup = __LegacyStartupDone;
            DEBUG("LegacyEnumerate: the ACPI namespace lists the PS/2 controller, it is bound through the ACPI device bus");
            return;
        case AcpiBusIdNotListed:
            break;
    }

    // The ACPI boot flags say whether the machine has an 8042 controller. A
    // query that may succeed later is tried again on the next startup attempt.
    status = AcpiQueryStatus(&acpi);
    __DmStartupFromStatus(status, result);
    if (result->Outcome == DmStartupRetry) {
        WARNING("LegacyEnumerate: ACPI status query requires a retry (%u)", status);
        return;
    }

    // Every other answer settles the question, so the step is complete from
    // here on, whether or not the controller gets registered.
    __DmStartupFromStatus(OS_EOK, result);
    g_legacyStartup = __LegacyStartupDone;

    // Assume an 8042 controller is present when ACPI is unavailable or its
    // boot flags are zero. Otherwise, require the firmware's 8042 flag.
    if (status == OS_EOK && acpi.BootFlags != 0 && !(acpi.BootFlags & ACPI_IA_8042)) {
        TRACE("LegacyEnumerate: ACPI reports no 8042 controller (BootFlags 0x%x)", acpi.BootFlags);
        return;
    }

    status = __InstallPS2Controller();
    if (status != OS_EOK) {
        WARNING("LegacyEnumerate: the system starts without a PS/2 controller (%u)", status);
    }
}
