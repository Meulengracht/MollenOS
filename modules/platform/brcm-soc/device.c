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
 * The Broadcom SoC driver: the block table, its setup hooks and chip
 * functions for the shared platform controller host
 * (modules/platform/common/controller-host.c), and the module itself
 * (PLATFORM_CONTROLLER_MODULE). The register work is in gio.c, dvp.c and
 * pm.c.
 *
 * deviced registers each block of the SoC as a device of its own. The host
 * picks the kind of block by the compatible list deviced sends with the
 * device (g_blockTypes). A device whose compatibles name no known kind is
 * refused. The GPIO and pm blocks read their node for its properties.
 * The kinds are the GPIO blocks of the BCM2712 ("brcm,brcmstb-gpio"), the
 * HDMI dvp blocks of the BCM2711 and BCM2712 ("brcm,brcm2711-dvp"), and the
 * power management blocks of the BCM2711 ("brcm,bcm2711-pm") and BCM2712
 * ("brcm,bcm2712-pm").
 *
 * The shared host manages the device list, the two-lock serving boundary,
 * setup and teardown order, protocol registration, and controller enable or
 * disable calls. No register is read or changed during setup. Lines, reset
 * lines, clock gates and the GPU keep what the boot firmware set until
 * deviced asks for a change.
 *
 * There is no DeviceStart. That stage lets a device do DMA, and neither kind
 * of block does any. DevicePrepare already gives access to the registers, and
 * DeviceControllerEnable only needs a prepared device. On the BCM2712 every
 * peripheral has a DMA route, so deviced refuses DeviceStart with
 * OS_ECANCELLED for a driver that never opened a DMA context. The first
 * Compute Module 5 run failed that way.
 */

#include <ddk/platform/controller-module.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>

#include "dvp.h"
#include "gio.h"
#include "pm.h"

/**
 * @brief The kinds of block the driver serves. Both pm types are of the pm
 * kind, as their state is a PmBlock_t.
 */
enum __BrcmSocBlockKind {
    __BrcmSocBlockGpio,
    __BrcmSocBlockDvp,
    __BrcmSocBlockPm
};

static oserr_t
__ReadResources(
    _In_  PlatformControllerDevice_t* device,
    _Out_ struct DeviceResources*     resources)
{
    oserr_t oserr;

    oserr = DeviceGetResources(device->DeviceId, resources);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: reading the device resources failed: %u", device->DeviceId, oserr);
        return oserr;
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
        ERROR("BRCM-SOC %u: reading the firmware node failed: %u", device->DeviceId, oserr);
        return oserr;
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The GPIO blocks.

static oserr_t
__GpioDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    GioBlock_t*          block = device->State;
    DeviceFirmwareNode_t node;
    oserr_t              oserr;

    (void)context;
    block->DeviceId = device->DeviceId;
    oserr = __ReadNode(device, &node);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = GioDescribe(block, &node);
    DeviceFirmwareNodeDestroy(&node);
    return oserr;
}

