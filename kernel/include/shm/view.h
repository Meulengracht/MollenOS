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
 * Restricted SHM views and resolved buffer references. Enforces grant-token
 * byte range and scope limits when mapping, committing, or exporting SHM.
 */

#ifndef __SHM_VIEW_H__
#define __SHM_VIEW_H__

#include <handles/types.h>
#include <os/types/shm.h>

struct SHMBuffer;
DECL_STRUCT(MSContextSecurity);

/**
 * @brief Represents a restricted SHM handle.
 */
typedef struct SHMView {
    struct SHMBuffer* Buffer;
    size_t            Offset;
    size_t            Length;
    GrantTokenScope_t Scope;
} SHMView_t;

/**
 * @brief Resolved SHM storage and limits protected by one independent reference.
 * Release GlobalHandleID with ReleaseGlobalHandle. View is NULL for ordinary SHM.
 * Offset and Length identify the permitted logical range within Buffer.
 */
typedef struct SHMReference {
    uuid_t            GlobalHandleID;
    HandleType_t      Type;
    struct SHMBuffer* Buffer;
    SHMView_t*        View;
    size_t            Offset;
    size_t            Length;
    GrantTokenScope_t Scope;
} SHMReference_t;

/**
 * @brief Validate SHM export policy and add an independent source reference.
 * The caller must select the SHM resource type before calling this function.
 * @param handle Ordinary buffer or restricted view granted to the caller.
 * @param options Kernel snapshot with SHM scope and byte-range restrictions.
 * @param handleTypeOut Receives the actual kernel handle type on success.
 * @return OS_EOK or a handle, range or scope error. On success, release handle
 *         with ReleaseGlobalHandle when the export no longer needs it.
 */
KERNELAPI oserr_t KERNELABI
SHMReferenceForExport(
    _In_  uuid_t                     handle,
    _In_  const GrantTokenOptions_t* options,
    _Out_ HandleType_t*              handleTypeOut);

/**
 * @brief Returns the global handle ID of the SHM buffer backing a view.
 * Lock-free and safe to call from interrupt handlers; reads only immutable
 * fields initialized when the view and buffer were created.
 *
 * @param view Restricted SHM view.
 * @return The backing buffer's global handle ID, or UUID_INVALID if view or
 *         its backing buffer is NULL.
 */
KERNELAPI uuid_t KERNELABI
SHMViewBufferID(
    _In_ const SHMView_t* view);

/**
 * @brief Validates that supplied physical pages match the buffer's committed pages.
 * Checks that pages[0..pageCount-1] equal the backing SHM buffer's pages
 * starting at logical byte offset, and that the span lies within the view.
 *
 * @param view      Restricted SHM view whose backing buffer is checked.
 * @param offset    Logical byte offset from the start of the buffer. Must be
 *                  aligned to the memory space page size once buffer->Offset is added.
 * @param pages     Array of physical page addresses to validate.
 * @param pageCount Nonzero number of pages in pages.
 * @return OS_EOK if every page matches, OS_EINVALPARAMS for invalid or
 *         unaligned arguments, or OS_EPERMISSIONS if out of range or mismatched.
 */
KERNELAPI oserr_t KERNELABI
SHMViewValidatePhysicalPages(
    _In_ const SHMView_t* view,
    _In_ size_t           offset,
    _In_ const uintptr_t* pages,
    _In_ size_t           pageCount);

/**
 * @brief Map a range relative to a restricted handle.
 * The caller must hold an independent reference to view during the call.
 * @param viewID Global reference keeping view valid during the call.
 * @param view Fixed range and scope.
 * @param handle Receives the new mapping on success.
 * @param offset Token-relative first byte.
 * @param length Requested byte count.
 * @param access SHM_ACCESS flags for the new mapping.
 * @return OS_EOK or a range, scope, mapping or allocation error. If mapping
 *         cleanup fails, return that error and keep its allocation for retry.
 */
KERNELAPI oserr_t KERNELABI
SHMViewMap(
    _In_    uuid_t       viewID,
    _In_    SHMView_t*   view,
    _InOut_ SHMHandle_t* handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int access);

/**
 * @brief Retry failed mapping cleanup in the current memory space.
 * @param viewID Handle identifying the failed restricted mappings.
 * @return OS_EOK when no cleanup remains, or the unmap error. Failed allocations
 *         stay tracked so a later map or detach can retry.
 */
KERNELAPI oserr_t KERNELABI
SHMViewCleanup(
    _In_ uuid_t viewID);

