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
 * Qualcomm TLMM module (QCOM0F0C), stage N4 of docs/acpi-input-design.md:
 * the module entry points, the driver contract handlers, and the GPIO
 * controller requests of deviced. The driver only tells deviced which GIC
 * line carries a GpioInt pin, and sets up the PDC pin of that line while a
 * driver uses it (route.c). It serves no GPIO line: set_direction,
 * set_value and get_value answer OS_ENOTSUPPORTED. Setup and teardown are in
 * device.c.
 *
 * deviced waits for each answer with its locks held, so the handlers never
 * call deviced. They reach only the service lock of device.c, the mapped
 * PDC registers, logging and the gracht answer.
 */

#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_gpio_service_server.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

// route.c reads the pin flags with its own names for these bits.
_Static_assert(CTT_GPIO_INTERRUPT_FLAGS_LEVEL == 0x1, "the level flag must match route.c");
_Static_assert(CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_LOW == 0x2, "the active low flag must match route.c");
_Static_assert(CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_BOTH == 0x4, "the active both flag must match route.c");

oserr_t
OnLoad(void)
{
    int result;

    TlmmDeviceInitialize();

    // deviced registers and unregisters devices through the driver
    // protocol. The gpio contract follows once a TLMM is set up.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("qcom-tlmm: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    TlmmDeviceReleaseAll();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The driver uses no interrupts. Everything belongs to the IPC server.
    (void)event;
    return OS_ENOENT;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    return TlmmDeviceUnregister(device->Id);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // Only the ACPI device bus publishes a QCOM0F0C device.
    if (description->content_type != SYS_DEVICE_CONTENT_ACPI) {
        ERROR("qcom-tlmm: device of content type %u is not an ACPI device",
              (unsigned int)description->content_type);
        return;
    }
    TlmmDeviceRegister(description->content.acpi.id,
                       description->content.acpi.path != NULL ? description->content.acpi.path : "-");
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // deviced learns that the device is a controller from
    // DeviceControllerEnable, so nothing is published here.
    (void)message;
    (void)deviceId;
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         count)
{
    int result;
    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        ERROR("qcom-tlmm: sending the ioctl answer failed: %i", result);
    }
}

// A failed send cannot be answered again. deviced runs into its own deadline
// for the request, so the line here only says why.
static void
__LogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("qcom-tlmm %u: sending the %s answer failed: %i", deviceId, answer, result);
    }
}

void
ctt_gpio_set_direction_invocation(
    _In_ struct gracht_message*        message,
    _In_ const uuid_t                  deviceId,
    _In_ const uint32_t                line,
    _In_ const enum ctt_gpio_direction direction,
    _In_ const uint32_t                value)
{
    int result;
    (void)line;
    (void)direction;
    (void)value;

    // The driver touches no TLMM register, so it changes no line.
    result = ctt_gpio_set_direction_response(message, OS_ENOTSUPPORTED);
    __LogUnsentAnswer(deviceId, "GPIO direction", result);
}

void
ctt_gpio_set_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line,
    _In_ const uint32_t         value)
{
    int result;
    (void)line;
    (void)value;

    result = ctt_gpio_set_value_response(message, OS_ENOTSUPPORTED);
    __LogUnsentAnswer(deviceId, "GPIO level", result);
}

void
ctt_gpio_get_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    int result;
    (void)line;

    // Reading a level would read a TLMM register.
    result = ctt_gpio_get_value_response(message, OS_ENOTSUPPORTED, 0);
    __LogUnsentAnswer(deviceId, "GPIO read", result);
}

void
ctt_gpio_interrupt_route_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags)
{
    uint32_t resource = 0;
    oserr_t  oserr;
    int      result;
    (void)flags;

    oserr = TlmmDeviceRoute(deviceId, pin, &resource);
    result = ctt_gpio_interrupt_route_response(message, oserr, CTT_GPIO_ROUTE_DIRECT, resource);
    __LogUnsentAnswer(deviceId, "GPIO interrupt route", result);
}

void
ctt_gpio_interrupt_connect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags,
    _In_ const uint32_t         line)
{
    oserr_t oserr;
    int     result;

    oserr = TlmmDeviceConnect(deviceId, pin, flags, line);
    result = ctt_gpio_interrupt_connect_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO interrupt connect", result);
}

void
ctt_gpio_interrupt_disconnect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin)
{
    oserr_t oserr;
    int     result;

    oserr = TlmmDeviceDisconnect(deviceId, pin);
    result = ctt_gpio_interrupt_disconnect_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO interrupt disconnect", result);
}
