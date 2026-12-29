/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <ddk/graphics/protocol_v3d.h>
#include <graphics/v3d_protocol.h>
#include <string.h>

/**
 * @brief Copy a wire object reference. The core checks it later.
 * graphics-common has the same conversion in its private protocol header.
 */
static struct GraphicsObjectRef
__ObjectFromWire(
    _In_    const struct ctt_graphicsobjectref* reference)
{
    struct GraphicsObjectRef native = {
        .Slot = reference->Slot,
        .Generation = reference->Generation,
        .Type = reference->Type
    };
    return native;
}

static struct GraphicsV3dPosition
__PositionFromWire(
    _In_    const struct ctt_graphicsv3dposition* position)
{
    struct GraphicsV3dPosition native = {
        .Mapping = __ObjectFromWire(&position->Mapping),
        .Offset = position->Offset
    };
    return native;
}

static struct GraphicsV3dRange
__RangeFromWire(
    _In_    const struct ctt_graphicsmappingrange* range)
{
    struct GraphicsV3dRange native = {
        .Mapping = __ObjectFromWire(&range->Mapping),
        .Offset = range->Offset,
        .Length = range->Length
    };
    return native;
}

/**
 * Native copies of the lists of one wire submission. The arrays hold the
 * longest lists any service allows. The core checks each count against this
 * service's own limits.
 */
struct __WireLists {
    struct GraphicsJobAccess Accesses[GRAPHICS_MAX_JOB_ACCESSES];
    struct GraphicsObjectRef BinningDependencies[GRAPHICS_MAX_JOB_DEPENDENCIES];
    struct GraphicsObjectRef RenderingDependencies[GRAPHICS_MAX_JOB_DEPENDENCIES];
};

/**
 * @brief Convert a decoded command list into a native submission.
 * @param lists Room for the lists. The submission points into it.
 * @return OS_EOK, or OS_EINVALPARAMS when a list is longer than any service
 *         allows.
 */
static oserr_t
__SubmissionFromWire(
    _In_    const struct GraphicsObjectRef*          context,
    _In_    uint64_t                                 requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands,
    _Out_   struct __WireLists*                      lists,
    _Out_   struct GraphicsV3dSubmission*            submissionOut)
{
    uint32_t i;

    if (commands->Accesses_count > GRAPHICS_MAX_JOB_ACCESSES ||
        commands->BinningDependencies_count > GRAPHICS_MAX_JOB_DEPENDENCIES ||
        commands->RenderingDependencies_count > GRAPHICS_MAX_JOB_DEPENDENCIES) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < commands->Accesses_count; i++) {
        lists->Accesses[i].Object = __ObjectFromWire(&commands->Accesses[i].Mapping);
        lists->Accesses[i].Mode = (enum GraphicsAccessMode)commands->Accesses[i].Mode;
    }
    for (i = 0; i < commands->BinningDependencies_count; i++) {
        lists->BinningDependencies[i] = __ObjectFromWire(&commands->BinningDependencies[i]);
    }
    for (i = 0; i < commands->RenderingDependencies_count; i++) {
        lists->RenderingDependencies[i] = __ObjectFromWire(&commands->RenderingDependencies[i]);
    }

    memset(submissionOut, 0, sizeof(*submissionOut));
    submissionOut->RequestId = requestId;
    submissionOut->Context = *context;
    submissionOut->Accesses = lists->Accesses;
    submissionOut->AccessCount = commands->Accesses_count;
    submissionOut->BinningDependencies = lists->BinningDependencies;
    submissionOut->BinningDependencyCount = commands->BinningDependencies_count;
    submissionOut->RenderingDependencies = lists->RenderingDependencies;
    submissionOut->RenderingDependencyCount = commands->RenderingDependencies_count;
    submissionOut->Commands.Binning.Start = __PositionFromWire(&commands->BinningStart);
    submissionOut->Commands.Binning.End = __PositionFromWire(&commands->BinningEnd);
    submissionOut->Commands.Rendering.Start = __PositionFromWire(&commands->RenderingStart);
    submissionOut->Commands.Rendering.End = __PositionFromWire(&commands->RenderingEnd);
    submissionOut->Commands.TileAllocation = __RangeFromWire(&commands->TileAllocation);
    submissionOut->Commands.TileState = __RangeFromWire(&commands->TileState);
    submissionOut->Commands.Flags = commands->Flags;
    return OS_EOK;
}

/**
 * @brief Check the session, then the version the client asked for.
 * @return OS_EOK, the session lookup error, or OS_ENOTSUPPORTED for another
 *         version.
 */
static oserr_t
__CheckVersion(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint32_t                         version)
{
    struct GraphicsSessionInfo info;
    oserr_t                    status;

    // The session comes first, so an unauthenticated caller learns nothing
    // about the versions this service has.
    status = GraphicsSessionQuery(service, caller, session, &info);
    if (status != OS_EOK) {
        return status;
    }
    return version == GRAPHICS_V3D_VERSION ? OS_EOK : OS_ENOTSUPPORTED;
}

static oserr_t
__DescribeGpu(
    _In_    void*                            extension,
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint32_t                         version,
    _Out_   struct ctt_graphicsv3dinfo*      infoOut)
{
    struct GraphicsV3dInfo info;
    oserr_t                status;

    status = __CheckVersion(service, caller, session, version);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dDescribe(service, extension, caller, session, &info);
    if (status != OS_EOK) {
        return status;
    }
    infoOut->UifConfig = info.Identity.UifConfig;
    infoOut->HubIdent1 = info.Identity.HubIdent1;
    infoOut->HubIdent2 = info.Identity.HubIdent2;
    infoOut->HubIdent3 = info.Identity.HubIdent3;
    infoOut->Core0Ident0 = info.Identity.Core0Ident0;
    infoOut->Core0Ident1 = info.Identity.Core0Ident1;
    infoOut->Core0Ident2 = info.Identity.Core0Ident2;
    infoOut->Features = info.Features;
    return OS_EOK;
}

static oserr_t
__SubmitCommandList(
    _In_    void*                                    extension,
    _In_    struct GraphicsService*                  service,
    _In_    const struct GraphicsCaller*             caller,
    _In_    const struct GraphicsSessionRef*         session,
    _In_    uint32_t                                 version,
    _In_    const struct GraphicsObjectRef*          context,
    _In_    uint64_t                                 requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands,
    _Out_   struct GraphicsObjectRef*                completionOut)
{
    struct __WireLists           lists;
    struct GraphicsV3dSubmission submission;
    oserr_t                      status;

    status = __CheckVersion(service, caller, session, version);
    if (status != OS_EOK) {
        return status;
    }
    status = __SubmissionFromWire(context, requestId, commands, &lists, &submission);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsV3dSubmit(service, extension, caller, session, &submission, completionOut);
}

static const struct GraphicsV3dHandlers g_handlers = {
    .Version = GRAPHICS_V3D_VERSION,
    .DescribeGpu = __DescribeGpu,
    .SubmitCommandList = __SubmitCommandList
};

oserr_t
GraphicsV3dProtocolAttach(
    _In_ gracht_server_t*    server,
    _In_ struct GraphicsV3d* extension)
{
    return GraphicsProtocolAttachV3d(server, &g_handlers, extension);
}

oserr_t
GraphicsV3dProtocolDetach(
    _In_ gracht_server_t* server)
{
    return GraphicsProtocolDetachV3d(server);
}
