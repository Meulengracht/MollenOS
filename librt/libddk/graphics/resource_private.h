/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_RESOURCE_PRIVATE_H__
#define __GRAPHICS_RESOURCE_PRIVATE_H__

#include <ddk/graphics/job.h>
#include <ddk/graphics/wait.h>
#include <os/buffer_access.h>
#include <ddk/graphics/progress_record_layout.h>

struct GraphicsSessionSlot;
struct GraphicsContextSlot;
struct GraphicsMappingSlot;

/**
 * libos access record of one CPU interval, with scratch for its single buffer.
 * A CPU interval begins only when no job uses the buffer, so it never captures
 * pending readers. Two dependency entries cover the last writer and one more.
 */
struct GraphicsAccess {
    OSBufferAccessJob_t Job;
    OSBufferAccessRequest_t Requests[1];
    OSBufferDependency_t Dependencies[2];
};

enum GraphicsCpuState {
    GraphicsCpuIdle,
    GraphicsCpuActive,
    // The caller has stopped touching its view; kernel/libos cleanup may retry.
    GraphicsCpuEnding
};

/** One CPU interval per buffer; its view is never a transferable capability. */
struct GraphicsCpuInterval {
    enum GraphicsCpuState State;
    struct GraphicsAccess Access;
    bool BackendActive;
    uint64_t Generation;
    void* Address;
    oserr_t Result;
};

enum GraphicsClientViewState {
    GraphicsClientViewNone,
    // A client view token exists. Its receiver can attach it until Revoke succeeds.
    GraphicsClientViewExported
};

/**
 * The client view of one buffer. A buffer has at most one.
 * Access: The access given in the token. A retry must ask for the same.
 * Token: The token from the backend's Export. A retry gets it again, and
 *        Revoke gets it back.
 */
struct GraphicsBufferClientView {
    enum GraphicsClientViewState  State;
    enum GraphicsClientViewAccess Access;
    GrantToken_t                  Token;
};

/**
 * Where the storage of a buffer came from.
 * Created: create_buffer made it, zeroed, in the service.
 * Imported: import_buffer attached storage that another process shared
 *           through a grant token. The buffer has no client view.
 */
enum GraphicsBufferOrigin {
    GraphicsBufferCreated = 0,
    GraphicsBufferImported
};

/**
 * The token an imported buffer was attached from. A repeated import is
 * compared with it, a second import of the same export ID is refused by it,
 * and open_progress finds the buffer of a display image through it. Kept
 * while the buffer has storage, and cleared when the
 * storage is destroyed, so the secret does not stay in memory.
 * ExportGlobalHandleID: The kernel record of the token export.
 * Secret: The 16 secret bytes of the token.
 */
struct GraphicsBufferImport {
    uuid_t  ExportGlobalHandleID;
    uint8_t Secret[16];
};

/**
 * Public lifetime is independent of accepted jobs and deferred CPU cleanup.
 * PendingJobs: Accepted list jobs that name this buffer, directly or through
 *              its mapping. Session jobs are counted by the mapping's serial
 *              numbers instead (see GraphicsMappingSlot).
 * Mapping: The bound mapping, NULL when BoundMappings is zero. A buffer has at
 *          most one bound mapping, so this is the one BoundMappings counts.
 * Cpu.State: Changed only through GraphicsSetCpuState, which keeps the
 *            session's CpuIntervals count.
 * Origin, Import: Where the storage came from, and for an imported buffer the
 *                 token it was attached from. Valid while Storage is set.
 */
struct GraphicsBufferSlot {
    bool Public;
    enum GraphicsBufferOrigin Origin;
    struct GraphicsBufferImport Import;
    uint64_t Generation;
    uint64_t CreationId;
    uint64_t Size;
    uint32_t PendingJobs;
    // Number of GPU mappings that are still bound. Storage is kept until zero.
    uint32_t BoundMappings;
    struct GraphicsMappingSlot* Mapping;
    void* Storage;
    void* ReservationStorage;
    OSBufferReservation_t Reservation;
    struct GraphicsCpuInterval Cpu;
    // Storage is kept until a client view token that was handed out is revoked.
    struct GraphicsBufferClientView ClientView;
};

