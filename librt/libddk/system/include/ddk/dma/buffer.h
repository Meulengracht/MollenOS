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
 * Long-lived DMA buffers and shared device storage.
 */

#ifndef __DDK_DMA_BUFFER_H__
#define __DDK_DMA_BUFFER_H__

#include <ddk/dma/context.h>
#include <os/types/handle.h>

_CODE_BEGIN

typedef struct DMABuffer DMABuffer_t;

/**
 * @brief Allocates zeroed memory that the CPU and the controller share for the whole
 * life of the buffer. Use it for long-lived structures such as command rings and
 * descriptor tables. The device works on this memory directly, so no copy is made
 * and no begin or end transfer calls are needed.
 *
 * The buffer holds both the CPU view and the device mapping. The driver must still
 * use memory barriers when it gives descriptors to the hardware and when it reads
 * completions. A memory barrier stops the CPU from reordering memory accesses
 * around it.
 *
 * A single segment is returned by the allocation syscall itself. A longer segment
 * list is fetched before this call returns. So the accessors never allocate, make
 * syscalls or fail while the buffer is alive.
 *
 * @param context Open device context. Must be serialized against DMAClose.
 * @param requirements Alignment and layout the device needs. The size is rounded up
 * to whole pages.
 * @param bufferOut Must point to a NULL pointer. Unchanged on failure, including
 * when fetching the segment list fails.
 * @return OS_EOK, or an argument, allocation, address translation or kernel error.
 */
DDKDECL(oserr_t,
DMAAllocate(
    _In_    DMAContext_t*                 context,
    _In_    const struct DMARequirements* requirements,
    _InOut_ DMABuffer_t**                 bufferOut));

/**
 * @brief Creates zeroed storage that the CPU and the device share for a long
 * time, such as GPU buffers.
 *
 * Use it instead of DMAAllocate for large buffers that do not have to be
 * physically contiguous. The storage is ordinary memory, not the small device
 * pool, and it can be shared with other processes through grant tokens. It
 * has no device mapping yet. Map it with DMAMapSHMPersistent, or another
 * DMAMapSHM call, before the device uses it.
 *
 * The kernel chooses the CPU cache policy from the device:
 * - A device that does not see the CPU cache (non-coherent) gets uncached
 *   storage. Every CPU mapping of it, in every process, bypasses the cache.
 *   Its device mappings then need no cache work for each use, and CPU writes
 *   need no flush. CPU reads are slow, so read such storage rarely and in
 *   bulk, or copy it once instead of reading it many times.
 * - A device that sees the CPU cache (coherent, for example on x86) gets
 *   ordinary cached storage.
 * The driver still needs memory barriers around handing work to the device,
 * and the access rules of the mapping it uses.
 *
 * Free the storage with SHMRelease once the device mappings of it are gone.
 * The memory goes away when the last process that holds it releases it.
 *
 * @param context Open device context. Must be serialized against DMAClose.
 * @param size Number of bytes. The storage covers whole pages.
 * @param handleOut Receives the SHM handle, with the CPU pointer of the
 * storage in this process. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a NULL argument or a zero size, OS_EBUSY
 * for a context that is not open, OS_EOOM, or a kernel error. The kernel
 * refuses a context whose binding is stopped or being stopped.
 */
DDKDECL(oserr_t,
DMACreateStorage(
    _In_  DMAContext_t* context,
    _In_  size_t        size,
    _Out_ OSHandle_t*   handleOut));

/**
 * @brief Returns the CPU pointer to an allocation. Makes no kernel calls.
 * @param buffer Live allocation. Cleanup must not have started.
 * @return CPU pointer, valid until cleanup begins. Do not free it.
 */
DDKDECL(void*,
DMABufferData(
    _In_ const DMABuffer_t* buffer));

/**
 * @brief Returns the real allocation size, rounded up to whole pages. Makes no
 * kernel call.
 * @param buffer Live allocation.
 * @return Number of bytes covered by both the CPU view and the device segments.
 */
DDKDECL(size_t,
DMABufferSize(
    _In_ const DMABuffer_t* buffer));

/**
 * @brief Returns the device addresses that cover the whole allocation. The list
 * never changes. Makes no allocation or syscall.
 * @param buffer Live allocation. Cleanup must not have started.
 * @param countOut Receives the number of entries.
 * @return Segment list, valid until DMAFree succeeds. Do not free it.
 */
DDKDECL(const struct DMASegment*,
DMABufferSegments(
    _In_  const DMABuffer_t* buffer,
    _Out_ uint32_t*          countOut));

/**
 * @brief Returns the ID of the shared memory behind an allocation, so the
 * driver can share the buffer with another process. Makes no kernel call.
 *
 * A driver makes a grant token for the ID (OSGrantTokenCreate) and sends the
 * token to the other process, which attaches it and maps the same pages. A
 * display driver shares a scanout image this way, as its memory must come
 * from DMAAllocate to be physically contiguous.
 *
 * Rules for the driver:
 * - Every process maps the pages with the caching mode of the device pool
 *   they come from, as this driver does. On ARM64 the pool is uncached, so
 *   reads through any mapping are slow.
 * - Revoke every token and wait until the other process is done with the
 *   memory before DMAFree. DMAFree ends only this driver's use. The kernel
 *   keeps the pages, and the device pool stays that much smaller, for as
 *   long as another process still holds the memory.
 * - Never release or detach the ID itself. DMAFree does that.
 *
 * @param buffer Live allocation. Cleanup must not have started.
 * @return The ID of the shared memory, valid until DMAFree succeeds.
 */
DDKDECL(uuid_t,
DMABufferStorageId(
    _In_ const DMABuffer_t* buffer));

/**
 * @brief Releases an allocation. The driver must stop all hardware use of it first.
 * The device mapping is released before the CPU view. If this fails, the buffer is
 * kept so the call can be retried, even after a partial cleanup. Do not use the
 * buffer for DMA again. This call does not stop the hardware and does not wait for
 * interrupt handlers that may still be running.
 * @param buffer Buffer slot, cleared on success. NULL or an empty slot does nothing.
 * @return OS_EOK or a kernel cleanup error.
 */
DDKDECL(oserr_t,
DMAFree(
    _InOut_ DMABuffer_t** buffer));

_CODE_END
#endif //!__DDK_DMA_BUFFER_H__
