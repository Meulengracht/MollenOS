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
 * Broadcom SoC device list: block discovery and hooks on top of the shared
 * platform controller host (modules/platform/common/controller-host.c).
 *
 * deviced registers each block of the SoC as a device of its own. The driver
 * reads the node of the device and picks the kind of block by its compatible
 * (g_blockTypes). A node whose compatible names no known kind is refused.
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

#include <controller-host.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <string.h>

#include <ctt_clock_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_power_domain_service_server.h>
#include <ctt_reset_service_server.h>

#include "device.h"

/**
 * @brief The kinds of block the driver serves, as indexes into g_blockTypes.
 */
enum __BrcmSocBlockKind {
    __BrcmSocBlockGpio,
    __BrcmSocBlockDvp,
    __BrcmSocBlockPm2711,
    __BrcmSocBlockPm2712,
    __BrcmSocBlockKindCount
};

struct __BrcmSocState;

/**
 * @brief What differs between the kinds of block.
 * Compatible selects the kind. ControllerKinds and Protocols are assigned on
 * the host device record once matched. Check may narrow ControllerKinds.
 */
struct __BrcmSocBlockType {
    enum __BrcmSocBlockKind Kind;
    const char*             Compatible;
    uint32_t                ControllerKinds;
    gracht_protocol_t*      Protocols[2];
    uint32_t                ProtocolCount;
    oserr_t               (*Describe)(PlatformControllerDevice_t* device, struct __BrcmSocState* state, const DeviceFirmwareNode_t* node);
    oserr_t               (*SelectRanges)(PlatformControllerDevice_t* device, struct __BrcmSocState* state, const struct DeviceResources* resources);
    void                  (*Check)(PlatformControllerDevice_t* device, struct __BrcmSocState* state);
    oserr_t               (*Restore)(struct __BrcmSocState* state);
};

/**
 * @brief Per-device state stored in PlatformControllerDevice_t.State.
 * Type is NULL until the firmware node matches a known block kind.
 */
struct __BrcmSocState {
    const struct __BrcmSocBlockType* Type;
    union {
        GioBlock_t Gpio;
        DvpBlock_t Dvp;
        PmBlock_t  Pm;
    } Block;
};

static PlatformControllerHost_t g_host;

/////////////////////////////////////////////////////////////////////////////
// The GPIO blocks.

static oserr_t
__GpioDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state,
    _In_ const DeviceFirmwareNode_t* node)
{
    state->Block.Gpio.DeviceId = device->DeviceId;
    return GioDescribe(&state->Block.Gpio, node);
}

