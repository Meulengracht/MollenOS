/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Hang detection and reset.
 *
 * A job that hangs raises nothing. Every 500 ms the hang check reads the
 * current and the return address of the running executor. When both are the
 * same as at the last look, the job hangs. That, a register wait that missed
 * its deadline, a register write that failed, or a binner that needs more
 * overflow memory than there is, starts a reset:
 *
 * 1. The device goes to Resetting. Start still queues jobs, and Bind and
 *    Unbind still write the page table. Nothing else touches the GPU.
 * 2. V3D 7.1: ask the sms block to isolate the GPU, and wait for it.
 * 3. On the next call of the timer entry point, the power cycle function of
 *    the module switches the GPU off and on. The GPU has stopped then, so the
 *    job that ran ends with an error, and its DMA uses end.
 * 4. V3D 7.1: clear the sms power off state, and wait for idle.
 * 5. Write the fixed registers, the MMU with the same page table and the
 *    interrupt masks again, and flush the MMU.
 * 6. The device goes back to Running, and the queue goes on.
 *
 * Every wait has a deadline of 100 ms. A missed deadline, a failed write or a
 * failed power cycle fails the attempt. The next attempt starts again at step
 * 2. Three failed attempts in a row put the device in Failed.
 *
 * Bring-up runs steps 4 to 6, because the module has just powered the GPU.
 */
#include "private.h"
#include <os/syslog.h>

/** @brief The first step of a full reset. */
static enum GraphicsV3dResetStep
__FirstStep(
    _In_ const struct GraphicsV3dBackend* backend)
{
    return backend->Variant->Sms == GraphicsV3dSmsPresent ?
        GraphicsV3dResetIsolateRequest : GraphicsV3dResetPowerCycle;
}

/** @brief The first step after the GPU was powered. */
static enum GraphicsV3dResetStep
__PowerOnStep(
    _In_ const struct GraphicsV3dBackend* backend)
{
    return backend->Variant->Sms == GraphicsV3dSmsPresent ?
        GraphicsV3dResetPowerUpRequest : GraphicsV3dResetProgram;
}

void
GraphicsV3dResetStart(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    jobResult,
    _In_ const char*                reason)
{
    ERROR("graphics-v3d-hardware: %s, resetting the GPU (error status 0x%x)", reason,
        GraphicsV3dRead(backend->Core, V3D_CORE_ERROR_STATUS));
    backend->State = GraphicsV3dDeviceResetting;
    backend->Reset.Step = __FirstStep(backend);
    backend->Reset.JobResult = jobResult;
    // A flush that ran is lost with the power. Its requests stay pending, and
    // the flush after the programming covers them.
    backend->Flush.Step = GraphicsV3dFlushIdle;
}

void
GraphicsV3dResetBringUp(
    _In_ struct GraphicsV3dBackend* backend)
{
    backend->State = GraphicsV3dDeviceResetting;
    backend->Reset.Step = __PowerOnStep(backend);
    backend->Reset.JobResult = OS_EDEVFAULT;
    backend->Reset.FailedAttempts = 0;
}

/**
 * @brief One attempt failed. Start the next one at its first step, or give up
 *        after GRAPHICS_V3D_MAX_RESET_ATTEMPTS in a row.
 */
static void
__AttemptFailed(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ const char*                step)
{
    backend->Reset.FailedAttempts++;
    backend->Flush.Step = GraphicsV3dFlushIdle;
    if (backend->Reset.FailedAttempts >= GRAPHICS_V3D_MAX_RESET_ATTEMPTS) {
        ERROR("graphics-v3d-hardware: %s failed, %u resets in a row failed, the GPU is not used any more",
            step, backend->Reset.FailedAttempts);
        // Advance ends the queued jobs from here on.
        backend->State = GraphicsV3dDeviceFailed;
        return;
    }
    ERROR("graphics-v3d-hardware: %s failed during reset attempt %u, trying again", step,
        backend->Reset.FailedAttempts);
    backend->Reset.Step = __FirstStep(backend);
}

