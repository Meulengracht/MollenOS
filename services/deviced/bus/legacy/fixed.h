/**
 * MollenOS
 *
 * Copyright 2015, Philip Meulengracht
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
 * registers them itself. See fixed.c.
 */

#ifndef __DEVICED_BUS_LEGACY_FIXED_H__
#define __DEVICED_BUS_LEGACY_FIXED_H__

#include <os/osdefs.h>
#include <startup.h>

// Vendor and device IDs used to match drivers for fixed legacy devices, and for the
// boot framebuffer (framebuffer.c).
#define PCI_FIXED_VENDORID       0xFFEF
#define PCI_CMOS_RTC_DEVICEID    0x0010
#define PCI_PIT_DEVICEID         0x0020
#define PCI_PS2_DEVICEID         0x0030
#define PCI_FRAMEBUFFER_DEVICEID 0x0040

/**
 * @brief Register the fixed legacy devices of the machine. This is a step of
 * device startup, and only the first call that gets an answer from ACPI does
 * the work.
 *
 * The only such device is the PS/2 keyboard and mouse controller. It is
 * registered when ACPI is unavailable, when the ACPI boot flags are all zero,
 * or when they have the 8042 flag. A controller that cannot be registered is
 * logged and the system starts without it. Where deviced runs the AML
 * interpreter, this step runs after the ACPI device bus, and registers
 * nothing when the namespace lists a PS/2 keyboard or mouse device, which
 * the bus binds to the driver instead (D27).
 *
 * @param result Receives DmStartupRetry while the ACPI status cannot be read
 *               yet or the ACPI device bus has not walked the namespace, and
 *               DmStartupComplete otherwise.
 */
__EXTERN void
LegacyEnumerate(
    _Out_ struct DmStartupResult* result);

#endif // __DEVICED_BUS_LEGACY_FIXED_H__
