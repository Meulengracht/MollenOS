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
 * RP1 device list: RP1-specific block discovery and hooks on top of the
 * shared platform controller host (modules/platform/common/controller-host.c).
 *
 * deviced registers each RP1 block as a device of its own. The driver reads
 * the node of the device and picks the kind of block by its compatible
 * (g_blockTypes). A node whose compatible names no known kind is refused.
 * Today the only kind is the clock block, "raspberrypi,rp1-clocks".
 *
 * The shared host manages the device list, the two-lock serving boundary,
 * setup and teardown order, protocol registration, and controller enable or
 * disable calls. There is no DeviceStart because a clock block does no DMA.
 */

#include <controller-host.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <string.h>

#include <ctt_clock_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_pins_service_server.h>

#include "device.h"
#include "registers.h"

/**
 * @brief The kinds of RP1 block the driver serves, as indexes into
 * g_blockTypes.
 */
enum __Rp1BlockKind {
    __Rp1BlockClocks,
    __Rp1BlockGpio,
    __Rp1BlockKindCount
};

struct __Rp1State;

/**
 * @brief What differs between the kinds of RP1 block.
 * Compatible selects the kind. ControllerKinds and Protocol are assigned on
 * the host device record once matched.
 */
struct __Rp1BlockType {
    enum __Rp1BlockKind Kind;
    const char*         Compatible;
    uint32_t            ControllerKinds;
    gracht_protocol_t*  Protocols[2];
    uint32_t            ProtocolCount;
    oserr_t           (*Describe)(PlatformControllerDevice_t* device, struct __Rp1State* state, const DeviceFirmwareNode_t* node);
    oserr_t           (*SelectRanges)(PlatformControllerDevice_t* device, struct __Rp1State* state, const struct DeviceResources* resources);
    void              (*Check)(PlatformControllerDevice_t* device, struct __Rp1State* state);
    oserr_t           (*Restore)(struct __Rp1State* state);
};

/**
 * @brief Per-device state stored in PlatformControllerDevice_t.State.
 * Type is NULL until the firmware node matches a known block kind.
 */
struct __Rp1State {
    const struct __Rp1BlockType* Type;
    union {
        Rp1ClockBlock_t Clocks;
        Rp1GpioBlock_t  Gpio;
    } Block;
};

static PlatformControllerHost_t g_host;

/////////////////////////////////////////////////////////////////////////////
// The clock block.

static oserr_t
__ClocksDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __Rp1State*          state,
    _In_ const DeviceFirmwareNode_t* node)
{
    Rp1ClocksInitialize(&state->Block.Clocks, device->DeviceId);
    return Rp1ClocksDescribe(&state->Block.Clocks, node);
}

static oserr_t
__ClocksSelectRanges(
    _In_ PlatformControllerDevice_t*   device,
    _In_ struct __Rp1State*            state,
    _In_ const struct DeviceResources* resources)
{
    oserr_t oserr;

    if (resources->Count < 1) {
        ERROR("RP1 %u: the clock block has no register range", device->DeviceId);
        return OS_ENOTSUPPORTED;
    }

    oserr = Rp1ClocksCheckRange(&state->Block.Clocks, &resources->Registers[0]);
    if (oserr != OS_EOK) {
        return oserr;
    }

    device->Ranges[0] = resources->Registers[0];
    device->RangeCount = 1;
    return OS_EOK;
}

static void
__ClocksCheck(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __Rp1State*          state)
{
    Rp1ClocksCheck(&state->Block.Clocks, &device->Ranges[0]);
    NOTICE("RP1 %u: serving the clock block, %u of %u clocks can be used",
           device->DeviceId, Rp1ClocksReadyCount(&state->Block.Clocks), RP1_CLOCK_ROWS);
}

static oserr_t
__ClocksRestore(
    _In_ struct __Rp1State* state)
{
    return Rp1ClocksRestoreAll(&state->Block.Clocks);
}

static oserr_t
__GpioDescribe(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __Rp1State*          state,
    _In_ const DeviceFirmwareNode_t* node)
{
    (void)node;
    Rp1GpioInitialize(&state->Block.Gpio, device->DeviceId);
    return OS_EOK;
}

