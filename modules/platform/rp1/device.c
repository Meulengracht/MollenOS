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
 * The RP1 driver: the RP1 block table, its setup hooks and chip functions
 * for the shared platform controller host
 * (modules/platform/common/controller-host.c), and the module itself
 * (PLATFORM_CONTROLLER_MODULE). The register work is in clocks.c and gpio.c.
 *
 * deviced registers each RP1 block as a device of its own. The host picks
 * the kind of block by the compatible list deviced sends with the device
 * (g_blockTypes). A device whose compatibles name no known kind is refused.
 * The clock block reads its node for the rates the tree assigns.
 * The kinds are the clock block, "raspberrypi,rp1-clocks", and the GPIO and
 * pin block, "raspberrypi,rp1-gpio".
 *
 * The shared host manages the device list, the two-lock serving boundary,
 * setup and teardown order, protocol registration, and controller enable or
 * disable calls. Its contract adapters take the clock, GPIO and pin requests
 * of deviced and call the chip functions of a block's tables under the
 * host's service lock. There is no DeviceStart because neither block does
 * DMA.
 */

#include <ddk/platform/controller-module.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>

#include "clocks.h"
#include "gpio.h"
#include "registers.h"

/**
 * @brief The kinds of RP1 block the driver serves.
 */
enum __Rp1BlockKind {
    __Rp1BlockClocks,
    __Rp1BlockGpio
};