enum GraphicsMappingState {
    GraphicsMappingFree,
    // The public reference resolves, and the buffer is bound at Address.
    GraphicsMappingActive,
    // The public reference is gone. The buffer stays bound until Unbind succeeds.
    GraphicsMappingUnbinding
};

/**
 * One buffer bound into the GPU address space at a fixed address.
 * Buffer: The bound buffer slot. Its storage stays alive while this mapping is
 *         counted in the slot's BoundMappings.
 * BufferRef: The public buffer reference given at creation. It is kept for
 *            queries and for checking creation retries. It stops resolving once
 *            the buffer itself is released.
 * BackendMapping: Backend state returned by Bind and passed back to Unbind.
 * PendingJobs: Accepted list jobs that name this mapping. Unbind waits until
 *              it is zero.
 * SessionJobsAtBind: The session's SessionJobsAccepted when the mapping was
 *                    bound. Session jobs with a larger serial number use it.
 * SessionJobsAtRelease: The session's SessionJobsAccepted when the mapping
 *                       left the Active state. Session jobs with a larger
 *                       serial number do not use it. Only valid once the
 *                       mapping is Unbinding.
 * A session job uses the mapping when it was accepted while the mapping was
 * Active. GraphicsMappingSessionUses counts those that are still pending, and
 * Unbind also waits until that count is zero.
 */
struct GraphicsMappingSlot {
    enum GraphicsMappingState  State;
    uint64_t                   Generation;
    uint64_t                   CreationId;
    struct GraphicsBufferSlot* Buffer;
    struct GraphicsObjectRef   BufferRef;
    uint64_t                   Address;
    uint64_t                   Length;
    void*                      BackendMapping;
    uint32_t                   PendingJobs;
    uint64_t                   SessionJobsAtBind;
    uint64_t                   SessionJobsAtRelease;
};

enum GraphicsJobState {
    GraphicsJobFree,
    GraphicsJobWaiting,
    GraphicsJobRunning,
    // Hardware access ended; dependency publication/notification still must finish.
    GraphicsJobFinishing,
    GraphicsJobComplete
};

/**
 * One access of a job after its reference was resolved.
 * Request: The access as the client gave it. Kept to compare retries.
 * Buffer: The buffer slot whose storage the access reaches.
 * Mapping: The mapping slot for a mapping access, NULL for a buffer access.
 */
struct GraphicsJobAccessRecord {
    struct GraphicsJobAccess    Request;
    struct GraphicsBufferSlot*  Buffer;
    struct GraphicsMappingSlot* Mapping;
};

/**
 * Arrays of one job table entry. They are carved out of service storage at
 * setup and keep their place for the life of the service. Clearing an entry
 * keeps them.
 * Accesses: MaxJobAccesses records.
 * Dependencies: MaxJobDependencies completion references, as the client gave
 *               them. Kept to compare retries.
 * DependencyFences: One fence reference for each dependency that was still
 *                   pending at admission. Zero for a dependency that had
 *                   already ended, and zero again once progress released it.
 * Scratch: libos request and dependency arrays for this job's accesses.
 */
struct GraphicsJobArrays {
    struct GraphicsJobAccessRecord* Accesses;
    struct GraphicsObjectRef*       Dependencies;
    OSFenceReference_t*             DependencyFences;
    OSBufferAccessScratch_t         Scratch;
};

/**
 * One accepted job and its completion.
 * Public: The completion reference still resolves for the client.
 * Form, RequestId, ContextRef, Key, Prepare, AccessCount and DependencyCount,
 * with the arrays, hold the request so a retry can be compared field by field.
 * In a session job the access records are the named mappings.
 * SessionSerial: For a session job, its number among the session jobs of the
 *                session, counted from 1 in the order they were accepted.
 *                Zero for a list job.
 * Context: The context slot. It counts this job in PendingJobs.
 * DependencyResult: First failure among explicit dependencies, or OS_EOK.
 * Access: libos record that orders this job against other uses of its buffers.
 *         A session job publishes on the session reservation instead.
 * Completion: Consumer reference to the job's completion fence.
 * Result: Final job result, set when the job stops.
 */
