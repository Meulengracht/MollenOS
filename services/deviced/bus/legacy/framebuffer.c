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
 * The boot framebuffer. On a PC and on QEMU it belongs to the firmware and not to a
 * device that a bus lists, so the device manager registers it itself, as a step of
 * device startup (BootFramebufferEnumerate). The driver is found by the vendor and the
 * product of the device, as for the fixed devices of a PC (fixed.c).
 *
 * The device says nothing about the framebuffer. Its driver asks the kernel for the mode
 * and the mapping, and needs the capability boot-video for the mapping.
 *
 * The Raspberry Pi has no such step. Its display driver tells the firmware to stop, and
 * the framebuffer is gone then (modules/graphics/bcm-display).
 */

//#define __TRACE

#include <ddk/devices/bus.h>
#include <ddk/interrupts/interrupt.h>
#include <os/syslog.h>
#include <ddk/system/video.h>
#include <stdlib.h>
#include <string.h>

#include <bus/legacy/fixed.h>
#include <bus/legacy/framebuffer.h>
#include <devices.h>

// Class and subclass of the device. Its driver matches the vendor and the product, so
// both hold a value no PCI class uses, as in fixed.c.
#define __FRAMEBUFFER_DEVICE_CLASS 0xFF0F

#define __FRAMEBUFFER_DESCRIPTION "Boot framebuffer"

enum __FramebufferStartup {
    // The kernel was not asked yet.
    __FramebufferStartupPending,
    // The device was registered, or there is nothing to register.
    __FramebufferStartupDone
};

static enum __FramebufferStartup g_framebufferStartup = __FramebufferStartupPending;

// Registers the device. On success the registry owns the description and its string.
static oserr_t
__InstallFramebuffer(void)
{
    BusDevice_t* device;
    uuid_t       id;
    oserr_t      oserr;

    TRACE("__InstallFramebuffer()");

    device = calloc(1, sizeof(BusDevice_t));
    if (device == NULL) {
        ERROR("__InstallFramebuffer: failed to allocate the device description");
        return OS_EOOM;
    }

    device->Base.ParentId  = UUID_INVALID;
    device->Base.Kind      = DeviceDescriptionBus;
    device->Base.Length    = sizeof(BusDevice_t);
    device->Base.VendorId  = PCI_FIXED_VENDORID;
    device->Base.ProductId = PCI_FRAMEBUFFER_DEVICEID;
    device->Base.Class     = __FRAMEBUFFER_DEVICE_CLASS;
    device->Base.Subclass  = __FRAMEBUFFER_DEVICE_CLASS;
    device->Base.Identification.Description = strdup(__FRAMEBUFFER_DESCRIPTION);
    if (device->Base.Identification.Description == NULL) {
        // A missing description does not prevent registration.
        WARNING("__InstallFramebuffer: failed to copy the description");
    }

    // A framebuffer has no interrupt.
    device->InterruptPin  = INTERRUPT_NONE;
    device->InterruptLine = INTERRUPT_NONE;

    oserr = DmDeviceCreate(&device->Base, DEVICE_REGISTER_FLAG_LOADDRIVER, NULL, &id);
    if (oserr != OS_EOK) {
        ERROR("__InstallFramebuffer: registration failed: %u", oserr);
        free(device->Base.Identification.Description);
        free(device);
        return oserr;
    }
    TRACE("__InstallFramebuffer: registered as device %u", id);
    return OS_EOK;
}

void
BootFramebufferEnumerate(
    _Out_ struct DmStartupResult* result)
{
    OSBootVideoDescriptor_t video;
    oserr_t                 oserr;

    // No outcome of this step needs another attempt, so it is always complete.
    __DmStartupFromStatus(OS_EOK, result);
    if (g_framebufferStartup == __FramebufferStartupDone) {
        return;
    }
    g_framebufferStartup = __FramebufferStartupDone;

    oserr = BootVideoQuery(&video);
    if (oserr != OS_EOK) {
        ERROR("BootFramebufferEnumerate: failed to query the boot video mode: %u", oserr);
        return;
    }

    // The query also succeeds without a framebuffer, and in the text mode of a PC.
    if (video.Type != OSBOOTVIDEO_FRAMEBUFFER) {
        TRACE("BootFramebufferEnumerate: the kernel has no framebuffer (type %u)", (unsigned int)video.Type);
        return;
    }

    // A bus display driver (such as virtio-gpu) replaces the GOP framebuffer.
    if (DmDeviceHasBusDisplayDriver()) {
        NOTICE("BootFramebufferEnumerate: a bus display driver is present, skipping the boot framebuffer");
        return;
    }

    oserr = __InstallFramebuffer();
    if (oserr != OS_EOK) {
        WARNING("BootFramebufferEnumerate: the system starts without a display on the boot framebuffer (%u)", oserr);
        return;
    }
    NOTICE("BootFramebufferEnumerate: registered the boot framebuffer, %ux%u",
           (unsigned int)video.Width, (unsigned int)video.Height);
}
