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
 * Public kernel interface for creating, attaching, mapping, committing, and
 * querying shared-memory buffers.
 */

#ifndef __SHM_H__
#define __SHM_H__

#include <os/types/shm.h>
#include <shm/buffer.h>

/**
 * @brief Creates a shared-memory buffer and maps it into the calling process.
 *
 * Supports ordinary, trap, IPC, and asynchronous ring buffers depending on
 * shm->Flags. If shm->Key is non-NULL, registers the buffer handle under that
 * path before returning.
 *
 * @param shm    Configuration for the new shared-memory buffer.
 * @param handle Receives the new attachment, including handle ID and mapping.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid arguments,
 *         OS_ENOTSUPPORTED for an unknown buffer kind, OS_EOOM if allocation
 *         fails, or a mapping or path registration error.
 */
KERNELAPI oserr_t KERNELABI
SHMCreate(
    _In_  SHM_t*       shm,
    _Out_ SHMHandle_t* handle);

/**
 * @brief Create a zeroed device buffer from reserved system memory.
 *
 * The pages are physically contiguous. The physical start address is a multiple
 * of alignment, and the first size bytes do not cross a multiple of boundary.
 * Each mapping is cached or uncached as required by the pool. The buffer is
 * mapped into the calling process. Releasing it returns the pages to the pool.
 *
 * @param size Nonzero number of bytes, a multiple of the page size.
 * @param alignment Zero or a power of two, measured in physical addresses.
 * @param boundary Zero or a power of two no smaller than size.
 * @param handle Receives the buffer handle, including the CPU pointer.
 * @return OS_EOK on success. OS_EINVALPARAMS for invalid arguments.
 *         OS_ENOTSUPPORTED if the system has no device pool. OS_EOOM if the
 *         pool has no fitting run.
 */
KERNELAPI oserr_t KERNELABI
SHMCreateDeviceBuffer(
    _In_  size_t       size,
    _In_  size_t       alignment,
    _In_  size_t       boundary,
    _Out_ SHMHandle_t* handle);

/**
 * @brief Create zeroed storage from ordinary pages with a fixed CPU cache policy.
 *
 * The pages do not have to be physically contiguous. All of them are allocated
 * here, and the buffer never gets pages later. The buffer can be read and
 * written, and it can be shared through grant tokens, like a buffer from
 * SHMCreate with SHM_COMMIT | SHM_CLEAN. It is mapped into the calling process.
 *
 * With SHMCpuCacheUncached the pages are handed over in this order:
 *   1. Allocate the pages.
 *   2. Clean and invalidate the CPU data cache for them. This removes cache
 *      lines that an earlier user of the pages left behind.
 *   3. Map them into the calling process with MAPPING_NOCACHE and zero them
 *      through that mapping, so the zeroing leaves no cache line behind.
 * No cache line of the pages is present when this returns. Every other
 * mapping of the buffer is uncached as well. When the last reference is gone,
 * the pages are cleaned and invalidated again before they are freed.
 *
 * With SHMCpuCacheCached the buffer is ordinary cached SHM and no cache work
 * is done.
 *
 * @param size Nonzero number of bytes. The buffer covers whole pages.
 * @param cpuCache CPU cache policy of the buffer.
 * @param handle Receives the buffer handle, including the CPU pointer.
 * @return OS_EOK on success. OS_EINVALPARAMS for invalid arguments. OS_EOOM if
 *         the pages or the buffer cannot be allocated, or a mapping error.
 *         Nothing stays allocated on failure.
 */
KERNELAPI oserr_t KERNELABI
SHMCreateStorage(
    _In_  size_t                 size,
    _In_  enum SHMCpuCachePolicy cpuCache,
    _Out_ SHMHandle_t*           handle);

/**
 * @brief Attaches the calling process to an existing SHM buffer or view without mapping it.
 *
 * Takes a process handle reference on shmID and fills handle with the capacity
 * allowed by the buffer or restricted view. Call SHMMap to establish a virtual
 * mapping and SHMDetach to release the attachment.
 *
 * @param shmID  Handle of an ordinary SHM buffer or restricted SHM view.
 * @param handle Receives an unmapped attachment on success.
 * @return OS_EOK on success, OS_EINVALPARAMS if handle is NULL, OS_EPERMISSIONS
 *         for a private buffer from an unrelated memory space, or a handle error.
 */
KERNELAPI oserr_t KERNELABI
SHMAttach(
    _In_  uuid_t       shmID,
    _Out_ SHMHandle_t* handle);

/**
 * @brief Release a CPU attachment. On failure, leave unfinished stages for retry.
 * Other attachments and device mappings have separate references. Once this
 * attachment's reference is released, that step is complete even if the storage
 * is still in use.
 * 
 * @param handle Attachment updated after each completed stage. Retry on failure.
 * @return OS_EOK if released or already empty, or a cleanup error.
 */
KERNELAPI oserr_t KERNELABI
SHMDetach(
    _InOut_ SHMHandle_t* handle);

/**
 * @brief Maps or updates a virtual mapping for an attached SHM buffer or view.
 *
 * For an ordinary buffer, length is clamped to the remaining buffer size. If
 * handle already holds a mapping at the same offset, updates that mapping in
 * place. Otherwise maps the new range before unmapping the previous one.
 * Restricted views are delegated to SHMViewMap.
 *
 * @param handle Attached SHM handle, updated with the new mapping on success.
 * @param offset First byte relative to the buffer or view. Must be below its length.
 * @param length Requested byte count. Must be nonzero.
 * @param flags  SHM_ACCESS flags controlling access rights and page commit.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid arguments,
 *         OS_EPERMISSIONS if access is denied, or a mapping or commit error.
 */
