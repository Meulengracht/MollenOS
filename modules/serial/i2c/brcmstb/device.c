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
 * Broadcom BSC I2C module: binds the DDC controllers of the Raspberry Pi 4
 * and 5 and runs transfers on them (stage 1b of
 * docs/display-modes-hotplug-design.md).
 *
 * This file is the block table and its setup hooks for the shared controller
 * host of the platform drivers (librt/libddk/platform/include/ddk/platform/controller-host.h),
 * which supplies the module entry points, the device list, the setup and
 * teardown order and one lock for each device.
 *
 * Setup touches no register. The host prepares the device, maps its ranges
 * and tells deviced that the device works as an I2C controller. The first
 * transfer then sets the controller up (engine.c). The order matters: the
 * display module will wait for this driver, so an access that stops the driver
 * must not be on the way to that call.
 *
 * The shared I2C library (modules/serial/i2c/common) answers the I2C contract
 * (contracts/i2c.gr) and lets one transfer at a time through to a controller.
 */

#include <ddk/platform/controller-module.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware_node.h>
#include <ddk/devices/resources.h>
#include <os/syslog.h>
#include <errno.h>
#include <ddk/i2c/i2c-controller.h>
#include <os/usched/usched.h>

#include "device.h"

// Levels below the device's own node to read. The driver needs none, but only
// a description with a depth holds the name of the node.
#define __NODE_DEPTH 1U

// How long a stop waits for the calls that the library still has. The host has
// waited for the running transfer before, so they only have to leave.
#define __REMOVE_LIMIT_US 2000000U

/**
 * @brief What the driver keeps for one device. RegistersIndex and AutoIndex
 * are the places of the two ranges in the node's "reg". AutoIndex is only
 * used on the BCM2711. Contract is the controller's record in the I2C library.
 */
typedef struct __BscDevice {
    BscEngine_t     Engine;
    uint32_t        RegistersIndex;
    uint32_t        AutoIndex;
    I2CController_t Contract;
} __BscDevice_t;

// Finds a range by its name in "reg-names".
static oserr_t
__FindRange(
    _In_  uuid_t                      deviceId,
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ uint32_t*                   indexOut)
{
    uint32_t count;
    oserr_t  status;

    status = DeviceFirmwareNodeStringIndex(node, "reg-names", name, indexOut, &count);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c %u: the node has no register range named %s: %u", deviceId, name, status);
    }
    return status;
}

// Takes the bus speed and the places of the ranges from the node.
static oserr_t
__DescribeNode(
    _In_ PlatformControllerDevice_t*     device,
    _In_ enum BscChip                    chip,
    _In_ const DeviceFirmwareTreeNode_t* node)
{
    __BscDevice_t* state = device->State;
    uint32_t       busHz;
    oserr_t        status;

    // Linux takes 375000 Hz for a node without a speed. That is above the
    // 100 kHz of a DDC bus, so such a node is refused here. Every tree of the
    // Raspberry Pi 4 and 5 gives 97500.
    status = DeviceFirmwareNodeU32(&node->Node, "clock-frequency", &busHz);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c: %s: the node has no usable clock-frequency: %u", node->Name, status);
        return status;
    }

    status = BscEngineInitialize(&state->Engine, node->Name, chip, busHz);
    if (status != OS_EOK) {
        return status;
    }

    // The BCM2712 has one range and no "reg-names".
    if (chip == BSC_CHIP_BCM2712) {
        state->RegistersIndex = 0;
        return OS_EOK;
    }

    status = __FindRange(device->DeviceId, &node->Node, "bsc", &state->RegistersIndex);
    if (status != OS_EOK) {
        return status;
    }
    return __FindRange(device->DeviceId, &node->Node, "auto-i2c", &state->AutoIndex);
}

static oserr_t
__Describe(
    _In_ PlatformControllerDevice_t* device,
    _In_ enum BscChip                chip)
{
    DeviceFirmwareTree_t     tree;
    DeviceFirmwareTreeNode_t node;
    oserr_t                  status;

    status = DeviceFirmwareTreeRead(device->DeviceId, __NODE_DEPTH, &tree);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c %u: reading the firmware node failed: %u", device->DeviceId, status);
        return status;
    }

    status = DeviceFirmwareTreeNodeAt(&tree, 0, &node);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c %u: the description has no node: %u", device->DeviceId, status);
    } else {
        status = __DescribeNode(device, chip, &node);
    }
    DeviceFirmwareTreeDestroy(&tree);
    return status;
}

