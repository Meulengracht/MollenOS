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
 * V3D module: the graphics core, the V3D extension and their protocols, and
 * the worker step that hands interrupts and time to them and to the hardware
 * library.
 *
 * The order of creation and teardown follows "Module integration" in
 * modules/graphics/v3d/README.md:
 * - Create the core, then the extension, then attach the common protocol and
 *   the V3D protocol. The extension reads the identity registers through the
 *   library, so it is created only once the library reports Running.
 * - Detach the V3D protocol, then the common protocol, destroy the core, and
 *   only then free the extension. Jobs the core still holds may use the
 *   extension's hardware record until the core is destroyed.
 * - The handle service of the session handles starts before the core, as the
 *   first open needs it, and ends before the core is destroyed
 *   (session_handle.c).
 */

#include <ddk/utils.h>

#include "device.h"

static uuid_t
__DeviceId(
    _In_ const struct V3dDevice* device)
{
    return device->Platform->Base.Id;
}

/////////////////////////////////////////////////////////////////////////////
// The service.

static oserr_t
__CreateCore(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    struct GraphicsDeviceInfo       info = {
        .DeviceId = __DeviceId(device),
        .Backend = GraphicsBackendV3d,
        .MaxSessions = V3D_MAX_SESSIONS,
        .MaxContextsPerSession = V3D_MAX_CONTEXTS,
        .Resources = V3dResourceLimits()
    };
    struct GraphicsSessionHandleOps handles = V3dSessionHandleCalls(device);
    struct GraphicsBackend          callbacks;
    oserr_t                         status;

    // The generation must differ for every core created in this boot, also
    // when the module is started again for the same device. The monotonic
    // clock counts from boot and only goes forward, so the time of creation
    // is such a value.
    info.DeviceGeneration = now;
    callbacks = GraphicsV3dBackendCallbacks(device->Backend);
    status = GraphicsServiceCreate(&info, &callbacks, &handles, &device->Graphics);
    if (status != OS_EOK) {
        ERROR("V3D %u: creating the graphics core failed: %u", __DeviceId(device), status);
        return status;
    }
    device->ServiceStep = V3dServiceCoreCreated;
    return OS_EOK;
}

static oserr_t
__CreateExtension(
    _In_ struct V3dDevice* device)
{
    struct GraphicsV3dHardware hardware;
    oserr_t                    status;

    hardware = GraphicsV3dBackendHardware(device->Backend);
    status = GraphicsV3dCreate(&hardware, &device->Extension);
    if (status != OS_EOK) {
        ERROR("V3D %u: creating the V3D extension failed: %u", __DeviceId(device), status);
        return status;
    }
    device->ServiceStep = V3dServiceExtensionCreated;

    // A board log then shows which jobs Mesa will send: session jobs when
    // describe_gpu sets feature bit 9, list jobs otherwise.
    NOTICE("V3D %u: the V3D extension offers %s", __DeviceId(device),
        hardware.Forms == GraphicsV3dListAndSessionJobs ?
        "list jobs and session jobs (feature bit 9 set)" : "list jobs only (feature bit 9 clear)");
    return OS_EOK;
}

static oserr_t
__AttachProtocols(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    status = GraphicsProtocolAttach(device->Server, device->Graphics, device->Authenticate);
    if (status != OS_EOK) {
        ERROR("V3D %u: attaching the graphics protocol failed: %u", __DeviceId(device), status);
        return status;
    }
    device->ServiceStep = V3dServiceCommonAttached;

    // From here on get_device reports the V3D extension.
    status = GraphicsV3dProtocolAttach(device->Server, device->Extension);
    if (status != OS_EOK) {
        ERROR("V3D %u: attaching the V3D protocol failed: %u", __DeviceId(device), status);
        return status;
    }
    device->ServiceStep = V3dServiceV3dAttached;
    return OS_EOK;
}

static void
__UndoServiceStart(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // No request was accepted yet, so the core has no work that could keep
    // its destroy busy. A failed undo step has logged itself.
    status = V3dServiceStop(device);
    if (status != OS_EOK) {
        ERROR("V3D %u: undoing the service start failed: %u", __DeviceId(device), status);
    }
}

