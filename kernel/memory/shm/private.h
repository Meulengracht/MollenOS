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
 * Internal SHM buffer layout and helpers shared across kernel/memory/shm/.
 */

#ifndef __SHM_PRIVATE_H__
#define __SHM_PRIVATE_H__

#include <component/memory.h>
#include <memoryspace.h>
#include <mutex.h>
#include <os/types/shm.h>
#include <shm/buffer.h>
#include <shm/shm.h>
#include <stdatomic.h>
#include <utils/range.h>

struct SHMAccess;
struct SHMRegionTable;

/**
 * @brief Range reservations in submission order, protected by the buffer mutex.
 */
struct SHMBufferAccess {
    struct SHMAccess* First;
    struct SHMAccess* Last;
    atomic_uint       Waiting;
    atomic_uint       Faults;
};

/**
 * @brief Internal SHMBuffer representation.
 *
 * Allocation tracks reserved backing memory when present. The original memory
 * component releases it after the last buffer reference is gone.
 * CpuCache is the CPU cache policy of ordinary pages, fixed at creation. It is
 * SHMCpuCacheCached for every buffer that is not created by SHMCreateStorage.
 */
struct SHMBuffer {
    uuid_t                        ID;
    MemorySpace_t*                Owner;
    Mutex_t                       Mutex;
    struct SHMBufferAccess        Access;
    struct SHMRegionTable*        Regions;
    vaddr_t                       KernelMapping;
    vaddr_t                       PageMapping;
    size_t                        Offset;
    size_t                        Length;
    unsigned int                  Flags;
    enum SHMCpuCachePolicy        CpuCache;
    struct SystemMemoryAllocation Allocation;
    int                           PageCount;
    paddr_t                       Pages[];
};

/**
 * @brief Initializes a caller-facing SHMHandle_t descriptor.
 *
 * @param handle   Descriptor to populate.
 * @param shmID    Handle ID of the buffer or view.
 * @param capacity Total accessible byte capacity of the handle.
 * @param length   Mapped byte length (0 if unmapped).
 * @param offset   Byte offset of the current mapping relative to the handle.
 * @param mapping  Virtual base address of the current mapping, or NULL.
 */
KERNELAPI void KERNELABI
SHMConstructHandle(
    _Out_    SHMHandle_t* handle,
    _In_     uuid_t       shmID,
    _In_     size_t       capacity,
    _In_     size_t       length,
    _In_     size_t       offset,
    _In_Opt_ void*        mapping);

/**
 * @brief Populates missing backing pages. The caller must hold a buffer reference.
 *
 * New SHM_CLEAN pages are zeroed before they enter the backing array.
 *
 * @param buffer    Referenced SHM backing.
 * @param pageStart First page index in the backing array.
 * @param pageCount Number of pages within that array.
 * @return OS_EOK or an allocation/mapping error. Earlier allocated pages stay valid.
 */
KERNELAPI oserr_t KERNELABI
SHMEnsurePhysicalPages(
    _In_ struct SHMBuffer* buffer,
    _In_ int               pageStart,
    _In_ int               pageCount);

/**
 * @brief Initializes the ring header inside a newly mapped IPC SHM buffer.
 *
 * Must run after the buffer's KernelMapping is established and before the
 * buffer handle or path is published to other processes.
 *
 * @param buffer IPC SHM buffer with a valid KernelMapping.
 * @param size   Total buffer size in bytes (must exceed sizeof(streambuffer_t)).
 */
KERNELAPI void KERNELABI
SHMIPCInitialize(
    _In_ struct SHMBuffer* buffer,
    _In_ size_t            size);

/**
 * @brief Wakes senders waiting for room in an IPC ring that is being destroyed.
 *
 * Only wait records can remain when the destructor runs, because a sender
 * sleeping in the kernel holds a buffer reference. The futex is keyed by the
 * ring's physical address, so this must run before KernelMapping is unmapped.
 *
 * @param buffer IPC SHM buffer with a valid KernelMapping.
 */
KERNELAPI void KERNELABI
SHMIPCWakeSenders(
    _In_ struct SHMBuffer* buffer);

#endif //!__SHM_PRIVATE_H__
