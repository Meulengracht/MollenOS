/**
 * Copyright, Philip Meulengracht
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
 */

#ifndef __GRAPHICS_JOB_H__
#define __GRAPHICS_JOB_H__

#include <ddk/graphics/buffer.h>

/**
 * Size of the retry key of a job, in bytes. The key holds the canonical
 * encoding of a typed command, and the core compares the real bytes, so two
 * different commands can never look the same. It must fit the largest command
 * of any typed extension. The V3D command list is the largest and needs 168
 * bytes. Each extension checks at compile time that its encoding fits.
 */
#define GRAPHICS_JOB_KEY_BYTES 168U

/**
 * How a job uses one buffer.
 * Read: The job reads the contents. It waits for the last writer, and a failed
 *       earlier writer makes the job fail.
 * Write: The job may read and change the contents. It waits for the last writer
 *        and all readers, and a failed earlier writer makes the job fail.
 * Overwrite: The job replaces the whole contents. It waits like Write, but a
 *            failed earlier writer does not make it fail.
 * When several accesses of one job reach the same storage, the core tracks them
 * as one access. Equal modes stay as they are. Different modes become Write,
 * because a mix of Read and Overwrite still needs the earlier contents.
 */
enum GraphicsAccessMode {
    GraphicsAccessRead = 1,
    GraphicsAccessWrite,
    GraphicsAccessOverwrite
};

/**
 * What a job counts as using.
 * List: The buffers and mappings its accesses name, with their modes.
 * Session: Every buffer that has a live GPU mapping in the session when the
 *          job is accepted, as a writer. A live mapping is one whose
 *          reference still resolves. A mapping created later is not used.
 *          The job starts after every earlier job of the session has ended,
 *          and every later job of the session starts after it has ended. A
 *          failed session job marks no buffer contents invalid, and a failed
 *          earlier writer of a buffer does not make a session job fail. Only
 *          an explicit dependency passes a failure on.
 * List is zero, so a request cleared with zeroes keeps the list form.
 */
enum GraphicsJobForm {
    GraphicsJobFormList = 0,
    GraphicsJobFormSession
};

/**
 * One object a job uses, as the client names it.
 * Object: A buffer reference, or a mapping reference. A mapping access also
 *         uses the mapped buffer.
 * Mode: How the job uses the bytes.
 */
struct GraphicsJobAccess {
    struct GraphicsObjectRef Object;
    enum GraphicsAccessMode  Mode;
};

/**
 * One access after the core resolved its reference. Prepare gets one entry for
 * each access of the request, in the client's order, without merging.
 * Storage: The backend's own storage object from GraphicsStorageOps.Create.
 * Size: Size of the buffer in bytes. Prepare checks its command's byte ranges
 *       against it, for example with GraphicsBufferRangeValid.
 * Mode: The mode the client gave for this access.
 * GpuAddress: For a mapping access, the fixed GPU address of the mapping.
 *             Zero for a buffer access.
 * BackendMapping: For a mapping access, the backend state returned by Bind.
 *                 NULL for a buffer access.
 * In a session job each entry is one of the named mappings, with Mode Write.
 */
struct GraphicsResolvedAccess {
    void*                   Storage;
    uint64_t                Size;
    enum GraphicsAccessMode Mode;
    uint64_t                GpuAddress;
    void*                   BackendMapping;
};

/**
 * Validated local inputs for a backend's typed preparation routine. Prepare
 * copies what it needs from the command and from these entries, because none
 * of them stay valid after Prepare returns. Prepare rejects a command that does
 * not fit the accesses, for example a byte range outside a buffer, and then
 * releases its partial allocations. No execution or storage access starts here.
 * The core keeps the context, every storage and every mapping valid until the
 * backend confirms that the job stopped and the job is destroyed.
 */
struct GraphicsJobResources {
    void*                                Context;
    const struct GraphicsResolvedAccess* Accesses;
    uint32_t                             AccessCount;
};

typedef oserr_t (*GraphicsPrepareJobFn)(
    _In_    void*                              device,
    _In_    const struct GraphicsJobResources* resources,
    _In_    const void*                        command,
    _Out_   void**                             preparedOut);

