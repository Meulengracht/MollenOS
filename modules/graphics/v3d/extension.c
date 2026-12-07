/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <os/syslog.h>
#include <stdlib.h>

oserr_t
GraphicsV3dCreate(
    _In_    const struct GraphicsV3dHardware* hardware,
    _Out_   struct GraphicsV3d**              extensionOut)
{
    struct GraphicsV3d* extension;
    oserr_t             status;

    if (hardware->Ops == NULL || hardware->Ops->ReadIdentity == NULL ||
        hardware->Ops->PrepareCommandList == NULL) {
        return OS_EINVALPARAMS;
    }
    if (hardware->Forms != GraphicsV3dListJobsOnly && hardware->Forms != GraphicsV3dListAndSessionJobs) {
        return OS_EINVALPARAMS;
    }

    extension = calloc(1, sizeof(*extension));
    if (extension == NULL) {
        return OS_EOOM;
    }
    extension->Hardware = *hardware;

    // The identity never changes, so it is read once. describe_gpu then needs
    // no hardware access and cannot fail on it.
    status = hardware->Ops->ReadIdentity(hardware->Device, &extension->Identity);
    if (status != OS_EOK) {
        ERROR("graphics-v3d: reading the GPU identity failed (%i)", (int)status);
        free(extension);
        return status;
    }
    *extensionOut = extension;
    return OS_EOK;
}

void
GraphicsV3dDestroy(
    _In_    struct GraphicsV3d* extension)
{
    free(extension);
}

oserr_t
GraphicsV3dDescribe(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsV3d*        extension,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _Out_   struct GraphicsV3dInfo*          infoOut)
{
    struct GraphicsSessionInfo info;
    oserr_t                    status;

    status = GraphicsSessionQuery(service, caller, session, &info);
    if (status != OS_EOK) {
        return status;
    }

    // The registers are hardware facts. The features are what this service
    // implements, which is less than the GPU can do. Session jobs also need
    // hardware that can run them, see enum GraphicsV3dJobForms.
    infoOut->Identity = extension->Identity;
    infoOut->Features = GRAPHICS_V3D_FEATURES;
    if (extension->Hardware.Forms != GraphicsV3dListAndSessionJobs) {
        infoOut->Features &= ~GRAPHICS_V3D_FEATURE_SESSION_JOBS;
    }
    return OS_EOK;
}