void
GraphicsV3dResetAdvance(
    _In_ struct GraphicsV3dBackend*  backend,
    _In_ uint64_t                    now,
    _In_ enum GraphicsV3dPowerPolicy policy)
{
    struct GraphicsV3dReset* reset = &backend->Reset;
    oserr_t                  status;

    // Each case either moves to the next step and goes on at once, or returns
    // to wait for a later call. A failed attempt returns too, so one call
    // runs at most one power cycle.
    while (backend->State == GraphicsV3dDeviceResetting) {
        switch (reset->Step) {
            case GraphicsV3dResetIsolateRequest:
                if (GraphicsV3dSmsRequestReset(backend) != OS_EOK) {
                    __AttemptFailed(backend, "asking the sms block to isolate the GPU");
                    return;
                }
                GraphicsV3dDeadlineStart(&reset->Deadline, GRAPHICS_V3D_REGISTER_WAIT_NS, now);
                reset->Step = GraphicsV3dResetIsolateWait;
                break;

            case GraphicsV3dResetIsolateWait:
                if (!GraphicsV3dSmsResetDone(backend)) {
                    if (GraphicsV3dDeadlinePassed(&reset->Deadline, now)) {
                        __AttemptFailed(backend, "waiting for the sms block to isolate the GPU");
                    }
                    return;
                }
                reset->Step = GraphicsV3dResetPowerCycle;
                break;

            case GraphicsV3dResetPowerCycle:
                // Only the timer entry point may call the module's function.
                if (policy != GraphicsV3dPowerCycleAllowed) {
                    return;
                }
                status = backend->PowerCycle(backend->PowerContext);
                if (status != OS_EOK) {
                    ERROR("graphics-v3d-hardware: the power cycle failed (%i)", (int)status);
                    __AttemptFailed(backend, "the power cycle");
                    return;
                }
                // The GPU has stopped, so the job it ran ends now.
                GraphicsV3dQueueStopRunning(backend, reset->JobResult);
                reset->Step = __PowerOnStep(backend);
                break;

            case GraphicsV3dResetPowerUpRequest:
                if (GraphicsV3dSmsRequestPowerUp(backend) != OS_EOK) {
                    __AttemptFailed(backend, "clearing the sms power off state");
                    return;
                }
                GraphicsV3dDeadlineStart(&reset->Deadline, GRAPHICS_V3D_REGISTER_WAIT_NS, now);
                reset->Step = GraphicsV3dResetPowerUpWait;
                break;

            case GraphicsV3dResetPowerUpWait:
                if (!GraphicsV3dSmsPoweredUp(backend)) {
                    if (GraphicsV3dDeadlinePassed(&reset->Deadline, now)) {
                        __AttemptFailed(backend, "waiting for the sms block to power up");
                    }
                    return;
                }
                reset->Step = GraphicsV3dResetProgram;
                break;

            case GraphicsV3dResetProgram:
                // The values never change. They are read here because only
                // now may core0 be read on every variant.
                GraphicsV3dReadIdentity(backend);
                if (GraphicsV3dMmuProgram(backend) != OS_EOK) {
                    __AttemptFailed(backend, "programming the GPU");
                    return;
                }
                reset->Step = GraphicsV3dResetFlushWait;
                break;

            case GraphicsV3dResetFlushWait:
                status = GraphicsV3dFlushAdvance(backend, now);
                if (status != OS_EOK) {
                    __AttemptFailed(backend, "the MMU flush");
                    return;
                }
                if (GraphicsV3dFlushPending(backend)) {
                    return;
                }
                if (reset->FailedAttempts != 0) {
                    WARNING("graphics-v3d-hardware: the GPU works again after %u failed resets",
                        reset->FailedAttempts);
                }
                reset->FailedAttempts = 0;
                backend->State = GraphicsV3dDeviceRunning;
                return;
        }
    }
}

void
GraphicsV3dHangStart(
    _In_ struct GraphicsV3dJob* job,
    _In_ uint64_t               now)
{
    job->Hang.Readings = 0;
    GraphicsV3dDeadlineStart(&job->Hang.Next, GRAPHICS_V3D_HANG_PERIOD_NS, now);
}

void
GraphicsV3dHangCheck(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job,
    _In_ uint64_t                   now)
{
    size_t   currentRegister = V3D_CLE_BINNING_CURRENT;
    size_t   returnRegister = V3D_CLE_BINNING_RETURN;
    uint32_t current;
    uint32_t returnAddress;

    if (!GraphicsV3dDeadlinePassed(&job->Hang.Next, now)) {
        return;
    }
    if (job->Step == GraphicsV3dJobRendering) {
        currentRegister = V3D_CLE_RENDER_CURRENT;
        returnRegister = V3D_CLE_RENDER_RETURN;
    }
    current = GraphicsV3dRead(backend->Core, currentRegister);
    returnAddress = GraphicsV3dRead(backend->Core, returnRegister);

    // The first look only records. Two looks with the same addresses in a row
    // mean the executor has not moved for a whole period.
    if (job->Hang.Readings != 0 && current == job->Hang.Current && returnAddress == job->Hang.Return) {
        GraphicsV3dResetStart(backend, OS_ETIMEOUT, "a job hangs");
        return;
    }
    job->Hang.Current = current;
    job->Hang.Return = returnAddress;
    job->Hang.Readings++;
    GraphicsV3dDeadlineStart(&job->Hang.Next, GRAPHICS_V3D_HANG_PERIOD_NS, now);
}