static oserr_t
__GpioSelectRanges(
    _In_ PlatformControllerDevice_t*   device,
    _In_ struct __Rp1State*            state,
    _In_ const struct DeviceResources* resources)
{
    oserr_t oserr;

    oserr = Rp1GpioCheckRanges(&state->Block.Gpio, resources);
    if (oserr != OS_EOK) {
        return oserr;
    }

    for (uint32_t i = 0; i < RP1_GPIO_RANGE_COUNT; i++) {
        device->Ranges[i] = resources->Registers[i];
    }
    device->RangeCount = RP1_GPIO_RANGE_COUNT;
    return OS_EOK;
}

static void
__GpioCheck(
    _In_ PlatformControllerDevice_t* device,
    _In_ struct __Rp1State*          state)
{
    Rp1GpioAttach(
        &state->Block.Gpio,
        &device->Ranges[RP1_GPIO_CONTROL_RANGE],
        &device->Ranges[RP1_GPIO_RIO_RANGE],
        &device->Ranges[RP1_GPIO_PADS_RANGE]
    );
    NOTICE("RP1 %u: serving the GPIO and pin block (%u lines)", device->DeviceId, RP1_GPIO_COUNT);
}

static oserr_t
__GpioRestore(
    _In_ struct __Rp1State* state)
{
    return Rp1GpioRestoreAll(&state->Block.Gpio);
}

static const struct __Rp1BlockType g_blockTypes[__Rp1BlockKindCount] = {
    [__Rp1BlockClocks] = {
        .Kind = __Rp1BlockClocks,
        .Compatible = "raspberrypi,rp1-clocks",
        .ControllerKinds = DEVICE_CONTROLLER_CLOCK,
        .Protocols = { &ctt_clock_server_protocol },
        .ProtocolCount = 1,
        .Describe = __ClocksDescribe,
        .SelectRanges = __ClocksSelectRanges,
        .Check = __ClocksCheck,
        .Restore = __ClocksRestore
    },
    [__Rp1BlockGpio] = {
        .Kind = __Rp1BlockGpio,
        .Compatible = "raspberrypi,rp1-gpio",
        .ControllerKinds = DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS,
        .Protocols = { &ctt_gpio_server_protocol, &ctt_pins_server_protocol },
        .ProtocolCount = 2,
        .Describe = __GpioDescribe,
        .SelectRanges = __GpioSelectRanges,
        .Check = __GpioCheck,
        .Restore = __GpioRestore
    }
};

/////////////////////////////////////////////////////////////////////////////
// Host callbacks.

// Finds the kind of block by the "compatible" list of the node. The first
// entry of the list that names a known kind decides.
static oserr_t
__FindBlockType(
    _In_  uuid_t                        deviceId,
    _In_  const DeviceFirmwareNode_t*   node,
    _Out_ const struct __Rp1BlockType** typeOut)
{
    const char* list;
    uint32_t    length;
    uint32_t    offset = 0;

    list = (const char*)DeviceFirmwareNodeProperty(node, "compatible", &length);
    if (list == NULL || length == 0 || list[length - 1] != '\0') {
        ERROR("RP1 %u: the firmware node has no readable compatible list", deviceId);
        return OS_ENOTSUPPORTED;
    }

    while (offset < length) {
        const char* entry = list + offset;

        for (uint32_t i = 0; i < __Rp1BlockKindCount; i++) {
            if (strcmp(entry, g_blockTypes[i].Compatible) == 0) {
                *typeOut = &g_blockTypes[i];
                return OS_EOK;
            }
        }
        offset += (uint32_t)strlen(entry) + 1;
    }

    ERROR("RP1 %u: the device is no RP1 block this driver knows (first compatible %s)", deviceId, list);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__Rp1Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ void*                       context)
{
    struct __Rp1State*           state = device->State;
    const struct __Rp1BlockType* type;
    DeviceFirmwareNode_t         node;
    oserr_t                      oserr;

    (void)context;

    oserr = DeviceFirmwareNodeRead(device->DeviceId, &node);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: reading the firmware node failed: %u", device->DeviceId, oserr);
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
        ERROR("RP1 %u: the firmware node of the %s block cannot be used: %u",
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
__Rp1SelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    struct __Rp1State*     state = device->State;
    struct DeviceResources resources;
    oserr_t                oserr;

    oserr = DeviceGetResources(device->DeviceId, &resources);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: reading the device resources failed: %u", device->DeviceId, oserr);
        return oserr;
    }

    // Every block of the driver lives inside RP1, so its parent must be the
    // RP1 PCI device. The register offsets of clocks.c are only right there.
    if (resources.ParentPci.VendorId != RP1_PCI_VENDOR_ID || resources.ParentPci.ProductId != RP1_PCI_DEVICE_ID) {
        ERROR("RP1 %u: the parent PCI device is %04x:%04x, the driver needs RP1 (%04x:%04x)",
              device->DeviceId, resources.ParentPci.VendorId, resources.ParentPci.ProductId,
              RP1_PCI_VENDOR_ID, RP1_PCI_DEVICE_ID);
        return OS_ENOTSUPPORTED;
    }

    // The ranges are checked before any is mapped so a short one is never acquired.
    return state->Type->SelectRanges(device, state, &resources);
}