oserr_t
V3dServiceStart(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    oserr_t status;

    // Each step logs its own failure.
    status = __CreateCore(device, now);
    if (status != OS_EOK) {
        return status;
    }
    status = __CreateExtension(device);
    if (status != OS_EOK) {
        __UndoServiceStart(device);
        return status;
    }
    status = __AttachProtocols(device);
    if (status != OS_EOK) {
        __UndoServiceStart(device);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__DestroyCore(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // OS_EBUSY means accepted jobs have not ended yet. That is no failure,
    // the caller lets the device make progress and tries again.
    status = GraphicsServiceDestroy(device->Graphics);
    if (status == OS_EBUSY) {
        return status;
    }
    if (status != OS_EOK) {
        ERROR("V3D %u: destroying the graphics core failed: %u", __DeviceId(device), status);
        return status;
    }
    device->Graphics = NULL;
    return OS_EOK;
}

oserr_t
V3dServiceStop(
    _In_ struct V3dDevice* device)
{
    oserr_t status;

    // Each step goes down by one once it is undone, so a call after
    // OS_EBUSY or a failure goes on where this one stopped.
    if (device->ServiceStep == V3dServiceV3dAttached) {
        status = GraphicsV3dProtocolDetach(device->Server);
        if (status != OS_EOK) {
            ERROR("V3D %u: detaching the V3D protocol failed: %u", __DeviceId(device), status);
            return status;
        }
        device->ServiceStep = V3dServiceCommonAttached;
    }

    // Detach answers every pending wait with OS_ECANCELLED. Requests no
    // longer reach the core after this.
    if (device->ServiceStep == V3dServiceCommonAttached) {
        status = GraphicsProtocolDetach(device->Server);
        if (status != OS_EOK) {
            ERROR("V3D %u: detaching the graphics protocol failed: %u", __DeviceId(device), status);
            return status;
        }
        device->ServiceStep = V3dServiceExtensionCreated;
    }

    // The core goes first, the extension after it (see the top of the file).
    if (device->ServiceStep == V3dServiceExtensionCreated || device->ServiceStep == V3dServiceCoreCreated) {
        status = __DestroyCore(device);
        if (status != OS_EOK) {
            return status;
        }

        // After a failed extension creation Extension is NULL, which
        // GraphicsV3dDestroy accepts.
        GraphicsV3dDestroy(device->Extension);
        device->Extension = NULL;
        device->ServiceStep = V3dServiceNone;
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The worker step.

static void
__HandInInterrupts(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    uint32_t coreBits;
    uint32_t hubBits;

    // The library ignores the bits it does not handle, and an empty hand-in
    // still moves its state machines on.
    V3dInterruptTake(device, &coreBits, &hubBits);
    GraphicsV3dBackendInterrupt(device->Backend, coreBits, hubBits, now);
}

static void
__Progress(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    oserr_t status;

    // While the protocols are attached, progress also sends the replies of
    // waits that ended. During teardown they are detached, and the core
    // alone moves on until its destroy succeeds.
    if (device->ServiceStep == V3dServiceCommonAttached || device->ServiceStep == V3dServiceV3dAttached) {
        status = GraphicsProtocolProgress(device->Server, now);
    } else if (device->Graphics != NULL) {
        status = GraphicsServiceProgress(device->Graphics, now);
    } else {
        return;
    }

    // A poll error repeats on every step until the job ends, so it is logged
    // when it changes.
    if (status != device->ProgressStatus) {
        if (status != OS_EOK) {
            WARNING("V3D %u: progress of the graphics core reports %u", __DeviceId(device), status);
        } else {
            NOTICE("V3D %u: progress of the graphics core succeeds again", __DeviceId(device));
        }
        device->ProgressStatus = status;
    }
}

/**
 * @brief Start the handle service of the session handles, then the graphics
 * service. When the graphics service fails, the handle service is only told
 * to stop: its cleanup job needs the module lock, which the caller holds, to
 * see that, so the unload joins it.
 */
static oserr_t
__StartServing(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    oserr_t status;

    status = V3dSessionHandlesStart(device);
    if (status != OS_EOK) {
        return status;
    }
    status = V3dServiceStart(device, now);
    if (status != OS_EOK) {
        SessionHandleServiceStop(&device->SessionHandles);
        return status;
    }
    return OS_EOK;
}

static void
__FinishBringUp(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    enum GraphicsV3dDeviceState state = GraphicsV3dBackendState(device->Backend);
    oserr_t                     status;

    if (state == GraphicsV3dDeviceResetting) {
        return;
    }

    if (state == GraphicsV3dDeviceRunning) {
        status = __StartServing(device, now);
        if (status == OS_EOK) {
            NOTICE("V3D %u: %s is up and serves the graphics protocols", __DeviceId(device),
                device->Variant->Name);
            device->Stage = V3dDeviceServing;
            return;
        }
    } else {
        // The library has logged each failed attempt.
        ERROR("V3D %u: bring-up of the %s failed, the device is released", __DeviceId(device),
            device->Variant->Name);
    }

    // A core that could not be destroyed may still use the backend, so then
    // everything stays until the module unloads.
    device->Stage = V3dDeviceStopped;
    if (device->ServiceStep != V3dServiceNone) {
        return;
    }
    status = V3dPlatformStop(device);
    if (status != OS_EOK) {
        ERROR("V3D %u: releasing the device failed: %u, it keeps what is left until unload",
            __DeviceId(device), status);
    }
}

void
V3dDeviceStep(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now)
{
    if (device->Stage != V3dDeviceBringingUp && device->Stage != V3dDeviceServing) {
        return;
    }

    // Interrupts first, so a job that ended is seen by the progress call
    // right after.
    __HandInInterrupts(device, now);
    __Progress(device, now);

    // The library asks for the bits collected until right before each timer
    // step, so that no bit from before a reset reaches it after the reset.
    if (now >= device->NextTimer) {
        __HandInInterrupts(device, now);
        GraphicsV3dBackendTimer(device->Backend, now);
        device->NextTimer = now + V3D_TIMER_PERIOD_NS;
    }

    if (device->Stage == V3dDeviceBringingUp) {
        __FinishBringUp(device, now);
    }
}
