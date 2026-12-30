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
 * V3D module: the variant of the device, its register blocks, the device
 * stages, the DMA context, the hardware backend and the power cycle. The
 * order of the start steps is described at V3dPlatformStart in device.h.
 *
 * Logging: each failure is logged once here, with the device ID and the name
 * of the step. Callers pass the error on without logging it again.
 */

#include <ddk/devices/resources.h>
#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <string.h>

#include "device.h"

static uuid_t
__DeviceId(
    _In_ const struct V3dDevice* device)
{
    return device->Platform->Base.Id;
}

const struct GraphicsV3dVariant*
V3dPlatformFindVariant(
    _In_ const PlatformDevice_t* platform)
{
    const struct GraphicsV3dVariant* variant;
    size_t                           offset = 0;

    // PlatformDeviceValidate has checked that every entry ends inside the
    // list, so strlen stays inside it.
    while (offset < platform->CompatibleLength) {
        const char* compatible = platform->Compatibles + offset;

        variant = GraphicsV3dVariantFind(compatible);
        if (variant != NULL) {
            return variant;
        }
        offset += strlen(compatible) + 1;
    }
    ERROR("V3D %u: the hardware library drives none of the compatibles of \"%s\"",
        platform->Base.Id, platform->Compatibles);
    return NULL;
}

/////////////////////////////////////////////////////////////////////////////
// Start steps.

static oserr_t
__Prepare(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // deviced powers the GPU (the reset of the pm node) and switches its
    // clock on. No register of the GPU may be read before this.
    status = DeviceSetStage(__DeviceId(device), DevicePrepare);
    if (status != OS_EOK) {
        ERROR("V3D %u: DevicePrepare failed: %u", __DeviceId(device), status);
        return status;
    }
    device->StartStep = V3dStartPrepared;
    return OS_EOK;
}