struct GraphicsJobSlot {
    enum GraphicsJobState       State;
    enum GraphicsJobForm        Form;
    bool                        Public;
    uint64_t                    Generation;
    uint64_t                    RequestId;
    uint64_t                    SessionSerial;
    struct GraphicsObjectRef    ContextRef;
    uint8_t                     Key[GRAPHICS_JOB_KEY_BYTES];
    GraphicsPrepareJobFn        Prepare;
    struct GraphicsContextSlot* Context;
    uint32_t                    AccessCount;
    uint32_t                    DependencyCount;
    struct GraphicsJobArrays    Arrays;
    oserr_t                     DependencyResult;
    void*                       BackendJob;
    OSBufferAccessJob_t         Access;
    OSFenceReference_t          Completion;
    oserr_t                     Result;
};

enum GraphicsWaitState {
    GraphicsWaitFree,
    // Registered. The protocol layer keeps the request until the wait finishes.
    GraphicsWaitPending,
    // Answer decided. The entry stays until GraphicsWaitTake hands it over.
    GraphicsWaitFinished
};

/**
 * One wait of a client on a completion, on a buffer or on the jobs of its
 * session. A wait holds no fence and adds to no count. It only reads table
 * entries, so it can never keep a job, a buffer, a session or the service
 * alive.
 * Target: What the wait is on. It decides which of Job, Buffer and RequestId
 *         is set.
 * Job: The job table entry of a completion wait. NULL otherwise.
 * Buffer: The buffer table entry of a buffer wait. NULL otherwise.
 * RequestId: For a wait on jobs, the highest request ID it covers. Zero
 *            otherwise.
 * Generation: Generation of the target when the wait was registered. Another
 *             generation means the entry was released and used again. Not
 *             used for a wait on jobs, which names no table entry.
 * Deadline: Absolute monotonic time in nanoseconds, or GRAPHICS_WAIT_NO_DEADLINE.
 * Answer: The final answer. Set when the wait moves to Finished.
 */
struct GraphicsWaitSlot {
    enum GraphicsWaitState     State;
    enum GraphicsWaitTarget    Target;
    struct GraphicsJobSlot*    Job;
    struct GraphicsBufferSlot* Buffer;
    uint64_t                   RequestId;
    uint64_t                   Generation;
    uint64_t                   Deadline;
    struct GraphicsWaitAnswer  Answer;
};

enum GraphicsProgressReaderState {
    GraphicsProgressReaderNone,
    // A read-only token exists. Its receiver can attach it until Revoke succeeds.
    GraphicsProgressReaderExported
};

/**
 * The token of a progress record that one reader session got with
 * open_progress. A record has one entry for each session slot of the
 * service, at the index of the reader's slot, so each reader has its own
 * token and no reader can take the place of another.
 * Token: The read-only token from the client view callbacks. The reader
 *        gets it again on a repeat, and Revoke gets it back. A reader's
 *        session slot is freed only after every one of its tokens was
 *        revoked, so the entry always belongs to the session that holds the
 *        slot now.
 */
struct GraphicsProgressReader {
    enum GraphicsProgressReaderState State;
    GrantToken_t                     Token;
};

enum GraphicsProgressSlotState {
    GraphicsProgressSlotNone,
    // The storage exists and the service writes the record.
    GraphicsProgressSlotLive,
    // The final state is written. Reader tokens, CPU access and the storage
    // are let go of in that order, and a failed step is tried again.
    GraphicsProgressSlotEnding
};

/**
 * Whether a fault of a record was logged: "EndedThrough would shrink", or a
 * failed wake of the record's readers. Each is logged once for each record,
 * because it could otherwise repeat on every progress pass.
 */
enum GraphicsProgressFaultLog {
    GraphicsProgressFaultNotLogged,
    GraphicsProgressFaultLogged
};

