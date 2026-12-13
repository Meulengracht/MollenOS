/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <os/syslog.h>
#include <string.h>

/**
 * What Prepare needs from the submission. The core hands it to Prepare as the
 * command, and it is read only during GraphicsJobSubmit.
 * Extension: The extension, for the hardware callbacks.
 * Commands: The command list, already checked against the access list, or
 *           against the named mappings of a session job.
 * RegionAccesses: Which access or named mapping covers each region of the
 *                 command list.
 */
struct __PrepareInput {
    const struct GraphicsV3d*            Extension;
    const struct GraphicsV3dCommandList* Commands;
    struct GraphicsV3dRegionAccesses     RegionAccesses;
};

/**
 * @brief Check that every access names a mapping. The GPU reaches memory only
 *        through mappings, so each access then has a GPU address in Prepare.
 *        The core checks the references themselves.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__CheckAccesses(
    _In_    const struct GraphicsV3dSubmission* submission)
{
    uint32_t i;

    for (i = 0; i < submission->AccessCount; i++) {
        if (submission->Accesses[i].Object.Type != GraphicsObjectMapping) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

/**
 * @brief Join the two dependency lists into the job's one list, binning first.
 * The core has one list for the whole job, so the job waits for both lists
 * before binning starts. That is stronger ordering than the DRM structure
 * asks for, and it is always safe. A completion that is in both lists is
 * kept twice, which only costs a second fence reference.
 * @param dependenciesOut Room for GRAPHICS_MAX_JOB_DEPENDENCIES entries.
 * @param countOut Receives the number of joined entries.
 * @return OS_EOK, or OS_EINVALPARAMS when the lists together are longer than
 *         any service allows, or a list is missing its array. The core then
 *         checks the count against this service's own limit.
 */
static oserr_t
__JoinDependencies(
    _In_    const struct GraphicsV3dSubmission* submission,
    _Out_   struct GraphicsObjectRef*           dependenciesOut,
    _Out_   uint32_t*                           countOut)
{
    uint32_t binning = submission->BinningDependencyCount;
    uint32_t rendering = submission->RenderingDependencyCount;

    // Compare one at a time, so the sum cannot wrap.
    if (binning > GRAPHICS_MAX_JOB_DEPENDENCIES || rendering > GRAPHICS_MAX_JOB_DEPENDENCIES - binning) {
        return OS_EINVALPARAMS;
    }
    if ((binning != 0 && submission->BinningDependencies == NULL) ||
        (rendering != 0 && submission->RenderingDependencies == NULL)) {
        return OS_EINVALPARAMS;
    }
    if (binning != 0) {
        memcpy(dependenciesOut, submission->BinningDependencies, binning * sizeof(*dependenciesOut));
    }
    if (rendering != 0) {
        memcpy(&dependenciesOut[binning], submission->RenderingDependencies, rendering * sizeof(*dependenciesOut));
    }
    *countOut = binning + rendering;
    return OS_EOK;
}

/**
 * @brief The Prepare callback of command list jobs. It runs after the core
 *        resolved every reference, and turns the command list into GPU
 *        addresses before the hardware builds its job.
 * The device argument is the core's device. The hardware callbacks get the
 * device given with the extension instead.
 * @return OS_EOK with the hardware's job, OS_EINVALPARAMS when a list or a
 *         range does not fit its mapping, or the hardware's error.
 */
static oserr_t
__PrepareCommandList(
    _In_    void*                              device,
    _In_    const struct GraphicsJobResources* resources,
    _In_    const void*                        command,
    _Out_   void**                             preparedOut)
{
    const struct __PrepareInput*      input = command;
    const struct GraphicsV3dHardware* hardware = &input->Extension->Hardware;
    struct GraphicsV3dHardwareJob     job;
    oserr_t                           status;

    (void)device;
    status = GraphicsV3dResolveCommandList(input->Commands, &input->RegionAccesses, resources, &job);
    if (status != OS_EOK) {
        return status;
    }
    status = hardware->Ops->PrepareCommandList(hardware->Device, resources, &job, preparedOut);
    if (status != OS_EOK) {
        // Every check passed, so a client cannot cause this. Log it.
        WARNING("graphics-v3d: the hardware could not prepare a command list job (%i)", (int)status);
    }
    return status;
}

/**
 * The lists a common request points to. GraphicsV3dSubmit keeps them, so they
 * stay valid while the core reads the request.
 * Dependencies: The joined dependency list, binning first.
 * Mappings: The named mappings of a session job, one for each region at most.
 */
struct __RequestLists {
    struct GraphicsObjectRef Dependencies[GRAPHICS_MAX_JOB_DEPENDENCIES];
    struct GraphicsJobAccess Mappings[GraphicsV3dRegionCount];
};

