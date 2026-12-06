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
 * SDHCI engine: setup and teardown of one controller, and the host
 * operations the card layer calls. This file shows the order of setup and
 * teardown. The steps themselves are in capabilities.c, bus.c, dma.c and
 * interrupt.c.
 *
 * Setup runs in two calls so the device is still prepared and quiet when the
 * interrupt is registered: SDHCIControllerPrepare does everything up to the
 * DMA allocations, and SDHCIControllerStart registers the interrupt and lets
 * the device access memory. Teardown walks back through the completed stages
 * in reverse order.
 *
 * Logging: each failure is logged once, where it is detected, with the device
 * ID and the step that failed. Callers propagate the error without logging it
 * again.
 */

#define __TRACE
#include <ddk/utils.h>
#include <stdlib.h>

#include "bus.h"
#include "capabilities.h"
#include "controller.h"
#include "dma.h"
#include "event.h"
#include "interrupt.h"
#include "request.h"
#include "worker.h"

// The host operations. Each one finds the controller through
// SDHost_t.Context and calls the engine function that implements it.

static oserr_t
__HostSubmit(
    _In_ struct SDHost*    host,
    _In_ struct SDRequest* request)
{
    return SDHCIRequestSubmit(host->Context, request);
}

static oserr_t
__HostStop(
    _In_ struct SDHost*    host,
    _In_ struct SDRequest* request)
{
    return SDHCIRequestStop(host->Context, request);
}

static oserr_t
__HostSchedule(
    _In_ struct SDHost* host,
    _In_ struct SDWork* work,
    _In_ uint32_t       delayUs)
{
    return SDHCIWorkSchedule(host->Context, work, delayUs);
}

static oserr_t
__HostCancelWork(
    _In_ struct SDHost* host,
    _In_ struct SDWork* work)
{
    return SDHCIWorkCancel(host->Context, work);
}

static oserr_t
__HostSetBus(
    _In_  struct SDHost*         host,
    _In_  const SDBusSettings_t* settings,
    _Out_ uint32_t*              clockHzOut)
{
    return SDHCIBusSet(host->Context, settings, clockHzOut);
}

static oserr_t
__HostReset(
    _In_ struct SDHost* host)
{
    return SDHCIBusReset(host->Context);
}

static oserr_t
__HostGetCardState(
    _In_  struct SDHost* host,
    _Out_ uint32_t*      stateOut)
{
    return SDHCICardDetectGetState(host->Context, stateOut);
}

static oserr_t
__HostGetDataLines(
    _In_  struct SDHost* host,
    _Out_ uint32_t*      linesOut)
{
    return SDHCIBusGetDataLines(host->Context, linesOut);
}

static oserr_t
__HostSetEventHandler(
    _In_ struct SDHost* host,
    _In_ SDHostEventFn  handler,
    _In_ void*          context)
{
    return SDHCIEventSetHandler(host->Context, handler, context);
}

// The operations published in SDHost_t. Submit and Stop are implemented in
// request.c, SetBus, Reset and GetDataLines in bus.c, Schedule and
// CancelWork in worker.c, GetCardState and SetEventHandler in event.c.
static const SDHostOperations_t g_sdhciHostOperations = {
    .Submit = __HostSubmit,
    .SetBus = __HostSetBus,
    .Stop = __HostStop,
    .Reset = __HostReset,
    .GetCardState = __HostGetCardState,
    .GetDataLines = __HostGetDataLines,
    .Schedule = __HostSchedule,
    .CancelWork = __HostCancelWork,
    .SetEventHandler = __HostSetEventHandler
};

static bool
__VariantComplete(
    _In_ const SDHCIVariant_t* variant)
{
    // A variant with a config register range must say how much of it it
    // uses, so the engine can check the range before the variant reads it.
    if ((variant->Flags & SDHCI_VARIANT_CONFIG_REGISTERS) != 0 && variant->ConfigWindowSize == 0) {
        return false;
    }
    return variant->Name != NULL && variant->RegisterWindowSize >= SDHCI_REGISTER_WINDOW_SIZE &&
        variant->Read8 != NULL && variant->Read16 != NULL &&
        variant->Read32 != NULL && variant->Write8 != NULL && variant->Write16 != NULL &&
        variant->Write32 != NULL && variant->WriteDelayUs != NULL &&
        variant->InterpretCapabilities != NULL && variant->RestoreConfiguration != NULL &&
        variant->ConfigureBus != NULL;
}

