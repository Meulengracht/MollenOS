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
 * Opaque handle wrapper for shared-memory CPU sessions, DMA contexts, DMA
 * mappings, and DMA region sessions. Serializes system calls per handle and
 * drives cleanup when a handle closes or its process exits.
 */

#ifndef __SHM_RECORD_H__
#define __SHM_RECORD_H__

#include <os/osdefs.h>
#include <os/types/async.h>

struct SHMAccessBeginParameters;
struct SHMAccessEndParameters;
DECL_STRUCT(SHMRecord);

/**
 * @brief Identifies which kernel resource a SHMRecord wraps.
 *
 * Allows callers across translation units to validate a handle's resource type
 * without sharing static SHMRecordOps_t tables or cross-file predicates.
 */
enum SHMRecordKind {
    SHMRecordKindCustom = 0,
    SHMRecordKindCpuAccess,
    SHMRecordKindCpuRegionSession,
    SHMRecordKindDeviceContext,
    SHMRecordKindDeviceMapping,
    SHMRecordKindDeviceRegionSession
};

/**
 * @brief Callbacks for a kernel handle of type HandleTypeSHMAccess.
 *
 * Kind identifies the wrapped resource type for cross-module lookup via
 * SHMRecordBeginKind and SHMRecordHasKind.
 *
 * Release runs when user code explicitly closes the handle. Returning an error
 * leaves the object alive so the caller can try closing it again.
 * Cleanup runs when setup or handle publication fails, when the last handle
 * reference drops, or when every thread in the process group exits. It must
 * either free the object or lock its memory range until the hardware stops.
 *
 * Both Release and Cleanup control the record's object slot while they run.
 * They must clear it with SHMRecordDetachObject before destroying the object,
 * and restore whatever survives with SHMRecordAttachObject so a later retry
 * can find it. A resource whose teardown can be interrupted and retried leaves
 * the object set until it is unlinked, and clears it itself.
 *
 * Begin and End can be NULL if the resource does not support range access.
 * Keep Ops valid in memory for as long as the record lives.
 *
 * CancelOperation is optional. It runs during process shutdown when a thread
 * was interrupted inside a blocked system call (such as waiting for a busy
 * memory range). It runs after all threads in the process group have stopped,
 * even if Object is NULL. Returning an error leaves PendingOperation set and
 * keeps the record alive, so Cleanup never frees memory that might still be in
 * use by hardware or a stalled wait.
 */
typedef struct SHMRecordOps {
    enum SHMRecordKind Kind;
    oserr_t (*Release)(SHMRecord_t*);
    oserr_t (*Cleanup)(SHMRecord_t*);
    oserr_t (*Begin)(SHMRecord_t*, const struct SHMAccessBeginParameters*, OSAsyncContext_t*);
    oserr_t (*End)(SHMRecord_t*, const struct SHMAccessEndParameters*);
    oserr_t (*CancelOperation)(SHMRecord_t*);
} SHMRecordOps_t;

/**
 * @brief Returns the kernel handle ID backing a record.
 *
 * @param record Record created by SHMRecordCreate.
 * @return The HandleTypeSHMAccess UUID for record.
 */
KERNELAPI uuid_t KERNELABI
SHMRecordGetHandle(
    _In_ const SHMRecord_t* record);

/**
 * @brief Takes the object out of a record before it is destroyed.
 *
 * Clears the object slot so the record never points at an object that is being
 * freed. Pair this with SHMRecordAttachObject once the destroy call returns.
 *
 * @param record Record in the Updating state.
 * @return The object that was stored in the record, or NULL if it had none.
 */
KERNELAPI void* KERNELABI
SHMRecordDetachObject(
    _In_ SHMRecord_t* record);

/**
 * @brief Puts back whatever is left of an object after a destroy attempt.
 *
 * @param record Record in the Updating state.
 * @param object The object pointer left by the destroy call. NULL if the
 *               object was destroyed.
 */