static oserr_t
__MapBlock(
    _In_  struct V3dDevice*             device,
    _In_  const struct DeviceResources* resources,
    _In_  uint32_t                      index,
    _In_  size_t                        minimumBytes,
    _In_  const char*                   name,
    _Out_ DeviceIo_t*                   blockOut)
{
    oserr_t status;

    if (index >= resources->Count || index >= DEVICE_MAX_REGISTERS) {
        ERROR("V3D %u: the %s block (range %u) is not among the %u register ranges",
            __DeviceId(device), name, index, resources->Count);
        return OS_ENOENT;
    }
    *blockOut = resources->Registers[index];

    // Every register the library uses must lie inside the window.
    if (blockOut->Type != DeviceIoMemoryBased || blockOut->Access.Memory.Length < minimumBytes) {
        ERROR("V3D %u: the %s block is not a memory window of at least %u bytes (type %u)",
            __DeviceId(device), name, (uint32_t)minimumBytes, blockOut->Type);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceIoAcquire(blockOut);
    if (status != OS_EOK) {
        ERROR("V3D %u: mapping the %s block failed: %u", __DeviceId(device), name, status);
    }
    return status;
}

static oserr_t
__MapHub(
    _In_ struct V3dDevice*             device,
    _In_ const struct DeviceResources* resources)
{
    oserr_t status;

    status = __MapBlock(device, resources, V3D_RESOURCE_HUB, V3D_HUB_WINDOW_BYTES, "hub", &device->Hub);
    if (status != OS_EOK) {
        return status;
    }
    device->StartStep = V3dStartHubMapped;
    return OS_EOK;
}

static oserr_t
__CheckVersion(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // On QEMU's raspi4b machine nothing answers at the hub block and
    // HUB_IDENT1 reads 0. The check reads that one register. The library
    // logs the version it found.
    status = GraphicsV3dBackendCheckVersion(device->Variant, &device->Hub);
    if (status != OS_EOK) {
        ERROR("V3D %u: no %s answers at the hub block, the device is released without touching core0",
            __DeviceId(device), device->Variant->Name);
    }
    return status;
}

static oserr_t
__MapCoreAndSms(
    _In_ struct V3dDevice*             device,
    _In_ const struct DeviceResources* resources)
{
    oserr_t status;

    status = __MapBlock(device, resources, V3D_RESOURCE_CORE, V3D_CORE_WINDOW_BYTES, "core0", &device->Core);
    if (status != OS_EOK) {
        return status;
    }
    device->StartStep = V3dStartCoreMapped;

    // Only V3D 7.1 has the sms block. Its step is done at once on V3D 4.2,
    // and its undo then does nothing either.
    if (device->Variant->Sms == GraphicsV3dSmsPresent) {
        status = __MapBlock(device, resources, V3D_RESOURCE_SMS, V3D_SMS_WINDOW_BYTES, "sms", &device->Sms);
        if (status != OS_EOK) {
            return status;
        }
    }
    device->StartStep = V3dStartSmsMapped;
    return OS_EOK;
}

static oserr_t
__InstallInterrupts(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // The handler reads hub and core0, so both are mapped before this. The
    // GPU raises nothing the backend has not unmasked, and the backend does
    // that only during bring-up, after this step.
    status = V3dInterruptRegister(device);
    if (status != OS_EOK) {
        return status;
    }
    device->StartStep = V3dStartInterrupts;
    return OS_EOK;
}

static oserr_t
__OpenDma(
    _In_ struct V3dDevice* device)
{
    uint64_t addressLimit;
    oserr_t  status;

    // The MMU says how wide a bus address the GPU can put out. The DMA layer
    // then hands out only memory below that.
    addressLimit = GraphicsV3dBackendAddressLimit(&device->Hub);
    status = DMAOpen(__DeviceId(device), addressLimit, &device->Dma);

    // A failed open can still return a context that exists only for cleanup.
    // The step then counts as done, so the undo closes that context.
    if (device->Dma != NULL) {
        device->StartStep = V3dStartDmaOpen;
    }
    if (status != OS_EOK) {
        ERROR("V3D %u: opening the DMA context (limit 0x%llx) failed: %u", __DeviceId(device),
            (unsigned long long)addressLimit, status);
    }
    return status;
}

static oserr_t
__Start(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    status = DeviceSetStage(__DeviceId(device), DeviceStart);
    if (status != OS_EOK) {
        ERROR("V3D %u: DeviceStart failed: %u", __DeviceId(device), status);
        return status;
    }
    device->StartStep = V3dStartStarted;
    return OS_EOK;
}

static oserr_t
__CreateBackend(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    struct GraphicsV3dBackendSetup setup = {
        .Variant = device->Variant,
        .Hub = &device->Hub,
        .Core = &device->Core,
        .Sms = device->Variant->Sms == GraphicsV3dSmsPresent ? &device->Sms : NULL,
        .Dma = device->Dma,
        .MaxSessions = V3D_MAX_SESSIONS,
        .Limits = V3dResourceLimits(),
        .PowerCycle = V3dPlatformPowerCycle,
        .PowerContext = device
    };
    oserr_t status;

    // The library keeps the pointers to the blocks, which live in the device
    // record. Bring-up starts inside this call. The library logs its own
    // failures, this line names the step.
    status = GraphicsV3dBackendCreate(&setup, now, &device->Backend);
    if (status != OS_EOK) {
        ERROR("V3D %u: creating the hardware backend failed: %u", __DeviceId(device), status);
        return status;
    }
    device->StartStep = V3dStartBackend;
    return OS_EOK;
}

static oserr_t
__RunStartSteps(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    struct DeviceResources resources;
    oserr_t                status;

    status = __Prepare(device);
    if (status != OS_EOK) {
        return status;
    }

    // deviced lists the register ranges without mapping them.
    status = DeviceGetResources(__DeviceId(device), &resources);
    if (status != OS_EOK) {
        ERROR("V3D %u: reading the register ranges failed: %u", __DeviceId(device), status);
        return status;
    }
    status = __MapHub(device, &resources);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckVersion(device);
    if (status != OS_EOK) {
        return status;
    }
    status = __MapCoreAndSms(device, &resources);
    if (status != OS_EOK) {
        return status;
    }
    status = __InstallInterrupts(device);
    if (status != OS_EOK) {
        return status;
    }

    // The hardware library asks for an open DMA context and DeviceStart
    // before bring-up, because bring-up gives the GPU its page table. The
    // context comes first: deviced lets a driver start a device only while
    // the driver holds the device's DMA context, and answers OS_ECANCELLED
    // otherwise (see "Prepare register access first" in docs/ddk-dma.md).
    status = __OpenDma(device);
    if (status != OS_EOK) {
        return status;
    }
    status = __Start(device);
    if (status != OS_EOK) {
        return status;
    }
    return __CreateBackend(device, now);
}

oserr_t
V3dPlatformStart(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    oserr_t status;
    oserr_t undoStatus;

    status = __RunStartSteps(device, now);
    if (status == OS_EOK) {
        NOTICE("V3D %u: %s found, bring-up runs", __DeviceId(device), device->Variant->Name);
        return OS_EOK;
    }

    // The failed step has logged itself. The steps before it are undone in
    // reverse order. When an undo step fails as well, it has logged that, and
    // the device keeps what is left until the module unloads.
    undoStatus = V3dPlatformStop(device);
    if (undoStatus != OS_EOK) {
        ERROR("V3D %u: undoing the start failed: %u, the device keeps what is left",
            __DeviceId(device), undoStatus);
    }
    return status;
}

/////////////////////////////////////////////////////////////////////////////
// Undo steps.

static oserr_t
__ReleaseBlock(
    _In_ struct V3dDevice* device,
    _In_ DeviceIo_t*       block,
    _In_ const char*       name)
{
    oserr_t status;

    status = DeviceIoRelease(block);
    if (status != OS_EOK) {
        ERROR("V3D %u: releasing the %s block failed: %u", __DeviceId(device), name, status);
    }
    return status;
}

static oserr_t
__UndoStep(
    _In_ struct V3dDevice* device,
    _In_ enum V3dStartStep step)
{
    oserr_t status;

    switch (step) {
        case V3dStartBackend:
            // Masks the GPU's interrupts and gives back the page table, the
            // scratch page and the overflow memory.
            status = GraphicsV3dBackendDestroy(device->Backend);
            if (status != OS_EOK) {
                ERROR("V3D %u: destroying the hardware backend failed: %u", __DeviceId(device), status);
                return status;
            }
            device->Backend = NULL;
            return OS_EOK;

        case V3dStartStarted:
            // DeviceStart has no undo of its own. DeviceStop, the undo of
            // DevicePrepare, stops DMA as well.
            return OS_EOK;

        case V3dStartDmaOpen:
            status = DMAClose(&device->Dma);
            if (status != OS_EOK) {
                ERROR("V3D %u: closing the DMA context failed: %u", __DeviceId(device), status);
            }
            return status;

        case V3dStartInterrupts:
            return V3dInterruptDestroy(device);

        case V3dStartSmsMapped:
            if (device->Variant->Sms != GraphicsV3dSmsPresent) {
                return OS_EOK;
            }
            return __ReleaseBlock(device, &device->Sms, "sms");

        case V3dStartCoreMapped:
            return __ReleaseBlock(device, &device->Core, "core0");

        case V3dStartHubMapped:
            return __ReleaseBlock(device, &device->Hub, "hub");

        case V3dStartPrepared:
            // deviced refuses the stop while a DMA context or an interrupt
            // line is held, so those steps are undone first. It then holds
            // the GPU in reset and switches its clock off. After a reset that
            // failed part way the stop works too: deviced skips the reset it
            // could not take again and releases the rest.
            status = DeviceSetStage(__DeviceId(device), DeviceStop);
            if (status != OS_EOK) {
                ERROR("V3D %u: DeviceStop failed: %u", __DeviceId(device), status);
            }
            return status;

        case V3dStartNone:
            break;
    }
    return OS_EOK;
}

oserr_t
V3dPlatformStop(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // Each undone step moves StartStep back by one, so a later call goes on
    // with the step that failed.
    while (device->StartStep != V3dStartNone) {
        status = __UndoStep(device, device->StartStep);
        if (status != OS_EOK) {
            return status;
        }
        device->StartStep = (enum V3dStartStep)(device->StartStep - 1);
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Power cycle.

oserr_t
V3dPlatformPowerCycle(
    _In_ void* context)
{
    struct V3dDevice* device = context;
    oserr_t           status;

    // A reset of the V3D is its power domain switched off and on. deviced
    // does that with DeviceReset: it releases the reset of the pm node, which
    // holds the GPU in reset, and acquires it again, with the clock running.
    // Only the reset of the device's own node changes. The register
    // mappings, the interrupt lines, the DMA context and the stage of the
    // device stay as they are, and nothing touches the GPU until this call
    // returns.
    //
    // When the reset fails part way, the GPU may stay held in reset, and
    // deviced accepts only another DeviceReset or DeviceStop for the device.
    // The library counts the attempt as failed, and the next attempt calls
    // DeviceReset again, which takes up where the failed one stopped.
    status = DeviceReset(__DeviceId(device));
    if (status != OS_EOK) {
        ERROR("V3D %u: DeviceReset failed: %u", __DeviceId(device), status);
        return status;
    }
    return OS_EOK;
}