KERNELAPI oserr_t KERNELABI
SHMMap(
    _InOut_ SHMHandle_t* handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int flags);

/**
 * @brief Unmaps a mapped range from the calling process and clears handle on full unmap.
 *
 * @param handle Attached SHM handle with an active mapping.
 * @param address Base virtual address of the mapping to remove.
 * @param length  Number of mapped bytes to remove.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid arguments, or an
 *         error from MemorySpaceUnmap (such as OS_EINCOMPLETE on partial unmap).
 */
KERNELAPI oserr_t KERNELABI
SHMUnmap(
    _InOut_ SHMHandle_t* handle,
    _In_    vaddr_t      address,
    _In_    size_t       length);

/**
 * @brief Commits backing physical pages for a mapped range in the calling process.
 *
 * Allocates any missing pages in the buffer and maps them into the caller's
 * address space. Restricted views are delegated to SHMViewCommit.
 *
 * @param handle     Handle of the SHM buffer or view.
 * @param memoryBase Base virtual address of the mapping.
 * @param memory     First virtual address to commit (rounded down to a page).
 * @param length     Number of bytes to commit, cut at the end of the buffer.
 * @return OS_EOK on success, OS_EINVALPARAMS if the range starts outside of the
 *         buffer or is empty, or a handle, allocation, or commit error.
 */
KERNELAPI oserr_t KERNELABI
SHMCommit(
    _In_ uuid_t handle,
    _In_ void*  memoryBase,
    _In_ void*  memory,
    _In_ size_t length);

/**
 * @brief Queries the physical scatter-gather extents of an SHM buffer or view.
 *
 * Pass sgOut as NULL to count the number of entries needed in *sgCountOut.
 * When sgOut is non-NULL, *sgCountOut provides the array capacity on entry and
 * receives the number of entries written on return.
 *
 * @param handle     Handle of the SHM buffer or view.
 * @param sgCountOut Entry count capacity on input (when sgOut is non-NULL) and
 *                   entry count written or required on output.
 * @param sgOut      Optional output array for scatter-gather entries, or NULL
 *                   to query only the entry count.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid arguments, or a
 *         handle lookup error.
 */
KERNELAPI oserr_t KERNELABI
SHMBuildSG(
    _In_      uuid_t   handle,
    _InOut_   int*     sgCountOut,
    _Out_Opt_ SHMSG_t* sgOut);

/**
 * @brief Returns the kernel virtual mapping address of an ordinary SHM buffer.
 *
 * Only ordinary SHM handles with a kernel mapping (such as IPC or async buffers)
 * return a non-NULL pointer. Restricted SHM views are rejected.
 *
 * @param handle    Handle of an ordinary SHM buffer granted to the caller.
 * @param bufferOut Receives the kernel mapping pointer on success.
 * @return OS_EOK on success, OS_EINVALPARAMS if bufferOut is NULL,
 *         OS_ENOTSUPPORTED for a restricted view, or OS_ENOENT if not found.
 */
KERNELAPI oserr_t KERNELABI
SHMKernelMapping(
    _In_  uuid_t handle,
    _Out_ void** bufferOut);

/**
 * @brief Validate a caller-granted IPC buffer and add one global reference.
 * The caller must have a security context.
 * Release the reference with ReleaseGlobalHandle after using the mapping.
 * @param handleID IPC buffer accessible through the caller's grant table.
 * @param bufferOut Receives the initialized kernel mapping on success.
 * @return OS_EOK, or an error without adding a reference or changing bufferOut.
 */
KERNELAPI oserr_t KERNELABI
SHMAcquireIPCBufferReference(
    _In_  uuid_t  handleID,
    _Out_ void**  bufferOut);

/**
 * @brief Validate a caller-granted SHM_ASYNC buffer and add one global reference.
 * The buffer holds the completion ring of an asynchronous queue. Its kernel
 * mapping stays valid until the reference is released with ReleaseGlobalHandle.
 * @param handleID SHM_ASYNC buffer accessible through the caller's grant table.
 * @param bufferOut Receives the kernel mapping on success.
 * @param lengthOut Receives the buffer length in bytes on success.
 * @return OS_EOK, OS_EINVALPARAMS for another kind of buffer, or an error from
 *         the handle lookup. No reference is added and no output is changed on error.
 */
KERNELAPI oserr_t KERNELABI
SHMAcquireAsyncBufferReference(
    _In_  uuid_t  handleID,
    _Out_ void**  bufferOut,
    _Out_ size_t* lengthOut);

/**
 * @brief Find a globally addressed IPC buffer and add one global reference.
 * No caller grant is required or added. Release the reference with
 * ReleaseGlobalHandle after using the mapping.
 * @param globalHandleID Global address of the destination IPC buffer.
 * @param bufferOut Receives the initialized kernel mapping on success.
 * @return OS_EOK, or an error without adding a reference or changing bufferOut.
 */
KERNELAPI oserr_t KERNELABI
SHMAcquireGlobalIPCBuffer(
    _In_  uuid_t  globalHandleID,
    _Out_ void**  bufferOut);

#endif //!__SHM_H__