static oserr_t
__GpioSelectRanges(
    _In_ PlatformControllerDevice_t*   device,
    _In_ struct __BrcmSocState*        state,
    _In_ const struct DeviceResources* resources)
{
    oserr_t oserr;

    if (resources->Count < 1) {
        ERROR("BRCM-SOC %u: the GPIO block has no register window", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    // Check the window before DeviceIoAcquire maps it so a short window is
    // never acquired.
    device->Ranges[0] = resources->Registers[0];
    oserr = GioAttach(&state->Block.Gpio, &device->Ranges[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->RangeCount = 1;
    return OS_EOK;
}

static void
__GpioCheck(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state)
{
    NOTICE("BRCM-SOC %u: serving %u banks of GPIO lines", device->DeviceId, state->Block.Gpio.BankCount);
}

static oserr_t
__GpioRestore(
    _In_ struct __BrcmSocState* state)
{
    // Lines keep the levels deviced set. Nothing is written back.
    state->Block.Gpio.Registers = NULL;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The HDMI dvp blocks.

static oserr_t
__DvpDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state,
    _In_ const DeviceFirmwareNode_t* node)
{
    (void)node;
    DvpInitialize(&state->Block.Dvp, device->DeviceId);
    return OS_EOK;
}

static oserr_t
__DvpSelectRanges(
    _In_ PlatformControllerDevice_t*   device,
    _In_ struct __BrcmSocState*        state,
    _In_ const struct DeviceResources* resources)
{
    oserr_t oserr;

    if (resources->Count < 1) {
        ERROR("BRCM-SOC %u: the dvp block has no register window", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    // Check the window before DeviceIoAcquire maps it so a short window is
    // never acquired. Mapping reads nothing.
    device->Ranges[0] = resources->Registers[0];
    oserr = DvpAttach(&state->Block.Dvp, &device->Ranges[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->RangeCount = 1;
    return OS_EOK;
}

static void
__DvpCheck(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state)
{
    // Asks deviced for the rate of the parent clock. Reads no register.
    DvpReadParent(&state->Block.Dvp);
    if (state->Block.Dvp.Parent != DvpParentRunning) {
        device->ControllerKinds = DEVICE_CONTROLLER_RESET;
        NOTICE("BRCM-SOC %u: serving the dvp block (%u reset lines, no clock gates)",
               device->DeviceId, DVP_RESET_COUNT);
        return;
    }

    NOTICE("BRCM-SOC %u: serving the dvp block (%u reset lines, %u clock gates at %llu Hz)",
           device->DeviceId, DVP_RESET_COUNT, DVP_CLOCK_COUNT,
           (unsigned long long)state->Block.Dvp.ParentRate);
}

static oserr_t
__DvpRestore(
    _In_ struct __BrcmSocState* state)
{
    // deviced asserts every line and stops every clock it let run before it
    // lets the controller go. Nothing is written back here.
    state->Block.Dvp.Registers = NULL;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The power management (pm) blocks.

static oserr_t
__Pm2711Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state,
    _In_ const DeviceFirmwareNode_t* node)
{
    return PmDescribe(&state->Block.Pm, device->DeviceId, PmChipBcm2711, node);
}

static oserr_t
__Pm2712Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state,
    _In_ const DeviceFirmwareNode_t* node)
{
    return PmDescribe(&state->Block.Pm, device->DeviceId, PmChipBcm2712, node);
}

static oserr_t
__PmSelectRanges(
    _In_ PlatformControllerDevice_t*   device,
    _In_ struct __BrcmSocState*        state,
    _In_ const struct DeviceResources* resources)
{
    PmBlock_t* block = &state->Block.Pm;
    oserr_t    oserr;

    if (block->PmRange >= resources->Count ||
        (block->Chip == PmChipBcm2711 && block->BridgeRange >= resources->Count)) {
        ERROR("BRCM-SOC %u: the pm block has %u register windows, its reg-names name more",
              device->DeviceId, resources->Count);
        return OS_ENOTSUPPORTED;
    }

    // Check the windows before DeviceIoAcquire maps them so a short window is
    // never acquired. Mapping reads nothing. Only the ranges the block uses
    // are mapped, not "asb".
    device->Ranges[0] = resources->Registers[block->PmRange];
    device->RangeCount = 1;
    if (block->Chip == PmChipBcm2711) {
        device->Ranges[1] = resources->Registers[block->BridgeRange];
        device->RangeCount = 2;
    }

    oserr = PmAttach(block, &device->Ranges[0], block->Chip == PmChipBcm2711 ? &device->Ranges[1] : NULL);
    if (oserr != OS_EOK) {
        device->RangeCount = 0;
        return oserr;
    }
    return OS_EOK;
}

static void
__PmCheck(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __BrcmSocState*      state)
{
    NOTICE("BRCM-SOC %u: serving the pm block of the %s (V3D power domain %u and reset %u)",
           device->DeviceId, state->Block.Pm.Chip == PmChipBcm2711 ? "BCM2711" : "BCM2712",
           PM_DOMAIN_GRAFX_V3D, PM_RESET_V3D);
}

static oserr_t
__PmRestore(
    _In_ struct __BrcmSocState* state)
{
    // deviced asserts reset 0 before it lets the controller go, which powers
    // the GPU off. Nothing is written back here.
    state->Block.Pm.Pm = NULL;
    state->Block.Pm.Bridge = NULL;
    return OS_EOK;
}

static const struct __BrcmSocBlockType g_blockTypes[__BrcmSocBlockKindCount] = {
    [__BrcmSocBlockGpio] = {
        .Kind = __BrcmSocBlockGpio,
        .Compatible = "brcm,brcmstb-gpio",
        .ControllerKinds = DEVICE_CONTROLLER_GPIO,
        .Protocols = { &ctt_gpio_server_protocol },
        .ProtocolCount = 1,
        .Describe = __GpioDescribe,
        .SelectRanges = __GpioSelectRanges,
        .Check = __GpioCheck,
        .Restore = __GpioRestore
    },
    [__BrcmSocBlockDvp] = {
        .Kind = __BrcmSocBlockDvp,
        .Compatible = "brcm,brcm2711-dvp",
        .ControllerKinds = DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK,
        .Protocols = { &ctt_reset_server_protocol, &ctt_clock_server_protocol },
        .ProtocolCount = 2,
        .Describe = __DvpDescribe,
        .SelectRanges = __DvpSelectRanges,
        .Check = __DvpCheck,
        .Restore = __DvpRestore
    },
    [__BrcmSocBlockPm2711] = {
        .Kind = __BrcmSocBlockPm2711,
        .Compatible = "brcm,bcm2711-pm",
        .ControllerKinds = DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET,
        .Protocols = { &ctt_power_domain_server_protocol, &ctt_reset_server_protocol },
        .ProtocolCount = 2,
        .Describe = __Pm2711Describe,
        .SelectRanges = __PmSelectRanges,
        .Check = __PmCheck,
        .Restore = __PmRestore
    },
    [__BrcmSocBlockPm2712] = {
        .Kind = __BrcmSocBlockPm2712,
        .Compatible = "brcm,bcm2712-pm",
        .ControllerKinds = DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET,
        .Protocols = { &ctt_power_domain_server_protocol, &ctt_reset_server_protocol },
        .ProtocolCount = 2,
        .Describe = __Pm2712Describe,
        .SelectRanges = __PmSelectRanges,
        .Check = __PmCheck,
        .Restore = __PmRestore
    }
};

/////////////////////////////////////////////////////////////////////////////
// Host callbacks.

// Finds the kind of block by the "compatible" list of the node. The first
// entry of the list that names a known kind decides.
static oserr_t
__FindBlockType(
    _In_  uuid_t                            deviceId,
    _In_  const DeviceFirmwareNode_t*       node,
    _Out_ const struct __BrcmSocBlockType** typeOut)
{
    const char* list;
    uint32_t    length;
    uint32_t    offset = 0;

    list = (const char*)DeviceFirmwareNodeProperty(node, "compatible", &length);
    if (list == NULL || length == 0 || list[length - 1] != '\0') {
        ERROR("BRCM-SOC %u: the firmware node has no readable compatible list", deviceId);
        return OS_ENOTSUPPORTED;
    }

    while (offset < length) {
        const char* entry = list + offset;

        for (uint32_t i = 0; i < __BrcmSocBlockKindCount; i++) {
            if (strcmp(entry, g_blockTypes[i].Compatible) == 0) {
                *typeOut = &g_blockTypes[i];
                return OS_EOK;
            }
        }
        offset += (uint32_t)strlen(entry) + 1;
    }

    ERROR("BRCM-SOC %u: the device is no SoC block this driver knows (first compatible %s)", deviceId, list);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__BrcmSocDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ void*                       context)
{
    struct __BrcmSocState*           state = device->State;
    const struct __BrcmSocBlockType* type;
    DeviceFirmwareNode_t             node;
    oserr_t                          oserr;

    (void)context;

    oserr = DeviceFirmwareNodeRead(device->DeviceId, &node);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: reading the firmware node failed: %u", device->DeviceId, oserr);
        return oserr;
    }

    oserr = __FindBlockType(device->DeviceId, &node, &type);
    if (oserr != OS_EOK) {
        DeviceFirmwareNodeDestroy(&node);
        return oserr;
    }

    oserr = type->Describe(device, state, &node);
    DeviceFirmwareNodeDestroy(&node);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: the firmware node of the %s block cannot be used: %u",
              device->DeviceId, type->Compatible, oserr);
        return oserr;
    }

    // Teardown runs Restore only once Type is set, and Describe has initialized
    // the state that Restore reads.
    state->Type = type;
    device->ControllerKinds = type->ControllerKinds;
    for (uint32_t i = 0; i < type->ProtocolCount; i++) {
        oserr = PlatformControllerDeviceAddProtocol(device, type->Protocols[i]);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

static oserr_t
__BrcmSocSelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    struct __BrcmSocState* state = device->State;
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = DeviceGetResources(device->DeviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: reading the device resources failed: %u", device->DeviceId, oserr);
        return oserr;
    }

    // The ranges are checked before any is mapped so a short one is never acquired.
    return state->Type->SelectRanges(device, state, &resources);
}

static void
__BrcmSocPostAcquire(
    _In_ PlatformControllerDevice_t* device)
{
    struct __BrcmSocState* state = device->State;

    // Reads no register. A dvp block whose parent clock has no rate serves
    // its reset lines only, and logs why.
    state->Type->Check(device, state);
}

static oserr_t
__BrcmSocRestore(
    _In_ PlatformControllerDevice_t* device)
{
    struct __BrcmSocState* state = device->State;
    oserr_t                oserr;

    // A block whose node was never matched has changed nothing.
    if (state->Type == NULL) {
        return OS_EOK;
    }

    oserr = state->Type->Restore(state);
    if (oserr != OS_EOK) {
        ERROR("BRCM-SOC %u: putting the registers back failed: %u", device->DeviceId, oserr);
        return oserr;
    }
    return OS_EOK;
}

static const PlatformControllerOperations_t g_brcmSocOperations = {
    .Describe = __BrcmSocDescribe,
    .SelectRanges = __BrcmSocSelectRanges,
    .PostAcquire = __BrcmSocPostAcquire,
    .Restore = __BrcmSocRestore,
    .OnStarted = NULL
};

/////////////////////////////////////////////////////////////////////////////
// Entry points for main.c and service.c.

void
BrcmSocDeviceInitialize(void)
{
    PlatformControllerHostInitialize(
        &g_host,
        "BRCM-SOC",
        sizeof(struct __BrcmSocState),
        0,
        NULL,
        &g_brcmSocOperations);
}

void
BrcmSocDeviceRegister(
    _In_ uuid_t deviceId)
{
    PlatformControllerRegister(&g_host, deviceId, NULL);
}

oserr_t
BrcmSocDeviceUnregister(
    _In_ uuid_t deviceId)
{
    return PlatformControllerUnregister(&g_host, deviceId);
}

void
BrcmSocDeviceReleaseAll(void)
{
    PlatformControllerReleaseAll(&g_host);
}

GioBlock_t*
BrcmSocDeviceLockGpio(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;
    struct __BrcmSocState*      state;

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return NULL;
    }

    state = device->State;
    if (state->Type == NULL || state->Type->Kind != __BrcmSocBlockGpio) {
        return NULL;
    }
    return &state->Block.Gpio;
}

DvpBlock_t*
BrcmSocDeviceLockDvp(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;
    struct __BrcmSocState*      state;

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return NULL;
    }

    state = device->State;
    if (state->Type == NULL || state->Type->Kind != __BrcmSocBlockDvp) {
        return NULL;
    }
    return &state->Block.Dvp;
}

PmBlock_t*
BrcmSocDeviceLockPm(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;
    struct __BrcmSocState*      state;

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return NULL;
    }

    state = device->State;
    if (state->Type == NULL ||
        (state->Type->Kind != __BrcmSocBlockPm2711 && state->Type->Kind != __BrcmSocBlockPm2712)) {
        return NULL;
    }
    return &state->Block.Pm;
}

BrcmSocResetBlock_t
BrcmSocDeviceLockReset(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;
    struct __BrcmSocState*      state;
    BrcmSocResetBlock_t         block = { .Dvp = NULL, .Pm = NULL };

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return block;
    }

    state = device->State;
    if (state->Type == NULL) {
        return block;
    }

    if (state->Type->Kind == __BrcmSocBlockDvp) {
        block.Dvp = &state->Block.Dvp;
    } else if (state->Type->Kind == __BrcmSocBlockPm2711 || state->Type->Kind == __BrcmSocBlockPm2712) {
        block.Pm = &state->Block.Pm;
    }
    return block;
}

void
BrcmSocDeviceUnlock(void)
{
    PlatformControllerUnlock(&g_host);
}