static oserr_t
__DescribeBcm2711(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    return __Describe(device, BSC_CHIP_BCM2711);
}

static oserr_t
__DescribeBcm2712(
    _In_ PlatformControllerDevice_t* device,
    _In_ const void*                 context)
{
    (void)context;
    return __Describe(device, BSC_CHIP_BCM2712);
}

// Copies the ranges for the host, which maps them. They are checked first, so
// a short range is never mapped.
static oserr_t
__SelectRanges(
    _In_ PlatformControllerDevice_t* device)
{
    __BscDevice_t*         state = device->State;
    struct DeviceResources resources;
    uint32_t               count = 1;
    oserr_t                status;

    status = DeviceGetResources(device->DeviceId, &resources);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c: %s: reading the device resources failed: %u", state->Engine.Name, status);
        return status;
    }

    if (state->RegistersIndex >= resources.Count ||
        (state->Engine.Chip == BSC_CHIP_BCM2711 && state->AutoIndex >= resources.Count)) {
        ERROR("brcmstb-i2c: %s: the device has %u register ranges, its node names more",
              state->Engine.Name, resources.Count);
        return OS_ENOTSUPPORTED;
    }

    device->Ranges[0] = resources.Registers[state->RegistersIndex];
    if (state->Engine.Chip == BSC_CHIP_BCM2711) {
        device->Ranges[1] = resources.Registers[state->AutoIndex];
        count = 2;
    }

    status = BscEngineAttach(&state->Engine, &device->Ranges[0], count == 2 ? &device->Ranges[1] : NULL);
    if (status != OS_EOK) {
        return status;
    }
    device->RangeCount = count;
    return OS_EOK;
}

oserr_t
BscDeviceTransfer(
    _In_    uuid_t         deviceId,
    _InOut_ BscTransfer_t* transfer)
{
    PlatformControllerDevice_t* device;
    __BscDevice_t*              state;
    oserr_t                     status;

    transfer->Result = BSC_RESULT_SUCCESS;
    transfer->Completed = 0;

    // The lock of the device keeps a second transfer and the teardown out
    // until this one has ended.
    device = PlatformControllerModuleLock(deviceId);
    if (device == NULL) {
        return OS_ENOENT;
    }

    state = device->State;
    status = BscEngineTransfer(&state->Engine, transfer);
    PlatformControllerModuleUnlock(device);
    return status;
}

// Turns the end of a message into the status of the contract. The hardware has
// one NACK bit for the address and for a written byte. The address goes out
// with the first step of a message, so a NACK there counts as one on the
// address, and a refused byte in that step looks the same. A later step of a
// write sends only bytes. A later step of a read sends nothing a device could
// refuse, so a NACK there is an error of the bus.
static enum ctt_i2c_status
__ToContractStatus(
    _In_ enum BscResult      result,
    _In_ const BscMessage_t* message)
{
    switch (result) {
        case BSC_RESULT_SUCCESS: return CTT_I2C_STATUS_SUCCESS;
        case BSC_RESULT_TIMEOUT:
        case BSC_RESULT_BUSY:
            return CTT_I2C_STATUS_TIMEOUT;
        case BSC_RESULT_NACK:
            if (message->Moved == 0) {
                return CTT_I2C_STATUS_ADDRESS_NACK;
            }
            return message->Direction == BSC_WRITE ? CTT_I2C_STATUS_DATA_NACK : CTT_I2C_STATUS_BUS_ERROR;
        default: return CTT_I2C_STATUS_BUS_ERROR;
    }
}

// Gives the bytes a message moved, by the rules of I2CMessage_t: a write that
// did not go through counts only when the device refused a byte of it.
static uint32_t
__CountMessage(
    _In_ const BscMessage_t* message,
    _In_ enum ctt_i2c_status status)
{
    if (message->Direction == BSC_READ || message->Moved == message->Length || status == CTT_I2C_STATUS_DATA_NACK) {
        return message->Moved;
    }
    return 0;
}