// Reads the resources of a block. Every block of the driver lives inside
// RP1, so its parent must be the RP1 PCI device. The register offsets of
// clocks.c and gpio.c are only right there.
static oserr_t
__ReadResources(
    _In_  PlatformControllerDevice_t* device,
    _Out_ struct DeviceResources*     resources)
{
    oserr_t oserr;

    oserr = DeviceGetResources(device->DeviceId, resources);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: reading the device resources failed: %u", device->DeviceId, oserr);
        return oserr;
    }

    if (resources->ParentPci.VendorId != RP1_PCI_VENDOR_ID || resources->ParentPci.ProductId != RP1_PCI_DEVICE_ID) {
        ERROR("RP1 %u: the parent PCI device is %04x:%04x, the driver needs RP1 (%04x:%04x)",
              device->DeviceId, resources->ParentPci.VendorId, resources->ParentPci.ProductId,
              RP1_PCI_VENDOR_ID, RP1_PCI_DEVICE_ID);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Reads the firmware node of a block, for the properties its Describe
// needs. The block type was found from the description deviced sent with
// register_device, without the node.
static oserr_t
__ReadNode(
    _In_  PlatformControllerDevice_t* device,
    _Out_ DeviceFirmwareNode_t*       node)
{
    oserr_t oserr;

    oserr = DeviceFirmwareNodeRead(device->DeviceId, node);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: reading the firmware node failed: %u", device->DeviceId, oserr);
        return oserr;
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The clock block.

static oserr_t
__ClocksDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    Rp1ClockBlock_t*     block = device->State;
    DeviceFirmwareNode_t node;
    oserr_t              oserr;

    (void)context;
    Rp1ClocksInitialize(block, device->DeviceId);
    oserr = __ReadNode(device, &node);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = Rp1ClocksDescribe(block, &node);
    DeviceFirmwareNodeDestroy(&node);
    return oserr;
}

static oserr_t
__ClocksSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    Rp1ClockBlock_t*       block = device->State;
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = __ReadResources(device, &resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (resources.Count < 1) {
        ERROR("RP1 %u: the clock block has no register range", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    // The range is checked before it is mapped so a short one is never acquired.
    oserr = Rp1ClocksCheckRange(block, &resources.Registers[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->Ranges[0] = resources.Registers[0];
    device->RangeCount = 1;
    return OS_EOK;
}

// Reads registers only. A failed check refuses parts of the block and is
// logged. The block still serves the rest.
static oserr_t
__ClocksCheck(
    _In_ PlatformControllerDevice_t* device)
{
    Rp1ClockBlock_t* block = device->State;

    Rp1ClocksCheck(block, &device->Ranges[0]);
    NOTICE("RP1 %u: serving the clock block, %u of %u clocks can be used",
           device->DeviceId, Rp1ClocksReadyCount(block), RP1_CLOCK_ROWS);
    return OS_EOK;
}

// Puts back the clocks deviced started, while the registers stay mapped.
static oserr_t
__ClocksRestore(
    _In_ PlatformControllerDevice_t* device)
{
    return Rp1ClocksRestoreAll(device->State);
}

/////////////////////////////////////////////////////////////////////////////
// The GPIO and pin block.

static oserr_t
__GpioDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    Rp1GpioInitialize(device->State, device->DeviceId);
    return OS_EOK;
}

static oserr_t
__GpioSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    Rp1GpioBlock_t*        block = device->State;
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = __ReadResources(device, &resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The ranges are checked before any is mapped so a short one is never acquired.
    oserr = Rp1GpioCheckRanges(block, &resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    for (uint32_t i = 0; i < RP1_GPIO_RANGE_COUNT; i++) {
        device->Ranges[i] = resources.Registers[i];
    }
    device->RangeCount = RP1_GPIO_RANGE_COUNT;
    return OS_EOK;
}

static oserr_t
__GpioCheck(
    _In_ PlatformControllerDevice_t* device)
{
    Rp1GpioAttach(
        device->State,
        &device->Ranges[RP1_GPIO_CONTROL_RANGE],
        &device->Ranges[RP1_GPIO_RIO_RANGE],
        &device->Ranges[RP1_GPIO_PADS_RANGE]
    );
    NOTICE("RP1 %u: serving the GPIO and pin block (%u lines)", device->DeviceId, RP1_GPIO_COUNT);
    return OS_EOK;
}

// Puts back the pins deviced applied, while the registers stay mapped.
static oserr_t
__GpioRestore(
    _In_ PlatformControllerDevice_t* device)
{
    return Rp1GpioRestoreAll(device->State);
}

// The clock requests of clock.gr.
static oserr_t
__ClocksGetEnabled(
    _In_  void*    state,
    _In_  uint32_t clock,
    _Out_ bool*    enabledOut)
{
    return Rp1ClocksGetEnabled(state, clock, enabledOut);
}

static oserr_t
__ClocksSetEnabled(
    _In_ void*    state,
    _In_ uint32_t clock,
    _In_ bool     enabled)
{
    return Rp1ClocksSetEnabled(state, clock, enabled);
}

static oserr_t
__ClocksGetRate(
    _In_  void*     state,
    _In_  uint32_t  clock,
    _Out_ uint64_t* rateOut)
{
    return Rp1ClocksGetRate(state, clock, rateOut);
}

static oserr_t
__ClocksSetMinRate(
    _In_  void*     state,
    _In_  uint32_t  clock,
    _In_  uint64_t  minimum,
    _Out_ uint64_t* rateOut)
{
    return Rp1ClocksSetMinRate(state, clock, minimum, rateOut);
}

static const PlatformClockOperations_t g_clockOperations = {
    PLATFORM_CLOCK_PROTOCOL,
    .GetEnabled = __ClocksGetEnabled,
    .SetEnabled = __ClocksSetEnabled,
    .GetRate = __ClocksGetRate,
    .SetMinRate = __ClocksSetMinRate
};

// The line requests of gpio.gr. The block has no interrupt lines of its own
// for deviced, so the interrupt calls answer OS_ENOTSUPPORTED.
static oserr_t
__GpioSetDirection(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ bool     output,
    _In_ uint32_t value)
{
    return Rp1GpioSetDirection(state, line, output ? 1 : 0, value);
}

static oserr_t
__GpioSetValue(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ uint32_t value)
{
    return Rp1GpioSetValue(state, line, value);
}

static oserr_t
__GpioGetValue(
    _In_  void*     state,
    _In_  uint32_t  line,
    _Out_ uint32_t* valueOut)
{
    return Rp1GpioGetValue(state, line, valueOut);
}

static const PlatformGpioOperations_t g_gpioOperations = {
    PLATFORM_GPIO_PROTOCOL,
    .SetDirection = __GpioSetDirection,
    .SetValue = __GpioSetValue,
    .GetValue = __GpioGetValue
};

// The pin requests of pins.gr. enum Rp1PinBias has the order of the
// contract's bias.
_Static_assert((int)Rp1PinBiasUnchanged == (int)PlatformPinBiasUnchanged &&
               (int)Rp1PinBiasNone == (int)PlatformPinBiasNone &&
               (int)Rp1PinBiasPullUp == (int)PlatformPinBiasPullUp &&
               (int)Rp1PinBiasPullDown == (int)PlatformPinBiasPullDown,
               "the RP1 pin bias must match the contract's");

static oserr_t
__PinsApply(
    _In_ void*                state,
    _In_ const char*          pin,
    _In_ const char*          function,
    _In_ enum PlatformPinBias bias)
{
    return Rp1PinsApply(state, pin, function, (enum Rp1PinBias)bias);
}

static oserr_t
__PinsRestore(
    _In_ void*       state,
    _In_ const char* pin)
{
    return Rp1PinsRestore(state, pin);
}

static const PlatformPinsOperations_t g_pinsOperations = {
    PLATFORM_PINS_PROTOCOL,
    .Apply = __PinsApply,
    .Restore = __PinsRestore
};

static const PlatformControllerBlockType_t g_blockTypes[] = {
    {
        .Kind = __Rp1BlockClocks,
        .Compatible = "raspberrypi,rp1-clocks",
        .StateSize = sizeof(Rp1ClockBlock_t),
        .Operations = {
            .Describe = __ClocksDescribe,
            .SelectRanges = __ClocksSelectRanges,
            .Check = __ClocksCheck,
            .Restore = __ClocksRestore
        },
        .Clock = &g_clockOperations
    },
    {
        .Kind = __Rp1BlockGpio,
        .Compatible = "raspberrypi,rp1-gpio",
        .StateSize = sizeof(Rp1GpioBlock_t),
        .Operations = {
            .Describe = __GpioDescribe,
            .SelectRanges = __GpioSelectRanges,
            .Check = __GpioCheck,
            .Restore = __GpioRestore
        },
        .Gpio = &g_gpioOperations,
        .Pins = &g_pinsOperations
    }
};

static const PlatformControllerModule_t g_module = {
    .LogTag = "RP1",
    .Types = g_blockTypes,
    .TypeCount = sizeof(g_blockTypes) / sizeof(g_blockTypes[0]),
    .Description = PlatformControllerDescriptionPlatform
};

PLATFORM_CONTROLLER_MODULE(g_module)