/**
 * @brief Commit backing pages for an existing restricted mapping.
 * The caller must hold an independent reference to view.
 * @param view Restricted range and scope for the commit.
 * @param address First virtual byte within a compatible restricted allocation.
 * @param length Requested byte count.
 * @return OS_EOK or a mapping, scope or allocation error.
 */
KERNELAPI oserr_t KERNELABI
SHMViewCommit(
    _In_ SHMView_t* view,
    _In_ vaddr_t    address,
    _In_ size_t     length);

/**
 * @brief Commit one faulting SHM page using the mapping's established limits.
 * Restricted mappings use their independent reference after the handle is closed.
 * Ordinary mappings use the caller's grant.
 * @param handle Backing tag from the VM descriptor.
 * @param base Start address from the VM descriptor.
 * @param address Faulting virtual address.
 * @return OS_EOK or a mapping, allocation or handle error.
 */
KERNELAPI oserr_t KERNELABI
SHMCommitFault(
    _In_ uuid_t  handle,
    _In_ vaddr_t base,
    _In_ vaddr_t address);

/**
 * @brief Validate the scope and full range of backing pages exposed by a mapping.
 * @param view Referenced view with Fixed limits.
 * @param offset Logical backing offset of the first exposed page.
 * @param length Full span of the exposed pages.
 * @param flags Kernel mapping attributes requested by the operation.
 * @return OS_EOK, OS_EINVALPARAMS or OS_EPERMISSIONS.
 */
KERNELAPI oserr_t KERNELABI
SHMViewValidateMapping(
    _In_ const SHMView_t* view,
    _In_ size_t           offset,
    _In_ size_t           length,
    _In_ unsigned int     flags);

/**
 * @brief Resolve an ordinary or restricted SHM handle through the caller's grant.
 * @param handle Handle accessible to the caller.
 * @param reference Receives the independent reference on success.
 * @return OS_EOK or a handle validation error. Output is unchanged on failure.
 */
KERNELAPI oserr_t KERNELABI
SHMResolve(
    _In_  uuid_t          handle,
    _Out_ SHMReference_t* reference);

/**
 * @brief Resolve the source reference added by token verification.
 * The result describes the supplied reference without adding another.
 * @param handle Verified source handle with an independent reference.
 * @param reference Receives storage, type and limits.
 */
KERNELAPI void KERNELABI
SHMResolveVerified(
    _In_  uuid_t          handle,
    _Out_ SHMReference_t* reference);

/**
 * @brief Create a restricted SHM handle (a view) from a grant token. The view only
 * gives access to the range and scope the token allows, and it is not mapped into
 * memory yet. The view is added to the grant table of the receiver, and the calling
 * group gets no grant for it unless it is the receiver. If another group is given,
 * the kernel caller must have checked that the import is allowed for it, and must
 * keep it alive until it is done with the new view.
 * A single-use token is used up by GrantTokenImport before the view is created, so
 * it stays used up even if creating the view fails.
 * @param token Kernel snapshot of the token to verify.
 * @param receiver The group that gets the new view, or NULL for the calling group.
 * @param handle Receives an unmapped attachment. Unchanged on failure.
 * @return OS_EOK or a token, range, permission or allocation error.
 */
KERNELAPI oserr_t KERNELABI
SHMAttachToken(
    _In_     const GrantToken_t*  token,
    _In_Opt_ MSContextSecurity_t* receiver,
    _Out_    SHMHandle_t*         handle);

/**
 * @brief Create a restricted view from an already referenced source.
 * The view is added to the grant table of the receiver. If another group is given,
 * the caller must have checked that the view may be created there.
 * @param source Referenced storage and its current limits.
 * @param offset First byte relative to the source's permitted range.
 * @param length Nonempty byte count within that range.
 * @param scope Nonzero access flags contained in the source's scope.
 * @param receiver The group that gets the new view, or NULL for the calling group.
 * @param handle Receives an unmapped attachment on success.
 * @return OS_EOK or a range, permission or allocation error.
 */
KERNELAPI oserr_t KERNELABI
SHMViewCreate(
    _In_     const SHMReference_t* source,
    _In_     size_t                offset,
    _In_     size_t                length,
    _In_     GrantTokenScope_t     scope,
    _In_Opt_ MSContextSecurity_t*  receiver,
    _Out_    SHMHandle_t*          handle);

#endif //!__SHM_VIEW_H__
