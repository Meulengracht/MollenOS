/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The Raspberry Pi firmware driver: the block type of the mailbox device,
 * its setup hooks and chip functions for the shared platform controller host
 * (modules/platform/common/controller-host.c), and the module itself
 * (PLATFORM_CONTROLLER_MODULE). The steps behind the hooks are in
 * firmware.c, and the GPIO, clock and display services in gpio.c, clock.c
 * and display.c.
 *
 * The host runs the setup of a device in this order:
 * 1. RpiFirmwareInitialize, then DevicePrepare.
 * 2. The register window (memory, at least RPI_MAILBOX_WINDOW_SIZE bytes)
 *    is found and mapped.
 * 3. The DMA context and the message page are set up, then DeviceStart. The
 *    page exists before DeviceStart, which lets the firmware reach memory
 *    through the device's DMA description.
 * 4. The board information is read and logged. The firmware revision proves
 *    that the transport works.
 * 5. The gpio, clock and firmware contracts are registered with the module's
 *    IPC server (once per module).
 * 6. The device starts serving: requests for it reach the services.
 * 7. DeviceControllerEnable for GPIO, clock and firmware requests. deviced
 *    may send requests before this returns, which is why step 6 comes first.
 *    A kind the device tree has nothing of (OS_ENOENT) is logged and left
 *    out (PlatformControllerEnableEachKind).
 *
 * Teardown runs when the module stops, and after a failed setup:
 * 1. DeviceControllerDisable for the enabled kinds. OS_EBUSY means another
 *    device still uses a clock or a line, so the device keeps serving.
 * 2. The device stops serving. After this no request uses it.
 * 3. RpiFirmwareCloseMessagePage: the message page, then the DMA context.
 *    The page is kept while the firmware still owes an answer.
 * 4. The register window is released, then DeviceStop.
 * A step that fails ends the teardown and is logged. Nothing tries again,
 * except that the module stop makes one more attempt for a device whose
 * setup failed and whose teardown did not finish.
 *
 * Locking:
 * - The host's Lock serializes registration and the module stop. These call
 *   deviced and may hold the lock for a long time.
 * - The host's ListLock protects the device list, for short sections only.
 * - The device's ServeLock protects its serving state. A GPIO, clock or
 *   firmware request holds it while it runs (the contract adapters of the
 *   host take it), so stopping to serve waits for a running request. It is
 *   never held across a call to deviced, because deviced may send a request while it handles
 *   our call (during DeviceControllerEnable) and that request needs this
 *   lock.
 * - The firmware's CallLock serializes property calls. Order: Lock, then
 *   ServeLock, then CallLock.
 * - A display stop holds ServeLock and CallLock for up to 3 seconds
 *   (RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US). Every other request, and
 *   stopping to serve, waits that long. A GPIO or clock request holds them
 *   for at most two calls of 20 ms.
 *
 * Requests: the contract adapters of the host call the chip functions of the
 * tables below with ServeLock held. deviced waits for each answer with the
 * operation lock of the controller held, so a chip function must never call
 * deviced: such a call can hang until deviced's deadline for the request,
 * 1000 ms for a GPIO or clock request and 3500 ms for the display stop (see
 * mailbox.h).
 * Everything the chip functions reach was checked for that:
 * - ServeLock and the firmware's CallLock. Neither is held by anything
 *   that calls deviced.
 * - The mailbox registers, mapped at setup. Accesses are plain loads and
 *   stores (DeviceIoRead and DeviceIoWrite), no system calls.
 * - The message page through the CPU address taken at setup. No DMA calls.
 * - The time helpers: DDKGetTimeUs (OSGetTime and a spinlock), DDKStallUs
 *   (OSStall) and usched_job_sleep_us (timespec_get and the job scheduler).
 * - Logging, which is the OSSysLogWrite system call.
 * The calls that do reach deviced (DeviceSetStage, DeviceGetResources, the
 * DMA functions and DeviceControllerEnable and Disable) run only from
 * registration and teardown.
 */

#include <ddk/platform/controller-module.h>
#include <ddk/devices/controller.h>
#include <ddk/utils.h>

#include "firmware.h"

// The driver serves one kind of device, the mailbox.
#define __MAILBOX_KIND 0U

static oserr_t
__Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    RpiFirmwareInitialize(device->State, device->DeviceId);
    return OS_EOK;
}

static oserr_t
__SelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    oserr_t oserr;

    oserr = RpiFirmwareFindWindow(device->State, &device->Ranges[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }
    device->RangeCount = 1;
    return OS_EOK;
}

static oserr_t
__OpenDma(
    _In_ PlatformControllerDevice_t* device)
{
    // The mailbox reads and writes the window the host has mapped.
    return RpiFirmwareOpenMessagePage(device->State, &device->Ranges[0]);
}