/**
 * The progress record of one session (R1 of docs/display-render-wait-design.md).
 * Made at the session's first import, and kept until the session closes.
 * Storage: Storage from the storage callbacks, one record rounded up to a page.
 * Record: The service's pointer into Storage from BeginCpu, for writing. The
 *         CPU access stays open for the whole life of the record. NULL once
 *         EndCpu succeeded.
 * RecordState, Changes, AcceptedThrough, EndedThrough: The values last
 *     stored in the record. The service compares with them and never reads the shared page
 *     back, which is uncached on the Raspberry Pi.
 * ShrinkLog: Whether a smaller EndedThrough was already logged.
 * WakeLog: Whether a failed wake of the readers was already logged.
 * Readers: Service-wide MaxSessions entries, one for each reader session slot.
 */
struct GraphicsSessionProgress {
    enum GraphicsProgressSlotState State;
    void*                          Storage;
    GraphicsProgressRecord_t*      Record;
    enum GraphicsProgressState     RecordState;
    uint32_t                       Changes;
    uint64_t                       AcceptedThrough;
    uint64_t                       EndedThrough;
    enum GraphicsProgressFaultLog  ShrinkLog;
    enum GraphicsProgressFaultLog  WakeLog;
    struct GraphicsProgressReader* Readers;
};

/**
 * Bounded per-session tables and independent monotonic request sequences.
 * SessionReservation: libos reservation that only session jobs publish on,
 *                     always as Overwrite. It gives a session job the same
 *                     publish, poll and finish path as a list job. The order
 *                     of session jobs comes from progress, not from it.
 * SessionReservationStorage: Storage of SessionReservation.
 * SessionJobsAccepted: Serial number of the newest accepted session job, zero
 *                      before the first one.
 * SessionJobsEnded: Serial number of the newest session job that is complete.
 *                   Session jobs end in serial order, so every session job
 *                   with a larger serial number is still pending.
 * Both counters only grow, also across sessions that use this slot. A slot is
 * opened again only after all its jobs ended and all its mappings were
 * unbound, so no stamp of an earlier session remains to compare with.
 * CpuIntervals: Buffers of the session whose CPU interval is not Idle. A
 *               session job is refused while it is nonzero.
 * Progress: The session's progress record. Its Readers array stays assigned
 *           to the slot for the life of the service.
 */
struct GraphicsSessionResources {
    struct GraphicsBufferSlot* Buffers;
    struct GraphicsJobSlot* Jobs;
    // __GraphicsMappingCapacity entries with memory callbacks, otherwise NULL.
    struct GraphicsMappingSlot* Mappings;
    // __GraphicsWaitCapacity entries, part of the service-wide wait table.
    struct GraphicsWaitSlot* Waits;
    uint64_t LastBufferCreationId;
    uint64_t LastSubmissionId;
    uint64_t LastMappingCreationId;
    uint64_t Bytes;
    void* SessionReservationStorage;
    OSBufferReservation_t SessionReservation;
    uint64_t SessionJobsAccepted;
    uint64_t SessionJobsEnded;
    uint32_t CpuIntervals;
    struct GraphicsSessionProgress Progress;
};

/**
 * All common storage, allocated at setup. Private libos storage is never mapped
 * writable into graphics clients.
 * JobAccesses, JobDependencies, JobDependencyFences, JobRequests and
 * JobBufferDependencies: Backing arrays for every job entry's GraphicsJobArrays.
 * PrepareAccesses and PublishRequests: Scratch for the one admission that runs
 * at a time on the serialized executor. MaxJobAccesses entries each.
 * Waits: The wait table of all sessions. A wait index points into it.
 * ProgressReaders: MaxSessions reader entries for each session's progress
 *                  record. NULL when the service has no progress records.
 */
struct GraphicsResourceStorage {
    struct GraphicsBufferSlot*      Buffers;
    struct GraphicsJobSlot*         Jobs;
    struct GraphicsMappingSlot*     Mappings;
    struct GraphicsWaitSlot*        Waits;
    struct GraphicsJobAccessRecord* JobAccesses;
    struct GraphicsObjectRef*       JobDependencies;
    OSFenceReference_t*             JobDependencyFences;
    OSBufferAccessRequest_t*        JobRequests;
    OSBufferDependency_t*           JobBufferDependencies;
    struct GraphicsResolvedAccess*  PrepareAccesses;
    OSBufferAccessRequest_t*        PublishRequests;
    struct GraphicsProgressReader*  ProgressReaders;
    void*                           PoolStorage;
    OSFencePool_t                   Pool;
};