static bool
__BoardComplete(
    _In_ const SDHCIBoard_t* board)
{
    // GetInputClock may be NULL: the board then has no other source for the
    // base clock than the capability register.
    return board->Name != NULL && board->SelectRegisters != NULL && board->SetCardPower != NULL &&
        board->DescribeBoard != NULL;
}

static oserr_t
__CreateVariantContext(
    _In_ SDHCIController_t* controller)
{
    // The variant's state starts as zero bytes. A variant without state
    // gets no allocation.
    if (controller->Variant->ContextSize == 0) {
        return OS_EOK;
    }

    controller->VariantContext = calloc(1, controller->Variant->ContextSize);
    if (controller->VariantContext == NULL) {
        ERROR("SDHCI %u: allocating %zu bytes of %s variant state failed",
            controller->Device->Id, controller->Variant->ContextSize, controller->Variant->Name);
        return OS_EOOM;
    }
    return OS_EOK;
}

static oserr_t
__PrepareDevice(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    status = DeviceSetStage(controller->Device->Id, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: DevicePrepare failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages |= SDHCI_STAGE_PREPARED;
    return OS_EOK;
}

static oserr_t
__MapConfigRegisters(
    _In_ SDHCIController_t*            controller,
    _In_ const struct DeviceResources* resources)
{
    size_t  minimumSize = controller->Variant->ConfigWindowSize;
    oserr_t status;

    if ((controller->Variant->Flags & SDHCI_VARIANT_CONFIG_REGISTERS) == 0) {
        return OS_EOK;
    }

    // Board hooks without this one have no second range to give, for example
    // those of a PCI host. Such a variant cannot run there.
    if (controller->Board->SelectConfigRegisters == NULL) {
        ERROR("SDHCI %u: the %s variant needs a config register range and the %s slot has none",
            controller->Device->Id, controller->Variant->Name, controller->Board->Name);
        return OS_ENOTSUPPORTED;
    }
    // The hook logs its own failure (board.h).
    status = controller->Board->SelectConfigRegisters(controller, resources, &controller->ConfigRegisters);
    if (status != OS_EOK) {
        return status;
    }

    if (controller->ConfigRegisters.Type != DeviceIoMemoryBased ||
        controller->ConfigRegisters.Access.Memory.Length < minimumSize) {
        ERROR("SDHCI %u: %s config register window is not a memory window of at least %u bytes (type %u)",
            controller->Device->Id, controller->Board->Name, (uint32_t)minimumSize,
            controller->ConfigRegisters.Type);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoAcquire(&controller->ConfigRegisters);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: mapping the config register window failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages |= SDHCI_STAGE_CONFIG_REGISTERS;
    return OS_EOK;
}

static oserr_t
__MapRegisters(
    _In_ SDHCIController_t* controller)
{
    struct DeviceResources resources;
    size_t                 minimumSize = controller->Variant->RegisterWindowSize;
    oserr_t                status;

    status = DeviceGetResources(controller->Device->Id, &resources);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: reading the device resources failed: %u", controller->Device->Id, status);
        return status;
    }

    status = controller->Board->SelectRegisters(controller, &resources, &controller->Registers);
    if (status != OS_EOK) {
        return status;
    }

    // Every register access goes through the window, so it must hold the
    // whole standard register map, and whatever the variant uses beyond it.
    if (controller->Registers.Type != DeviceIoMemoryBased ||
        controller->Registers.Access.Memory.Length < minimumSize) {
        ERROR("SDHCI %u: %s register window is not a memory window of at least %u bytes (type %u)",
            controller->Device->Id, controller->Board->Name, (uint32_t)minimumSize,
            controller->Registers.Type);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoAcquire(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: mapping the register window failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages |= SDHCI_STAGE_REGISTERS;

    // The variant may read its config range while it interprets the
    // capabilities, so it is mapped together with the host window.
    return __MapConfigRegisters(controller, &resources);
}

static void
__PublishHost(
    _In_ SDHCIController_t* controller)
{
    controller->Host.Operations = &g_sdhciHostOperations;
    controller->Host.DMAContext = controller->Dma.Context;
    controller->Host.ControlBuffer = controller->Dma.ControlBuffer;
    controller->Host.Context = controller;
}

static oserr_t
__ConfigureHost(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // Check the host before touching it. The board hooks set and report the
    // signaling voltage only for a host the engine can run, and before the
    // limits publish it. The board values come after the signaling voltage,
    // because a board hook may report there what the voltage choice found
    // out (SDHCI_BOARD_SIGNAL_SWITCH). The DMA format decides the ADMA2
    // select bits that the reset restore writes to host control 1.
    status = SDHCICapabilitiesRead(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCICapabilitiesCheckHost(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCICapabilitiesSelectSignal(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCICapabilitiesApplyBoardValues(controller);
    if (status != OS_EOK) {
        return status;
    }
    SDHCICapabilitiesSelectDmaFormat(controller);
    status = SDHCICapabilitiesDeriveLimits(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The bus settings start as "everything off", at the voltage the slot's
    // lines power up at. Host control 2 starts as a full reset leaves it, at
    // 3.3 V, and card power on sets the 1.8 V bit for a slot at 1.8 V. The reset
    // then stops whatever firmware left running before any DMA address is
    // installed.
    controller->Bus.Settings.ClockHz = 0;
    controller->Bus.Settings.Width = SDBusWidth1;
    controller->Bus.Settings.Timing = SDBusTimingDefault;
    controller->Bus.Settings.Power = SDBusPowerOff;
    controller->Bus.Settings.Device = SDBusDeviceSd;
    controller->Bus.Settings.Signal = controller->Capabilities.Signal;
    controller->Bus.Signal = SDBusSignal330;
    return SDHCIBusResetAndRestore(controller);
}

oserr_t
SDHCIControllerPrepare(
    _In_ SDHCIController_t*    controller,
    _In_ Device_t*             device,
    _In_ const SDHCIVariant_t* variant,
    _In_ const SDHCIBoard_t*   board)
{
    oserr_t status;

    if (controller == NULL || device == NULL || variant == NULL || board == NULL) {
        return OS_EINVALPARAMS;
    }
    if (controller->Stages != 0 || controller->Device != NULL || controller->VariantContext != NULL) {
        return OS_EBUSY;
    }
    if (!__VariantComplete(variant) || !__BoardComplete(board)) {
        ERROR("SDHCI %u: variant or slot is missing a hook", device->Id);
        return OS_EINVALPARAMS;
    }

    controller->Device = device;
    controller->Variant = variant;
    controller->Board = board;
    TRACE("SDHCI %u: setup with the %s variant in a %s slot", device->Id, variant->Name, board->Name);

    // The variant's register hooks need their state before the first access.
    status = __CreateVariantContext(controller);
    if (status != OS_EOK) {
        return status;
    }

    // Steps 1 to 3 of the numbered "SD card initialization" sequence in
    // docs/sdhci-driver-design.md. DevicePrepare comes before any register
    // access. The reset comes before DMA is opened, so no activity left by
    // firmware can use the new memory. On PCI, bus mastering stays off until
    // SDHCIControllerStart.
    status = __PrepareDevice(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __MapRegisters(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __ConfigureHost(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCIDmaSetup(controller);
    if (status != OS_EOK) {
        return status;
    }

    __PublishHost(controller);
    controller->Stages |= SDHCI_STAGE_CONFIGURED;
    TRACE("SDHCI %u: configured, base clock %u Hz, clock %u to %u Hz, widths 0x%x, flags 0x%x, "
        "ADMA2 %s with %u entries",
        device->Id, controller->Capabilities.BaseClockHz, controller->Host.Limits.MinimumClockHz,
        controller->Host.Limits.MaximumClockHz, controller->Host.Limits.BusWidths,
        controller->Host.Limits.Flags, controller->Dma.Format == SDHCIAdmaFormat64 ? "64-bit" : "32-bit",
        controller->Dma.Table.Capacity);
    return OS_EOK;
}

oserr_t
SDHCIControllerStart(
    _In_ SDHCIController_t* controller,
    _In_ int                eventDescriptor)
{
    oserr_t status;

    if (controller == NULL || (controller->Stages & SDHCI_STAGE_CONFIGURED) == 0 ||
        (controller->Stages & SDHCI_STAGE_STARTED) != 0) {
        return OS_EINVALPARAMS;
    }
    if (SDHCIEventHostFailed(controller)) {
        WARNING("SDHCI %u: start refused, the controller has failed", controller->Device->Id);
        return OS_EDEVFAULT;
    }

    // The interrupt is registered before DeviceStart, while the host still
    // cannot access memory. The "SD card initialization" sequence of the
    // design document asks for this order. SDHCIControllerDestroy releases
    // the interrupt again.
    status = SDHCIInterruptSetup(controller, eventDescriptor);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: setting up the interrupt failed: %u", controller->Device->Id, status);
        return status;
    }

    status = DeviceSetStage(controller->Device->Id, DeviceStart);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: DeviceStart failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages |= SDHCI_STAGE_STARTED;
    return OS_EOK;
}

static oserr_t
__QuiesceHost(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // Before DeviceStart the host could not access memory. After it, a
    // completed full reset is what shows that the DMA engine has stopped.
    // The stage bit is cleared then, so a retried teardown does not reset
    // again.
    if ((controller->Stages & SDHCI_STAGE_STARTED) == 0) {
        return OS_EOK;
    }

    status = SDHCIBusResetHost(controller);
    if (status != OS_EOK) {
        SDHCIEventMarkFailed(controller, "the full reset at teardown failed, DMA memory is kept", status);
        return status;
    }
    controller->Stages &= ~SDHCI_STAGE_STARTED;
    return OS_EOK;
}

static oserr_t
__ReleaseRegisters(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if ((controller->Stages & SDHCI_STAGE_REGISTERS) == 0) {
        return OS_EOK;
    }

    status = DeviceIoRelease(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: releasing the register window failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages &= ~SDHCI_STAGE_REGISTERS;
    return OS_EOK;
}

static oserr_t
__ReleaseConfigRegisters(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if ((controller->Stages & SDHCI_STAGE_CONFIG_REGISTERS) == 0) {
        return OS_EOK;
    }

    status = DeviceIoRelease(&controller->ConfigRegisters);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: releasing the config register window failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages &= ~SDHCI_STAGE_CONFIG_REGISTERS;
    return OS_EOK;
}

static oserr_t
__StopDevice(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if ((controller->Stages & SDHCI_STAGE_PREPARED) == 0) {
        return OS_EOK;
    }

    status = DeviceSetStage(controller->Device->Id, DeviceStop);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: DeviceStop failed: %u", controller->Device->Id, status);
        return status;
    }
    controller->Stages &= ~(SDHCI_STAGE_PREPARED | SDHCI_STAGE_STARTED | SDHCI_STAGE_CARD_SUPPLY);
    return OS_EOK;
}

static void
__SwitchCardSupplyOff(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    // Only a supply that card setup switched needs this, and the platform
    // supply calls need a prepared device. The host reset before this step
    // has cleared bus power, so the supply goes off after it, in the same
    // order as a power cycle. A failure is not kept for a retry: DeviceStop
    // releases the supply in deviced anyway, and a retry that cannot succeed
    // would keep the device and its DMA memory forever. The hook has logged
    // the failure (board.h), so it is only traced here.
    if ((controller->Stages & SDHCI_STAGE_CARD_SUPPLY) == 0 || (controller->Stages & SDHCI_STAGE_PREPARED) == 0) {
        return;
    }
    status = controller->Board->SetCardPower(controller, SDBusPowerOff);
    if (status != OS_EOK) {
        TRACE("SDHCI %u: teardown goes on without the card supply off (%u), DeviceStop releases it",
            controller->Device->Id, status);
    }
    controller->Stages &= ~SDHCI_STAGE_CARD_SUPPLY;
}

oserr_t
SDHCIControllerDestroy(
    _In_ SDHCIController_t* controller)
{
    oserr_t status;

    if (controller == NULL) {
        return OS_EINVALPARAMS;
    }

    // The host takes no more work from here on, even if a step below fails.
    controller->Stages &= ~SDHCI_STAGE_CONFIGURED;

    // Each step returns at once when it has nothing left to do, so a retry
    // after a failure continues with the first step that did not finish.
    status = __QuiesceHost(controller);
    if (status != OS_EOK) {
        return status;
    }
    __SwitchCardSupplyOff(controller);
    status = SDHCIInterruptDestroy(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCIDmaFreeBuffers(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = SDHCIDmaClose(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __ReleaseConfigRegisters(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __ReleaseRegisters(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __StopDevice(controller);
    if (status != OS_EOK) {
        return status;
    }

    // Nothing reads the registers any more, so the variant state can go.
    free(controller->VariantContext);
    controller->VariantContext = NULL;
    return OS_EOK;
}