static oserr_t
__Check(
    _In_ PlatformControllerDevice_t* device)
{
    return RpiFirmwareLogBoard(device->State);
}

static void
__OnStarted(
    _In_ PlatformControllerDevice_t* device)
{
    // ControllerKinds holds the kinds deviced accepted.
    NOTICE("RPI-FW %u: serving%s%s%s", device->DeviceId,
        (device->ControllerKinds & DEVICE_CONTROLLER_GPIO) ? " GPIO lines" : "",
        (device->ControllerKinds & DEVICE_CONTROLLER_CLOCK) ? " clocks" : "",
        (device->ControllerKinds & DEVICE_CONTROLLER_FIRMWARE) ? " firmware requests" : "");
}

static oserr_t
__CloseDma(
    _In_ PlatformControllerDevice_t* device)
{
    return RpiFirmwareCloseMessagePage(device->State);
}

// The line requests of gpio.gr on the firmware's GPIO expander. It has no
// interrupts and is described by the device tree, so deviced never routes a
// pin through it, and the interrupt calls answer OS_ENOTSUPPORTED.
static oserr_t
__GpioSetDirection(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ bool     output,
    _In_ uint32_t value)
{
    return RpiGpioSetDirection(state, line, output, value);
}

static oserr_t
__GpioSetValue(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ uint32_t value)
{
    return RpiGpioSetValue(state, line, value);
}

static oserr_t
__GpioGetValue(
    _In_  void*     state,
    _In_  uint32_t  line,
    _Out_ uint32_t* valueOut)
{
    return RpiGpioGetValue(state, line, valueOut);
}

static const PlatformGpioOperations_t g_gpioOperations = {
    PLATFORM_GPIO_PROTOCOL,
    .SetDirection = __GpioSetDirection,
    .SetValue = __GpioSetValue,
    .GetValue = __GpioGetValue
};

// The clock requests of clock.gr on the firmware's clocks.
static oserr_t
__FirmwareClockGetEnabled(
    _In_  void*    state,
    _In_  uint32_t clock,
    _Out_ bool*    enabledOut)
{
    return RpiClockGetEnabled(state, clock, enabledOut);
}

static oserr_t
__FirmwareClockSetEnabled(
    _In_ void*    state,
    _In_ uint32_t clock,
    _In_ bool     enabled)
{
    return RpiClockSetEnabled(state, clock, enabled);
}

static oserr_t
__FirmwareClockGetRate(
    _In_  void*     state,
    _In_  uint32_t  clock,
    _Out_ uint64_t* rateOut)
{
    return RpiClockGetRate(state, clock, rateOut);
}

static oserr_t
__FirmwareClockSetMinRate(
    _In_  void*     state,
    _In_  uint32_t  clock,
    _In_  uint64_t  minimum,
    _Out_ uint64_t* rateOut)
{
    return RpiClockSetMinRate(state, clock, minimum, rateOut);
}

static const PlatformClockOperations_t g_clockOperations = {
    PLATFORM_CLOCK_PROTOCOL,
    .GetEnabled = __FirmwareClockGetEnabled,
    .SetEnabled = __FirmwareClockSetEnabled,
    .GetRate = __FirmwareClockGetRate,
    .SetMinRate = __FirmwareClockSetMinRate
};

// The request of firmware.gr that deviced forwards.
static oserr_t
__FirmwareStopDisplay(
    _In_ void* state)
{
    return RpiFirmwareStopDisplay(state);
}

static const PlatformFirmwareOperations_t g_firmwareOperations = {
    PLATFORM_FIRMWARE_PROTOCOL,
    .StopDisplay = __FirmwareStopDisplay
};

static const PlatformControllerBlockType_t g_blockTypes[] = {
    {
        .Kind = __MAILBOX_KIND,
        .Compatible = "brcm,bcm2835-mbox",
        .StateSize = sizeof(RpiFirmware_t),
        .StartMode = PlatformControllerStartDma,
        .EnableMode = PlatformControllerEnableEachKind,
        .Operations = {
            .Describe = __Describe,
            .SelectRanges = __SelectRanges,
            .OpenDma = __OpenDma,
            .Check = __Check,
            .OnStarted = __OnStarted,
            .CloseDma = __CloseDma
        },
        .Gpio = &g_gpioOperations,
        .Clock = &g_clockOperations,
        .Firmware = &g_firmwareOperations
    }
};

static const PlatformControllerModule_t g_module = {
    .LogTag = "RPI-FW",
    .Types = g_blockTypes,
    .TypeCount = sizeof(g_blockTypes) / sizeof(g_blockTypes[0]),
    .Description = PlatformControllerDescriptionPlatform
};

PLATFORM_CONTROLLER_MODULE(g_module)