/**
 * @brief Check that resource limits and callback tables describe a usable backend.
 * @param info Device configuration, with zero resource limits for contexts only.
 * @param backend Callback configuration.
 * @return True only for a complete, bounded configuration.
 */
bool
GraphicsValidResources(
    _In_    const struct GraphicsDeviceInfo* info,
    _In_    const struct GraphicsBackend*    backend);

/**
 * @brief Allocate all common job, reservation and fence storage at service setup.
 * @param service Core with sessions/configuration already initialized.
 * @return OS_EOK or allocation/initialization error; Destroy handles partial setup.
 */
oserr_t
GraphicsResourcesInitialize(
    _InOut_ struct GraphicsService* service);

/**
 * @brief Free common storage after every backend object has been released.
 * @param service Fully drained core, or partially initialized core with no clients.
 */
void
GraphicsResourcesDestroy(
    _InOut_ struct GraphicsService* service);

/**
 * @brief Retry detached buffer/completion cleanup and unfinished CPU publication.
 * @param service Serialized core.
 * @param session Session table entry, possibly free or closing.
 * @return OS_EOK or first retryable cleanup error.
 */
oserr_t
GraphicsCollectResources(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Drop public references and collect resources without cancelling work.
 * @param service Serialized core.
 * @param session Closing session.
 * @return OS_EOK when drained, OS_EBUSY while jobs run, or cleanup error.
 */
oserr_t
GraphicsCloseResources(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Find a public buffer within a previously authenticated session.
 * @param service Serialized core.
 * @param session Resolved session.
 * @param reference Untrusted typed reference.
 * @param bufferOut Receives the buffer on success.
 * @return OS_EOK or OS_ENOENT.
 */
oserr_t
GraphicsFindBuffer(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsBufferSlot**     bufferOut);

/**
 * @brief Count an accepted job on its context and on every buffer and mapping
 *        it uses. Each buffer and mapping counts a list job once, however many
 *        accesses reach it. These counts keep storage, mappings and the context
 *        alive while the job can still use them. A session job counts only on
 *        its context. Its serial number already keeps every mapping it uses,
 *        see GraphicsMappingSessionUses.
 * @param job Job whose context and accesses are resolved.
 */
void
GraphicsJobAddUses(
    _InOut_ struct GraphicsJobSlot* job);

/**
 * @brief Try to start a job right after it was accepted, so it does not wait
 *        for the next progress call. The job starts when no earlier job of
 *        the session blocks it and everything it depends on has ended. In any
 *        other case it stays Waiting, and progress starts it later. A failed
 *        dependency or a start that the backend rejects moves the job to
 *        Finishing with that error, and the next progress call finishes it.
 * @param service Serialized core.
 * @param session Session of the job.
 * @param job Job that GraphicsJobAddUses has counted.
 * @return OS_EOK, also while the job keeps waiting, or the error of a
 *         dependency poll. The job then stays Waiting, and progress polls
 *         again and reports the error.
 */
oserr_t
GraphicsJobStartAccepted(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job);

/**
 * @brief Undo exactly the counts of GraphicsJobAddUses after the job ended.
 *        For a session job, record that it ended in SessionJobsEnded.
 * @param session Session of the job.
 * @param job Job that was counted by GraphicsJobAddUses.
 */
void
GraphicsJobDropUses(
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job);

/**
 * @brief Count the pending session jobs that use a mapping.
 * A session job uses the mappings that were Active when it was accepted. Its
 * serial number is then above SessionJobsAtBind and, for a released mapping,
 * at or below SessionJobsAtRelease. It is pending while its serial number is
 * above the session's SessionJobsEnded.
 * @param session Session of the mapping.
 * @param mapping Mapping table entry that is Active or Unbinding.
 * @return Number of pending session jobs that use the mapping.
 */
uint32_t
GraphicsMappingSessionUses(
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsMappingSlot* mapping);

/**
 * @brief Count the pending session jobs that use a buffer, through its bound
 *        mapping.
 * @param session Session of the buffer.
 * @param buffer Buffer table entry.
 * @return Number of pending session jobs that use the buffer. Zero for a
 *         buffer without a bound mapping.
 */
uint32_t
GraphicsBufferSessionUses(
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsBufferSlot*  buffer);

/**
 * @brief Change the state of a buffer's CPU interval and keep the session's
 *        CpuIntervals count in step. Every change of Cpu.State goes through
 *        here, so the count is always the number of buffers whose interval
 *        is not Idle.
 * @param session Session of the buffer.
 * @param buffer Buffer whose interval changes.
 * @param state New state.
 */
void
GraphicsSetCpuState(
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsBufferSlot*  buffer,
    _In_    enum GraphicsCpuState       state);

/**
 * @brief Find a public completion in a previously authenticated session.
 * @param service Serialized core.
 * @param session Resolved session.
 * @param reference Untrusted typed reference.
 * @param jobOut Receives the accepted job record on success.
 * @return OS_EOK or OS_ENOENT.
 */
oserr_t
GraphicsFindCompletion(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsJobSlot**        jobOut);

/**
 * @brief Read the final state of an accepted job.
 * @param service Serialized core.
 * @param job Job table entry, public or not.
 * @param resultOut Receives the job result on OS_EOK only.
 * @return OS_EINPROGRESS until the job is complete, including its common
 *         cleanup. Then the fence pool's answer: OS_EOK with the result, or a
 *         pool error.
 */
oserr_t
GraphicsCompletionResult(
    _In_    struct GraphicsService* service,
    _In_    struct GraphicsJobSlot* job,
    _Out_   oserr_t*                resultOut);

/**
 * @brief Finish every pending wait of a session whose answer is now known.
 * The rules are those of GraphicsCompletionWait: a released reference gives
 * OS_ENOENT, an ended target gives its result, and a passed deadline gives
 * OS_ETIMEOUT. Progress calls this for every session. Releasing a completion
 * or a buffer and closing a session call it for that session, so their waits
 * end at once.
 * @param service Serialized core.
 * @param session Session table entry, possibly free or closing.
 */
void
GraphicsCheckWaits(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief End the waits of a session whose client disconnected.
 * Pending waits finish with OS_ENOTCONNECTED. Every wait of the session,
 * pending or finished, is marked so that no reply is sent. The protocol layer
 * still frees each kept request when it takes the answer.
 * @param service Serialized core.
 * @param session Session of the disconnected endpoint.
 */
void
GraphicsEndWaitsWithoutReply(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Compute the request ID up to which every job of a session has ended.
 * One scan of the job table, with the same idea of pending as wait_jobs: a
 * job is pending until it is Complete, whatever its result.
 * @param service Serialized core.
 * @param session Session table entry.
 * @return The request ID just below the lowest pending job, or
 *         LastSubmissionId when no job is pending. wait_jobs answers OS_EOK
 *         for a request ID exactly when it is at or below this value.
 */
uint64_t
GraphicsJobsEndedThrough(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session);

/**
 * @brief Find the live import of a token in any session of the service.
 * An import is live while its buffer has storage, also after the client
 * released the buffer and a job or a mapping still keeps it. Only the export
 * ID is compared. The caller compares the secret where it matters.
 * @param service Serialized core.
 * @param exportId ExportGlobalHandleID of the token.
 * @param sessionOut Receives the importing session. Unchanged on failure.
 * @param bufferOut Receives the buffer slot. Unchanged on failure.
 * @return OS_EOK, or OS_ENOENT when no buffer with storage was imported from
 *         that export.
 */
oserr_t
GraphicsFindImport(
    _In_    struct GraphicsService*      service,
    _In_    uuid_t                       exportId,
    _Out_   struct GraphicsSessionSlot** sessionOut,
    _Out_   struct GraphicsBufferSlot**  bufferOut);

/**
 * @brief Make the progress record of a session before its first import.
 * Does nothing when the session has a record, or when the service has no
 * progress records (no feature bit 4). The record starts Open with the
 * session's current values.
 * @param service Serialized core.
 * @param session Active session that is about to import a buffer.
 * @return OS_EOK, or the error of Create or BeginCpu with nothing left behind.
 */
oserr_t
GraphicsProgressRecordMake(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Store the session's newest accepted request ID and the request ID up
 *        to which every job ended in its record, when they changed. Each
 *        value is stored with release order, then Changes grows by one with
 *        release order. Does nothing for a session without a live record.
 * Admission calls this before it answers an accepted job, and progress after
 * each pass. Nothing else changes which jobs are pending.
 * @param service Serialized core.
 * @param session Session table entry, possibly free or closing.
 */
void
GraphicsProgressRecordUpdate(
    _In_    struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Mark every live record Stopped. GraphicsServiceDestroy calls this
 *        once it has set Stopping. Stopped is final: a session that closes
 *        later keeps it.
 * @param service Stopping core.
 */
void
GraphicsProgressRecordsStop(
    _InOut_ struct GraphicsService* service);

/**
 * @brief Let go of everything a closing session holds for progress records:
 *        the tokens it got as a reader of any record, then its own record.
 * Its own record gets its final values and the state Closed (Stopped in a
 * stopping service) first, then the reader tokens of every session are
 * revoked, CPU access ends and the storage is destroyed. The caller calls
 * this only when every job of the session has ended.
 * @param service Serialized core.
 * @param session Closing session without pending jobs.
 * @return OS_EOK when nothing is left, or the first Revoke, EndCpu or Destroy
 *         error. The failed step and the steps after it are tried again on
 *         the next call.
 */
oserr_t
GraphicsCloseProgress(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Find an active mapping within a previously authenticated session.
 * @param service Serialized core.
 * @param session Resolved session.
 * @param reference Untrusted typed reference.
 * @param mappingOut Receives the mapping on success. Unchanged on failure.
 * @return OS_EOK, OS_ENOTSUPPORTED when the backend has no memory callbacks,
 *         or OS_ENOENT.
 */
oserr_t
GraphicsFindMapping(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsMappingSlot**    mappingOut);

/**
 * @brief Unbind every released mapping that no job uses.
 * Collection calls this before it destroys buffers, because a buffer's storage
 * may only be destroyed after its last mapping is unbound.
 * @param service Serialized core.
 * @param session Session table entry, possibly free or closing.
 * @return OS_EOK, or the first Unbind error. Failed mappings stay Unbinding and
 *         are tried again on the next collection.
 */
oserr_t
GraphicsCollectMappings(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Remove every public mapping reference of a closing session.
 * The mappings stay bound until GraphicsCollectMappings unbinds them.
 * @param service Serialized core.
 * @param session Closing session.
 */
void
GraphicsCloseMappings(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Revoke the client view token of every buffer whose public reference is gone.
 * Collection calls this before it destroys buffers, because a buffer's storage
 * may only be destroyed after its client view token has been revoked.
 * @param service Serialized core.
 * @param session Session table entry, possibly free or closing.
 * @return OS_EOK, or the first Revoke error. A buffer whose Revoke failed keeps
 *         its token and its storage, and the next collection tries again.
 */
oserr_t
GraphicsCollectClientViews(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Publish one-buffer dependencies using preallocated libos scratch.
 * @param service Serialized core with a private fence pool.
 * @param buffer Live buffer reservation.
 * @param mode Read, partial write or full overwrite.
 * @param completion Taken producer reference, moved into access on success.
 * @param access Empty scratch record; kept valid until Finish succeeds.
 * @return OS_EOK or libos publication error with no access published.
 */
oserr_t
GraphicsPublishAccess(
    _In_    struct GraphicsService*    service,
    _In_    struct GraphicsBufferSlot* buffer,
    _In_    enum OSBufferAccessMode    mode,
    _InOut_ OSFenceReference_t*   completion,
    _InOut_ struct GraphicsAccess*     access);

/**
 * @brief Retry an interval whose caller has stopped touching the CPU view.
 * @param service Serialized core with live backend callbacks.
 * @param session Session of the buffer.
 * @param buffer Buffer in Ending state, or Idle for a harmless repeated attempt.
 * @return OS_EOK after backend access and libos publication end; otherwise the
 *         entire interval remains available for retry. Never ends Active access.
 */
oserr_t
GraphicsFinishCpuAccess(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsBufferSlot*  buffer);

#endif