KERNELAPI void KERNELABI
SHMRecordAttachObject(
    _In_     SHMRecord_t* record,
    _In_Opt_ void*        object);

/**
 * @brief Checks whether a record wraps a specific resource kind.
 *
 * @param record Record to inspect, or NULL.
 * @param kind   Expected SHMRecordKind value.
 * @return True if record and its Ops table are non-NULL and match kind.
 */
KERNELAPI bool KERNELABI
SHMRecordHasKind(
    _In_Opt_ const SHMRecord_t* record,
    _In_     enum SHMRecordKind kind);

/**
 * @brief Reports whether a record is currently in the Updating state.
 *
 * @param record Record to inspect.
 * @return True if State is SHMRecordUpdating.
 */
KERNELAPI bool KERNELABI
SHMRecordIsUpdating(
    _In_ const SHMRecord_t* record);

/**
 * @brief Publishes a newly constructed record by moving it from Updating to Idle.
 *
 * Call this only after setup and copying the handle back to user space succeed.
 * Once published, another system call may begin using or closing the handle.
 *
 * @param record Record in the Updating state.
 */
KERNELAPI void KERNELABI
SHMRecordPublish(
    _In_ SHMRecord_t* record);

/**
 * @brief Returns the wrapped object pointer stored in a record.
 *
 * @param record Record held exclusively by the caller.
 * @return The wrapped object pointer, or NULL if none is attached.
 */
KERNELAPI void* KERNELABI
SHMRecordGetObject(
    _In_ const SHMRecord_t* record);

/**
 * @brief Returns the in-flight operation pointer stored on a record.
 *
 * @param record Record held exclusively by the caller or during exit cleanup.
 * @return The pending operation pointer, or NULL if none is attached.
 */
KERNELAPI void* KERNELABI
SHMRecordGetPendingOperation(
    _In_ const SHMRecord_t* record);

/**
 * @brief Updates the in-flight operation pointer stored on a record.
 *
 * @param record    Record held exclusively by the caller or during exit cleanup.
 * @param operation Active operation token, or NULL to clear it.
 */
KERNELAPI void KERNELABI
SHMRecordSetPendingOperation(
    _In_     SHMRecord_t* record,
    _In_Opt_ void*        operation);

/**
 * @brief Creates a new record in the Updating state with its initial handle reference.
 *
 * Store the object in the record during setup, and call SHMRecordPublish only
 * after copying the handle ID back to user space succeeds. If setup or copying
 * fails, call SHMRecordCleanup and SHMRecordRemove.
 *
 * @param ops       Static callbacks for this resource type.
 * @param recordOut Receives the new record on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL arguments, or OS_EOOM
 *         if allocation fails.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordCreate(
    _In_  const SHMRecordOps_t* ops,
    _Out_ SHMRecord_t**         recordOut);

/**
 * @brief Looks up a handle, takes a reference for this call, and marks it Updating.
 *
 * @param handle    Kernel handle of type HandleTypeSHMAccess.
 * @param ops       Expected callback table, or NULL to accept any SHM access resource.
 * @param recordOut Receives the record pointer until SHMRecordEnd or release.
 * @return OS_EOK, OS_ENOENT if closed, OS_EINVALPARAMS if invalid or wrong type,
 *         or OS_EBUSY if another call is already using this record.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordBegin(
    _In_     uuid_t                handle,
    _In_Opt_ const SHMRecordOps_t* ops,
    _Out_    SHMRecord_t**         recordOut);

/**
 * @brief Looks up a handle by resource kind, takes a reference, and marks it Updating.
 *
 * Validates record->Ops->Kind against kind before transitioning the record to
 * SHMRecordUpdating. Use this across translation units when the caller does not
 * have access to the target resource's static SHMRecordOps_t table.
 *
 * @param handle    Kernel handle of type HandleTypeSHMAccess.
 * @param kind      Expected SHMRecordKind value.
 * @param recordOut Receives the record pointer until SHMRecordEnd or release.
 * @return OS_EOK, OS_ENOENT if closed, OS_EINVALPARAMS if invalid or wrong kind,
 *         or OS_EBUSY if another call is already using this record.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordBeginKind(
    _In_  uuid_t             handle,
    _In_  enum SHMRecordKind kind,
    _Out_ SHMRecord_t**      recordOut);

/**
 * @brief Invokes the record's Begin callback if supported.
 *
 * @param record     Record in the Updating state.
 * @param parameters Access begin parameters copied from user space.
 * @param async      Optional async context for blocking waits.
 * @return OS_EINVALPARAMS if Ops->Begin is NULL, otherwise the callback result.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordDispatchBegin(
    _In_     SHMRecord_t*                           record,
    _In_     const struct SHMAccessBeginParameters* parameters,
    _In_Opt_ OSAsyncContext_t*                      async);

/**
 * @brief Invokes the record's End callback if supported.
 *
 * @param record     Record in the Updating state.
 * @param parameters Access end parameters.
 * @return OS_EINVALPARAMS if Ops->End is NULL, otherwise the callback result.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordDispatchEnd(
    _In_ SHMRecord_t*                         record,
    _In_ const struct SHMAccessEndParameters* parameters);

/**
 * @brief Returns a record to Idle and drops the reference from SHMRecordBegin.
 *
 * When a blocking wait hands off to a kernel worker thread (returning OS_EFORKED),
 * that worker thread calls this once it finishes. Never call this after
 * SHMRecordRemove has removed the handle.
 *
 * @param record Record returned by SHMRecordBegin or SHMRecordBeginKind.
 */
