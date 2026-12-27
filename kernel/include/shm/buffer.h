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
 * Opaque backing-buffer interface for SHM device mapping and bounce storage.
 * Exposes backing properties, physical extent gathering, and temporary kernel
 * view mapping without revealing struct SHMBuffer internals.
 */

#ifndef __SHM_BUFFER_H__
#define __SHM_BUFFER_H__

#include <os/osdefs.h>
#include <os/types/shm.h>

struct SHMBuffer;

/**
 * @brief The CPU cache policy of a buffer.
 *
 * The policy is chosen when the buffer is created and never changes. Every CPU
 * mapping of the buffer follows it: the creator's mapping, mappings made by other
 * processes and kernel mappings.
 */
enum SHMCpuCachePolicy {
    // CPU mappings use the cache. Ordinary SHM uses this policy.
    SHMCpuCacheCached,
    // CPU mappings bypass the cache (MAPPING_NOCACHE). This is for ordinary
    // pages shared with a device that does not see the CPU cache.
    SHMCpuCacheUncached
};

/**
 * @brief Returns the global handle ID of a backing SHM buffer.
 * Lock-free and safe to call from interrupt handlers. Reads only the immutable
 * ID assigned when the buffer was created.
 *
 * @param buffer Backing SHM buffer, or NULL.
 * @return The buffer's global handle ID, or UUID_INVALID if buffer is NULL.
 */
KERNELAPI uuid_t KERNELABI
SHMBufferGetID(
    _In_Opt_ const struct SHMBuffer* buffer);

/**
 * @brief Returns the byte offset of the first usable byte within the buffer's page array.
 *
 * @param buffer Backing SHM buffer. Must not be NULL.
 * @return Initial byte offset inside the buffer's first backing page.
 */
KERNELAPI size_t KERNELABI
SHMBufferGetOffset(
    _In_ const struct SHMBuffer* buffer);

/**
 * @brief Reports whether every CPU mapping of this buffer must bypass the cache.
 *
 * All views of the same physical pages must share one cache policy to prevent
 * stale data. Device-pool buffers follow the pool's cache policy. Ordinary
 * buffers are cached unless created with SHMCpuCacheUncached.
 *
 * @param buffer Backing SHM buffer. Must not be NULL.
 * @return True if mappings of this buffer must use MAPPING_NOCACHE.
 */
KERNELAPI bool KERNELABI
SHMBufferUncached(
    _In_ const struct SHMBuffer* buffer);

/**
 * @brief Returns the CPU cache policy governing every mapping of this buffer.
 *
 * @param buffer Backing SHM buffer. Must not be NULL.
 * @return SHMCpuCacheUncached if mappings must bypass the CPU cache, or
 *         SHMCpuCacheCached otherwise.
 */
KERNELAPI enum SHMCpuCachePolicy KERNELABI
SHMBufferGetCachePolicy(
    _In_ const struct SHMBuffer* buffer);

/**
 * @brief Reports whether the buffer was created with fixed-region support (SHM_REGIONS).
 *
 * @param buffer Backing SHM buffer. Must not be NULL.
 * @return True if SHM_REGIONS is set in the buffer's creation flags.
 */
KERNELAPI bool KERNELABI
SHMBufferHasRegions(
    _In_ const struct SHMBuffer* buffer);

/**
 * @brief Reports whether the buffer is backed by reserved device-pool memory.
 *
 * @param buffer Backing SHM buffer. Must not be NULL.
 * @return True if the buffer's pages were allocated from a system device pool.
 */
KERNELAPI bool KERNELABI
SHMBufferIsDevicePool(
    _In_ const struct SHMBuffer* buffer);

/**
 * @brief Builds a newly allocated list of contiguous physical extents for a buffer range.
 *
 * Adjacent physical pages are merged into single entries. Fails with OS_EINCOMPLETE
 * if any page in the requested span was never allocated. The caller must hold a
 * reference keeping buffer alive and free *extentsOut with kfree on success.
 *
 * @param buffer     Backing SHM buffer.
 * @param offset     First byte relative to the start of the buffer.
 * @param length     Nonzero byte count within the buffer.
 * @param extentsOut Receives the kmalloc-allocated extent array on success.
 * @param countOut   Receives the number of entries in *extentsOut on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid or out-of-range
 *         arguments, OS_EOVERFLOW if the byte or extent count overflows,
 *         OS_EOOM if allocation fails, or OS_EINCOMPLETE if a page is not
 *         committed.
 */
KERNELAPI oserr_t KERNELABI
SHMBufferGatherExtents(
    _In_  struct SHMBuffer* buffer,
    _In_  size_t            offset,
    _In_  size_t            length,
    _Out_ SHMSG_t**         extentsOut,
    _Out_ int*              countOut);

/**
 * @brief Maps a range of committed buffer pages into global kernel virtual memory.
 *
 * Uses the buffer's cache policy so the kernel view stays consistent with all
 * process views. The caller must hold a buffer reference and unmap *mappingOut
 * for *mappingLengthOut bytes with MemorySpaceUnmap when finished.
 *
 * @param buffer           Backing SHM buffer with committed pages for the range.
 * @param offset           First byte relative to the start of the buffer.
 * @param length           Nonzero byte count to cover.
 * @param mappingOut       Receives the base kernel virtual address on success.
 * @param mappingLengthOut Receives the page-rounded mapping length in bytes.
 * @param startOffsetOut   Receives the byte offset of offset inside the first mapped page.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid or out-of-range
 *         arguments, OS_EOVERFLOW if the byte span overflows, or a
 *         MemorySpaceMap error.
 */
KERNELAPI oserr_t KERNELABI
SHMBufferMapKernelView(
    _In_  struct SHMBuffer* buffer,
    _In_  size_t            offset,
    _In_  size_t            length,
    _Out_ vaddr_t*          mappingOut,
    _Out_ size_t*           mappingLengthOut,
    _Out_ size_t*           startOffsetOut);

#endif //!__SHM_BUFFER_H__