/**
 * One job as the client describes it. The arrays are read only during
 * GraphicsJobSubmit.
 * RequestId: Nonzero, and increasing over accepted jobs of the session.
 * Context: The context the job runs in. Jobs of one context run in request order.
 * Form: List or Session, see enum GraphicsJobForm.
 * Accesses: AccessCount entries, at least 1 and at most MaxJobAccesses. The
 *           command payload refers to them by position or by reference.
 *           List form: what the job uses.
 *           Session form: the mappings the command points the hardware at,
 *           each with mode Write. The core resolves them for Prepare only.
 *           They add nothing to what the job uses, which is already every
 *           live mapping of the session.
 * Dependencies: DependencyCount completion references of earlier jobs in the
 *               same session, at most MaxJobDependencies. May be NULL when the
 *               count is zero.
 * Key: A canonical description of the command made by the typed extension,
 *      GRAPHICS_JOB_KEY_BYTES long. It must cover every command field that the
 *      core does not compare itself, in a fixed byte order, with unused bytes
 *      set to zero and without uninitialized C padding. The core compares it
 *      to detect a changed retry. It neither interprets the key nor passes it
 *      to hardware.
 */
struct GraphicsJobRequest {
    uint64_t                        RequestId;
    struct GraphicsObjectRef        Context;
    enum GraphicsJobForm            Form;
    const struct GraphicsJobAccess* Accesses;
    uint32_t                        AccessCount;
    const struct GraphicsObjectRef* Dependencies;
    uint32_t                        DependencyCount;
    uint8_t                         Key[GRAPHICS_JOB_KEY_BYTES];
};

/**
 * @brief Accept one job after reserving every reference and the completion.
 *        A job that no earlier job of the session blocks, and whose
 *        dependencies have all ended, is handed to the backend's Start in the
 *        same call. Every other job starts in a later call of
 *        GraphicsServiceProgress. A job ends only in GraphicsServiceProgress.
 * @param service Serialized core with storage and job callbacks.
 * @param caller Authenticated caller.
 * @param session Active session reference.
 * @param request The job's references, accesses, dependencies and retry key.
 * @param prepare Trusted typed-extension callback, fixed for this backend.
 * @param command Extension-local command, read only during Prepare.
 * @param completionOut Receives a stable completion. Unchanged on failure.
 * @return OS_EOK means accepted, not executed. An identical retry returns the
 *         live completion without preparing twice. A retry that differs in the
 *         form, any access, mode, dependency, their order, the context or the
 *         key returns OS_EPROTOCOL. A released or old ID returns OS_ENOENT.
 *         OS_EINVALPARAMS means an unknown form, a list that is empty, too long
 *         or has an unknown mode, or a session job entry that is not a mapping
 *         with mode Write. OS_EBUSY means the job table is full or a buffer has
 *         CPU access. A session job also gets OS_EBUSY while any buffer of the
 *         session has a CPU interval. OS_ENOTSUPPORTED means a mapping access
 *         or a session job on a backend without memory callbacks. A rejected
 *         request uses no ID and leaves nothing behind.
 */
oserr_t
GraphicsJobSubmit(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare,
    _In_    const void*                      command,
    _Out_   struct GraphicsObjectRef*        completionOut);

/**
 * @brief Poll one immutable completion without running or waiting for backend work.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the completion.
 * @param completion Public completion reference.
 * @param resultOut Final job result only on OS_EOK; unchanged otherwise.
 * @return OS_EOK, OS_EINPROGRESS, or lookup error. Pending never cancels work.
 */
oserr_t
GraphicsCompletionPoll(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  completion,
    _Out_   oserr_t*                         resultOut);

/**
 * @brief Invalidate a public completion while keeping pending job references valid.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the completion.
 * @param completion Public reference, invalid immediately on success.
 * @return OS_EOK or lookup error. Dependencies already accepted remain valid.
 */
oserr_t
GraphicsCompletionRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  completion);

/**
 * @brief Advance ready jobs once, retry collection and finish waits whose
 *        answer is now known, on the serialized executor.
 * @param service Live core, including one draining disconnected/closing sessions.
 * @param now Current monotonic time in nanoseconds (see graphics/wait.h).
 *            Deadlines of waits are checked against it.
 * @return OS_EOK or first poll/cleanup error. A poll error does not prove stop:
 *         affected jobs, contexts and storage stay protected for a later attempt.
 *         Modules call this on backend progress/timer events, independently of
 *         clients. This function never waits and never allocates common storage.
 *         While a protocol is attached, call GraphicsProtocolProgress instead,
 *         which also sends the replies of the waits that ended.
 */
oserr_t
GraphicsServiceProgress(
    _InOut_ struct GraphicsService* service,
    _In_    uint64_t                now);

#endif