static void
__Rp1PostAcquire(
    _In_ PlatformControllerDevice_t* device)
{
    struct __Rp1State* state = device->State;

    // Reads registers only. A failed check refuses parts of the block and
    // is logged; the block still serves the rest.
    state->Type->Check(device, state);
}

static oserr_t
__Rp1Restore(
    _In_ PlatformControllerDevice_t* device)
{
    struct __Rp1State* state = device->State;
    oserr_t            oserr;

    // The registers are put back while still mapped. A block whose node was
    // never matched has changed nothing.
    if (state->Type == NULL) {
        return OS_EOK;
    }

    oserr = state->Type->Restore(state);
    if (oserr != OS_EOK) {
        ERROR("RP1 %u: putting the registers back failed: %u", device->DeviceId, oserr);
        return oserr;
    }
    return OS_EOK;
}

static const PlatformControllerOperations_t g_rp1Operations = {
    .Describe = __Rp1Describe,
    .SelectRanges = __Rp1SelectRanges,
    .PostAcquire = __Rp1PostAcquire,
    .Restore = __Rp1Restore,
    .OnStarted = NULL
};

/////////////////////////////////////////////////////////////////////////////
// Entry points for main.c and service.c.

void
Rp1DeviceInitialize(void)
{
    PlatformControllerHostInitialize(
        &g_host,
        "RP1",
        sizeof(struct __Rp1State),
        0,
        NULL,
        &g_rp1Operations);
}

void
Rp1DeviceRegister(
    _In_ uuid_t deviceId)
{
    PlatformControllerRegister(&g_host, deviceId, NULL);
}

oserr_t
Rp1DeviceUnregister(
    _In_ uuid_t deviceId)
{
    return PlatformControllerUnregister(&g_host, deviceId);
}

void
Rp1DeviceReleaseAll(void)
{
    PlatformControllerReleaseAll(&g_host);
}

Rp1ClockBlock_t*
Rp1DeviceLockClocks(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;
    struct __Rp1State*          state;

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return NULL;
    }

    state = device->State;
    if (state->Type == NULL || state->Type->Kind != __Rp1BlockClocks) {
        return NULL;
    }
    return &state->Block.Clocks;
}

Rp1GpioBlock_t*
Rp1DeviceLockGpio(
    _In_ uuid_t deviceId)
{
    PlatformControllerDevice_t* device;
    struct __Rp1State*          state;

    device = PlatformControllerLockServing(&g_host, deviceId);
    if (device == NULL) {
        return NULL;
    }

    state = device->State;
    if (state->Type == NULL || state->Type->Kind != __Rp1BlockGpio) {
        return NULL;
    }
    return &state->Block.Gpio;
}

void
Rp1DeviceUnlock(void)
{
    PlatformControllerUnlock(&g_host);
}