static oserr_t
__GpioSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = __ReadResources(device, &resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (resources.Count < 1) {
        ERROR("BRCM-SOC %u: the GPIO block has no register window", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    // Check the window before DeviceIoAcquire maps it so a short window is
    // never acquired.
    device->Ranges[0] = resources.Registers[0];
    oserr = GioAttach(device->State, &device->Ranges[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->RangeCount = 1;
    return OS_EOK;
}

static oserr_t
__GpioCheck(
    _In_ PlatformControllerDevice_t* device)
{
    GioBlock_t* block = device->State;

    NOTICE("BRCM-SOC %u: serving %u banks of GPIO lines", device->DeviceId, block->BankCount);
    return OS_EOK;
}

static oserr_t
__GpioRestore(
    _In_ PlatformControllerDevice_t* device)
{
    GioBlock_t* block = device->State;

    // Lines keep the levels deviced set. Nothing is written back.
    block->Registers = NULL;
    return OS_EOK;
}

// The line requests of gpio.gr. The STB GPIO blocks are described by the
// device tree and the driver uses no interrupts, so deviced never routes a
// pin through it, and the interrupt calls answer OS_ENOTSUPPORTED.
static oserr_t
__GpioSetDirection(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ bool     output,
    _In_ uint32_t value)
{
    return GioSetDirection(state, line, output ? 1 : 0, value);
}

static oserr_t
__GpioSetValue(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ uint32_t value)
{
    return GioSetValue(state, line, value);
}

static oserr_t
__GpioGetValue(
    _In_  void*     state,
    _In_  uint32_t  line,
    _Out_ uint32_t* valueOut)
{
    return GioGetValue(state, line, valueOut);
}

static const PlatformGpioOperations_t g_gpioOperations = {
    PLATFORM_GPIO_PROTOCOL,
    .SetDirection = __GpioSetDirection,
    .SetValue = __GpioSetValue,
    .GetValue = __GpioGetValue
};

/////////////////////////////////////////////////////////////////////////////
// The HDMI dvp blocks.

static oserr_t
__DvpDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    DvpInitialize(device->State, device->DeviceId);
    return OS_EOK;
}

static oserr_t
__DvpSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = __ReadResources(device, &resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (resources.Count < 1) {
        ERROR("BRCM-SOC %u: the dvp block has no register window", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    // Check the window before DeviceIoAcquire maps it so a short window is
    // never acquired. Mapping reads nothing.
    device->Ranges[0] = resources.Registers[0];
    oserr = DvpAttach(device->State, &device->Ranges[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->RangeCount = 1;
    return OS_EOK;
}

// Reads no register. A dvp block whose parent clock has no rate serves its
// reset lines only, and logs why.
static oserr_t
__DvpCheck(
    _In_ PlatformControllerDevice_t* device)
{
    DvpBlock_t* block = device->State;

    // Asks deviced for the rate of the parent clock. Reads no register.
    DvpReadParent(block);
    if (block->Parent != DvpParentRunning) {
        device->ControllerKinds = DEVICE_CONTROLLER_RESET;
        NOTICE("BRCM-SOC %u: serving the dvp block (%u reset lines, no clock gates)",
               device->DeviceId, DVP_RESET_COUNT);
        return OS_EOK;
    }

    NOTICE("BRCM-SOC %u: serving the dvp block (%u reset lines, %u clock gates at %llu Hz)",
           device->DeviceId, DVP_RESET_COUNT, DVP_CLOCK_COUNT,
           (unsigned long long)block->ParentRate);
    return OS_EOK;
}

static oserr_t
__DvpRestore(
    _In_ PlatformControllerDevice_t* device)
{
    DvpBlock_t* block = device->State;

    // deviced asserts every line and stops every clock it let run before it
    // lets the controller go. Nothing is written back here.
    block->Registers = NULL;
    return OS_EOK;
}

// The reset requests of reset.gr. Reset line n is bit n of the reset
// register.
static oserr_t
__DvpResetSet(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ bool     asserted)
{
    return DvpResetSet(state, line, asserted ? 1 : 0);
}

static const PlatformResetOperations_t g_dvpResetOperations = {
    PLATFORM_RESET_PROTOCOL,
    .Set = __DvpResetSet
};

// The clock requests of clock.gr: the two clock gates.
static oserr_t
__DvpClockGetEnabled(
    _In_  void*    state,
    _In_  uint32_t clock,
    _Out_ bool*    enabledOut)
{
    int     enabled = 0;
    oserr_t oserr;

    oserr = DvpClockGetEnabled(state, clock, &enabled);
    *enabledOut = enabled != 0;
    return oserr;
}

static oserr_t
__DvpClockSetEnabled(
    _In_ void*    state,
    _In_ uint32_t clock,
    _In_ bool     enabled)
{
    return DvpClockSetEnabled(state, clock, enabled ? 1 : 0);
}

static oserr_t
__DvpClockGetRate(
    _In_  void*     state,
    _In_  uint32_t  clock,
    _Out_ uint64_t* rateOut)
{
    return DvpClockGetRate(state, clock, rateOut);
}

static oserr_t
__DvpClockSetMinRate(
    _In_  void*     state,
    _In_  uint32_t  clock,
    _In_  uint64_t  minimum,
    _Out_ uint64_t* rateOut)
{
    return DvpClockSetMinRate(state, clock, minimum, rateOut);
}

static const PlatformClockOperations_t g_dvpClockOperations = {
    PLATFORM_CLOCK_PROTOCOL,
    .GetEnabled = __DvpClockGetEnabled,
    .SetEnabled = __DvpClockSetEnabled,
    .GetRate = __DvpClockGetRate,
    .SetMinRate = __DvpClockSetMinRate
};

/////////////////////////////////////////////////////////////////////////////
// The power management (pm) blocks.

// The pm block finds its ranges by the reg-names of its node.
static oserr_t
__PmDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ enum PmChip                 chip)
{
    DeviceFirmwareNode_t node;
    oserr_t              oserr;

    oserr = __ReadNode(device, &node);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = PmDescribe(device->State, device->DeviceId, chip, &node);
    DeviceFirmwareNodeDestroy(&node);
    return oserr;
}

static oserr_t
__Pm2711Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    return __PmDescribe(device, PmChipBcm2711);
}

static oserr_t
__Pm2712Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    return __PmDescribe(device, PmChipBcm2712);
}

static oserr_t
__PmSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    PmBlock_t*             block = device->State;
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = __ReadResources(device, &resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (block->PmRange >= resources.Count ||
        (block->Chip == PmChipBcm2711 && block->BridgeRange >= resources.Count)) {
        ERROR("BRCM-SOC %u: the pm block has %u register windows, its reg-names name more",
              device->DeviceId, resources.Count);
        return OS_ENOTSUPPORTED;
    }

    // Check the windows before DeviceIoAcquire maps them so a short window is
    // never acquired. Mapping reads nothing. Only the ranges the block uses
    // are mapped, not "asb".
    device->Ranges[0] = resources.Registers[block->PmRange];
    device->RangeCount = 1;
    if (block->Chip == PmChipBcm2711) {
        device->Ranges[1] = resources.Registers[block->BridgeRange];
        device->RangeCount = 2;
    }

    oserr = PmAttach(block, &device->Ranges[0], block->Chip == PmChipBcm2711 ? &device->Ranges[1] : NULL);
    if (oserr != OS_EOK) {
        device->RangeCount = 0;
        return oserr;
    }
    return OS_EOK;
}

static oserr_t
__PmCheck(
    _In_ PlatformControllerDevice_t* device)
{
    PmBlock_t* block = device->State;

    NOTICE("BRCM-SOC %u: serving the pm block of the %s (V3D power domain %u and reset %u)",
           device->DeviceId, block->Chip == PmChipBcm2711 ? "BCM2711" : "BCM2712",
           PM_DOMAIN_GRAFX_V3D, PM_RESET_V3D);
    return OS_EOK;
}

static oserr_t
__PmRestore(
    _In_ PlatformControllerDevice_t* device)
{
    PmBlock_t* block = device->State;

    // deviced asserts reset 0 before it lets the controller go, which powers
    // the GPU off. Nothing is written back here.
    block->Pm = NULL;
    block->Bridge = NULL;
    return OS_EOK;
}

// The reset request of reset.gr: reset 0, the V3D reset.
static oserr_t
__PmResetSet(
    _In_ void*    state,
    _In_ uint32_t line,
    _In_ bool     asserted)
{
    return PmResetSet(state, line, asserted ? 1 : 0);
}

static const PlatformResetOperations_t g_pmResetOperations = {
    PLATFORM_RESET_PROTOCOL,
    .Set = __PmResetSet
};

// The request of power_domain.gr: domain 1, the V3D power domain.
static oserr_t
__PmDomainSetEnabled(
    _In_ void*    state,
    _In_ uint32_t domain,
    _In_ bool     enabled)
{
    return PmDomainSetEnabled(state, domain, enabled ? 1 : 0);
}

static const PlatformPowerDomainOperations_t g_pmPowerDomainOperations = {
    PLATFORM_POWER_DOMAIN_PROTOCOL,
    .SetEnabled = __PmDomainSetEnabled
};

static const PlatformControllerBlockType_t g_blockTypes[] = {
    {
        .Kind = __BrcmSocBlockGpio,
        .Compatible = "brcm,brcmstb-gpio",
        .StateSize = sizeof(GioBlock_t),
        .Operations = {
            .Describe = __GpioDescribe,
            .SelectRanges = __GpioSelectRanges,
            .Check = __GpioCheck,
            .Restore = __GpioRestore
        },
        .Gpio = &g_gpioOperations
    },
    {
        .Kind = __BrcmSocBlockDvp,
        .Compatible = "brcm,brcm2711-dvp",
        .StateSize = sizeof(DvpBlock_t),
        .Operations = {
            .Describe = __DvpDescribe,
            .SelectRanges = __DvpSelectRanges,
            .Check = __DvpCheck,
            .Restore = __DvpRestore
        },
        .Clock = &g_dvpClockOperations,
        .Reset = &g_dvpResetOperations
    },
    {
        .Kind = __BrcmSocBlockPm,
        .Compatible = "brcm,bcm2711-pm",
        .StateSize = sizeof(PmBlock_t),
        .Operations = {
            .Describe = __Pm2711Describe,
            .SelectRanges = __PmSelectRanges,
            .Check = __PmCheck,
            .Restore = __PmRestore
        },
        .Reset = &g_pmResetOperations,
        .PowerDomain = &g_pmPowerDomainOperations
    },
    {
        .Kind = __BrcmSocBlockPm,
        .Compatible = "brcm,bcm2712-pm",
        .StateSize = sizeof(PmBlock_t),
        .Operations = {
            .Describe = __Pm2712Describe,
            .SelectRanges = __PmSelectRanges,
            .Check = __PmCheck,
            .Restore = __PmRestore
        },
        .Reset = &g_pmResetOperations,
        .PowerDomain = &g_pmPowerDomainOperations
    }
};

static const PlatformControllerModule_t g_module = {
    .LogTag = "BRCM-SOC",
    .Types = g_blockTypes,
    .TypeCount = sizeof(g_blockTypes) / sizeof(g_blockTypes[0]),
    .Description = PlatformControllerDescriptionPlatform
};

PLATFORM_CONTROLLER_MODULE(g_module)