/**
 * @brief Check the command list of a list job against its access list, and
 *        point the request at that list.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__CheckListJob(
    _In_    const struct GraphicsV3dSubmission* submission,
    _InOut_ struct GraphicsJobRequest*          request,
    _Out_   struct GraphicsV3dRegionAccesses*   regionAccessesOut)
{
    oserr_t status;

    // The core checks that the access list is not empty and not too long.
    // These checks read it, so they need the array.
    if (submission->AccessCount != 0 && submission->Accesses == NULL) {
        return OS_EINVALPARAMS;
    }
    status = __CheckAccesses(submission);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dCheckCommandList(
        &submission->Commands,
        submission->Accesses,
        submission->AccessCount,
        regionAccessesOut
    );
    if (status != OS_EOK) {
        return status;
    }
    request->Form = GraphicsJobFormList;
    request->Accesses = submission->Accesses;
    request->AccessCount = submission->AccessCount;
    return OS_EOK;
}

/**
 * @brief Check the command list of a session job, and point the request at
 *        the mappings its lists and tile ranges name. A session job uses
 *        every live mapping of the session, so its access list must be empty.
 *        The core counts the named mappings against MaxJobAccesses.
 * @param mappings Room for GraphicsV3dRegionCount entries.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__CheckSessionJob(
    _In_    const struct GraphicsV3dSubmission* submission,
    _Out_   struct GraphicsJobAccess*           mappings,
    _InOut_ struct GraphicsJobRequest*          request,
    _Out_   struct GraphicsV3dRegionAccesses*   regionAccessesOut)
{
    uint32_t mappingCount = 0;
    oserr_t  status;

    // Session jobs with an explicit list for shared buffers may come in a
    // later version. This one refuses them.
    if (submission->AccessCount != 0) {
        return OS_EINVALPARAMS;
    }
    status = GraphicsV3dNameRegionMappings(&submission->Commands, mappings, &mappingCount, regionAccessesOut);
    if (status != OS_EOK) {
        return status;
    }
    request->Form = GraphicsJobFormSession;
    request->Accesses = mappings;
    request->AccessCount = mappingCount;
    return OS_EOK;
}

/**
 * @brief Run the checks that need no lookup, then build the common request.
 * @param requestOut Receives the request, with its key. Its arrays point into
 *                   lists.
 * @param lists Room for the joined dependencies and the named mappings.
 * @param inputOut Receives what Prepare needs.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__BuildRequest(
    _In_    const struct GraphicsV3d*           extension,
    _In_    const struct GraphicsV3dSubmission* submission,
    _Out_   struct GraphicsJobRequest*          requestOut,
    _Out_   struct __RequestLists*              lists,
    _Out_   struct __PrepareInput*              inputOut)
{
    uint32_t dependencyCount;
    oserr_t  status;

    memset(requestOut, 0, sizeof(*requestOut));
    if (submission->Commands.Flags & GRAPHICS_V3D_FLAG_SESSION_JOB) {
        // On hardware that runs list jobs only, describe_gpu leaves feature
        // bit 9 clear, so the flag is one the client was told not to use. It
        // is refused like any other flag that is not defined for this service.
        if (extension->Hardware.Forms != GraphicsV3dListAndSessionJobs) {
            return OS_EINVALPARAMS;
        }
        status = __CheckSessionJob(submission, lists->Mappings, requestOut, &inputOut->RegionAccesses);
    } else {
        status = __CheckListJob(submission, requestOut, &inputOut->RegionAccesses);
    }
    if (status != OS_EOK) {
        return status;
    }
    status = __JoinDependencies(submission, lists->Dependencies, &dependencyCount);
    if (status != OS_EOK) {
        return status;
    }

    inputOut->Extension = extension;
    inputOut->Commands = &submission->Commands;
    requestOut->RequestId = submission->RequestId;
    requestOut->Context = submission->Context;
    requestOut->Dependencies = lists->Dependencies;
    requestOut->DependencyCount = dependencyCount;
    GraphicsV3dWriteKey(&submission->Commands, submission->BinningDependencyCount, requestOut->Key);
    return OS_EOK;
}

oserr_t
GraphicsV3dSubmit(
    _In_    struct GraphicsService*             service,
    _In_    const struct GraphicsV3d*           extension,
    _In_    const struct GraphicsCaller*        caller,
    _In_    const struct GraphicsSessionRef*    session,
    _In_    const struct GraphicsV3dSubmission* submission,
    _Out_   struct GraphicsObjectRef*           completionOut)
{
    struct GraphicsSessionInfo info;
    struct GraphicsJobRequest  request;
    struct __RequestLists      lists;
    struct __PrepareInput      input;
    oserr_t                    status;

    // Authenticate before looking at the command, so a caller without the
    // session learns nothing from the answer.
    status = GraphicsSessionQuery(service, caller, session, &info);
    if (status != OS_EOK) {
        return status;
    }
    status = __BuildRequest(extension, submission, &request, &lists, &input);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsJobSubmit(
        service,
        caller,
        session,
        &request,
        __PrepareCommandList,
        &input,
        completionOut
    );
}