// Runs a transfer for the I2C library.
static oserr_t
__Transfer(
    _In_    void*          context,
    _InOut_ I2CTransfer_t* transfer)
{
    PlatformControllerDevice_t* device = context;
    BscMessage_t                messages[CTT_I2C_LIMIT_MESSAGES] = { 0 };
    BscTransfer_t               engineTransfer = { .Messages = messages, .Count = transfer->Count };
    uint32_t                    i;
    oserr_t                     status;

    for (i = 0; i < transfer->Count; i++) {
        messages[i].Address = transfer->Messages[i].Address;
        messages[i].Direction = transfer->Messages[i].Direction == CTT_I2C_DIRECTION_READ ? BSC_READ : BSC_WRITE;
        messages[i].Source = transfer->Messages[i].Source;
        messages[i].Target = transfer->Messages[i].Target;
        messages[i].Length = transfer->Messages[i].Length;
    }

    status = BscDeviceTransfer(device->DeviceId, &engineTransfer);
    transfer->Completed = engineTransfer.Completed;
    if (engineTransfer.Completed < transfer->Count) {
        transfer->Status = __ToContractStatus(engineTransfer.Result, &messages[engineTransfer.Completed]);
    }
    for (i = 0; i < transfer->Count; i++) {
        transfer->Messages[i].Moved = __CountMessage(&messages[i], transfer->Status);
    }
    return status;
}

// Gives the device to the I2C library, which then answers calls for it. The
// host has no contract table for I2C, so the controller kind is set here too.
// The host enables the kind after this hook and touches no register, so a
// client that hears of the controller always finds it served.
static oserr_t
__ServeContract(
    _In_ PlatformControllerDevice_t* device)
{
    __BscDevice_t* state = device->State;
    oserr_t        status;

    status = I2CServiceRegister("brcmstb-i2c");
    if (status != OS_EOK) {
        return status;
    }

    device->ControllerKinds = DEVICE_CONTROLLER_I2C;
    I2CControllerAdd(&state->Contract, device->DeviceId, state->Engine.Name, __Transfer, device);
    return OS_EOK;
}

// Takes the device from the I2C library before the host frees its record. No
// register is put back: every step leaves the controller idle with its
// interrupt off, and Linux does not give it back to the automatic reader
// either.
static oserr_t
__StopContract(
    _In_ PlatformControllerDevice_t* device)
{
    __BscDevice_t*  state = device->State;
    struct timespec deadline;
    oserr_t         status;

    if (usched_deadline_after_us(__REMOVE_LIMIT_US, &deadline) != 0) {
        ERROR("brcmstb-i2c: %s: reading the monotonic clock failed (%i)", state->Engine.Name, errno);
        return OS_EUNKNOWN;
    }

    status = I2CControllerRemove(&state->Contract, &deadline);
    if (status != OS_EOK) {
        ERROR("brcmstb-i2c: %s: a call still used the controller after %u ms: %u",
              state->Engine.Name, __REMOVE_LIMIT_US / 1000U, status);
    }
    return status;
}

static const PlatformControllerBlockType_t g_blockTypes[] = {
    {
        .Kind = BSC_CHIP_BCM2711,
        .Compatible = "brcm,bcm2711-hdmi-i2c",
        .StateSize = sizeof(__BscDevice_t),
        .Operations = {
            .Describe = __DescribeBcm2711,
            .SelectRanges = __SelectRanges,
            .Check = __ServeContract,
            .Restore = __StopContract
        }
    },
    {
        .Kind = BSC_CHIP_BCM2712,
        .Compatible = "brcm,brcmstb-i2c",
        .StateSize = sizeof(__BscDevice_t),
        .Operations = {
            .Describe = __DescribeBcm2712,
            .SelectRanges = __SelectRanges,
            .Check = __ServeContract,
            .Restore = __StopContract
        }
    }
};

static const PlatformControllerModule_t g_module = {
    .LogTag = "brcmstb-i2c",
    .Types = g_blockTypes,
    .TypeCount = sizeof(g_blockTypes) / sizeof(g_blockTypes[0]),
    .Description = PlatformControllerDescriptionPlatform
};

PLATFORM_CONTROLLER_MODULE(g_module)