KERNELAPI void KERNELABI
SHMRecordEnd(
    _In_ SHMRecord_t* record);

/**
 * @brief Drops the call reference while keeping a pending operation attached.
 *
 * Call this when a system call leaves a pending operation set so that
 * process-exit CancelOperation can finish or undo it later. Keeps the record
 * in SHMRecordUpdating so further user system calls fail fast with OS_EBUSY,
 * and drops only the handle reference taken by SHMRecordBegin or
 * SHMRecordBeginKind.
 *
 * @param record Record in the Updating state with a non-NULL PendingOperation.
 */
KERNELAPI void KERNELABI
SHMRecordLeavePending(
    _In_ SHMRecord_t* record);

/**
 * @brief Runs the resource's Release callback while the record is Updating.
 *
 * If Release returns an error, the object stays attached so the caller can retry.
 *
 * @param record Record currently in the Updating state.
 * @return OS_EOK or the error returned by the resource's Release callback.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordRelease(
    _In_ SHMRecord_t* record);

/**
 * @brief Runs Cleanup right away when setting up or publishing a resource fails.
 *
 * The record must be in the Updating state and have no pending operation of
 * its own. Cleanup is given the object slot with the object taken out of the
 * record. If Cleanup fails, the object that is left is put back so that
 * handle teardown can try again later. If the slot is empty there is nothing to
 * clean up and no callback runs.
 *
 * This does not cancel operations, close the record, or end a parent
 * operation (for example, a submit operation keeping a parent mapping alive
 * while a child session is torn down). Keep any parent operation open while
 * Cleanup runs, then remove the failed record with SHMRecordRemove.
 *
 * @param record Record that is in the Updating state.
 * @return OS_EOK if the slot was empty or Cleanup succeeded. Otherwise the
 *         error from the Cleanup callback.
 */
KERNELAPI oserr_t KERNELABI
SHMRecordCleanup(
    _In_ SHMRecord_t* record);

/**
 * @brief Marks a record Closed and drops its initial handle reference.
 *
 * Call this after a failed setup or a successful SHMRecordRelease. If the
 * caller also entered through SHMRecordBegin, drop that separate reference
 * with DestroyHandleChecked.
 *
 * @param record Record in the Updating state. Do not read or write it afterward
 *               unless the caller still holds another handle reference.
 */
KERNELAPI void KERNELABI
SHMRecordRemove(
    _In_ SHMRecord_t* record);

#endif //!__SHM_RECORD_H__
