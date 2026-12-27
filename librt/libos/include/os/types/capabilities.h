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
 * Capabilities Interface
 * - Defines the capabilities that can be granted to processes. Mostly this
 *   applies to privileged operations within the kernel, that drivers or 
 *   services may require.
 */

#ifndef __OS_TYPES_CAPABILITIES_H__
#define __OS_TYPES_CAPABILITIES_H__

typedef enum Capabilities {
    // Grant the capability to grant other processes capabilities.
    // This is a super privilege.
    CAPABILITY_GRANT_CAPABILITY          = 0x00000001U,
    // Grant the capability to query and access firmware resources.
    // This is either ACPI or DeviceTree resources.
    CAPABILITY_FIRMWARE_ACCESS           = 0x00000002U,
    // Grant the capability to access the kernel initramfs.
    CAPABILITY_RAMDISK_ACCESS            = 0x00000004U,
    // Grant the capability to access device I/O spaces.
    CAPABILITY_DEVICEIO_ACCESS           = 0x00000008U,
    // Grant the capability to register new device I/O spaces.
    CAPABILITY_DEVICEIO_MANAGEMENT       = (0x00000010U | CAPABILITY_DEVICEIO_ACCESS),
    // Grant the capability to allocate and manage interrupts.
    CAPABILITY_INTERRUPT_CONTROL         = 0x00000020U,
    // Grant the capability to create memory spaces.
    CAPABILITY_MEMORYSPACE_MANAGEMENT    = 0x00000040U,
    // Grant the capability to read all messages in the kernel log.
    CAPABILITY_SYSLOG_READ               = 0x00000080U,
    // Grant the capability to map the boot framebuffer and draw on it.
    CAPABILITY_BOOT_VIDEO                = 0x00000100U,
    // Grant the capability to turn the machine off or reset it with the
    // power system call (SystemPower). Only the power service holds it.
    CAPABILITY_POWER_CONTROL             = 0x00000200U,
    // Grant the capability to resolve interrupt controllers and line sources
    // for devices, and to create, bind and attach bus handlers. Resolving a
    // PCI function can make the kernel create a controller for it. Only the
    // device manager holds it. Includes CAPABILITY_INTERRUPT_CONTROL.
    CAPABILITY_INTERRUPT_HOST            = (0x00000400U | CAPABILITY_INTERRUPT_CONTROL),
    // Grant the capability to open a control session on a display module,
    // which changes what the screens show. A display module checks it when
    // a client opens such a session. The kernel does not check it.
    CAPABILITY_DISPLAY_CONTROL           = 0x00000800U,
    // Grant the capability to open the console session of a display module,
    // whose picture is on the screen while no control session shows one. It
    // gives no control of the screen. A display module checks it when a
    // client opens such a session. The kernel does not check it.
    CAPABILITY_DISPLAY_CONSOLE           = 0x00001000U,
    // Grant the capability to stop the system log from drawing on the screen,
    // and to let it draw again (inhibit and uninhibit of the syslog contract).
    // The syslog service checks it for each of the two calls. The kernel does
    // not check it.
    CAPABILITY_CONSOLE_INHIBIT           = 0x00002000U
} Capabilities_t;

// All defined capability bits. Unknown bits must not become latent privileges.
#define CAPABILITY_ALL (CAPABILITY_GRANT_CAPABILITY | CAPABILITY_FIRMWARE_ACCESS | \
    CAPABILITY_RAMDISK_ACCESS | CAPABILITY_DEVICEIO_MANAGEMENT | \
    CAPABILITY_INTERRUPT_HOST | CAPABILITY_MEMORYSPACE_MANAGEMENT | \
    CAPABILITY_SYSLOG_READ | CAPABILITY_BOOT_VIDEO | CAPABILITY_POWER_CONTROL | \
    CAPABILITY_DISPLAY_CONTROL | CAPABILITY_DISPLAY_CONSOLE | CAPABILITY_CONSOLE_INHIBIT)

#endif //!__OS_TYPES_CAPABILITIES_H__
