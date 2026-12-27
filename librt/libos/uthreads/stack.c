/**
 * Copyright 2026, Philip Meulengracht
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
 *
 * Demand-paged stack allocator and LIFO cache for userspace jobs.
 *
 * Stacks are reserved with MEMORY_STACK and without MEMORY_COMMIT, so physical
 * pages are attached on first access and an unmapped guard page sits below the
 * lowest usable byte. Default-sized stacks that stay within the trim watermark
 * are kept in a bounded LIFO cache to avoid reserve, fault, and unmap cost on
 * short-lived jobs.
 */

#include <limits.h>
#include <os/memory.h>
#include <os/mutex.h>
#include <os/syslog.h>
#include <stdint.h>
#include "private.h"

// Maximum number of default-sized stacks kept in the LIFO cache.
#define __USCHED_STACK_CACHE_LIMIT 16U

// Default-sized stacks whose page at (stackTop - __USCHED_STACK_TRIM_BYTES) is
// committed are unmapped on release instead of cached, so a deep call chain
// does not leave extra physical pages pinned.
#define __USCHED_STACK_TRIM_BYTES (64U * 1024U)

/**
 * @brief List entry stored in the top bytes of an unused cached stack.
 * Because the stack is idle, its upper bytes hold the next pointer without
 * needing a separate heap allocation.
 */
struct __cached_stack {
    struct __cached_stack* next;
};

static Mutex_t                g_stackCacheLock = MUTEX_INIT(MUTEX_PLAIN);
static struct __cached_stack* g_cachedStacks   = NULL;
static unsigned int           g_cachedCount    = 0;

static struct __cached_stack*
__entry_from_stack(
    _In_ void*        stackBase,
    _In_ unsigned int stackSize)
{
    return (struct __cached_stack*)((uintptr_t)stackBase + stackSize - sizeof(struct __cached_stack));
}

static void*
__base_from_entry(
    _In_ struct __cached_stack* entry,
    _In_ unsigned int           stackSize)
{
    uintptr_t stackTop;

    stackTop = (uintptr_t)entry + sizeof(struct __cached_stack);
    return (void*)(stackTop - stackSize);
}

static oserr_t
__align_stack_size(
    _In_  unsigned int  requestedSize,
    _In_  size_t        pageSize,
    _Out_ unsigned int* alignedSizeOut)
{
    size_t aligned;

    if (requestedSize == 0 || pageSize == 0) {
        return OS_EINVALPARAMS;
    }
    if ((size_t)requestedSize > (size_t)UINT_MAX - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }

    aligned = ((size_t)requestedSize + pageSize - 1) & ~(pageSize - 1);
    *alignedSizeOut = (unsigned int)aligned;
    return OS_EOK;
}

static void*
__pop_cached_stack(
    _In_ unsigned int stackSize)
{
    struct __cached_stack* entry;
    oserr_t                oserr;

    oserr = MutexLock(&g_stackCacheLock);
    if (oserr != OS_EOK) {
        WARNING("__pop_cached_stack: locking the stack cache failed: %u", oserr);
        return NULL;
    }

    entry = g_cachedStacks;
    if (entry != NULL) {
        g_cachedStacks = entry->next;
        g_cachedCount--;
    }

    oserr = MutexUnlock(&g_stackCacheLock);
    if (oserr != OS_EOK) {
        ERROR("__pop_cached_stack: unlocking the stack cache failed: %u", oserr);
    }

    if (entry == NULL) {
        return NULL;
    }
    return __base_from_entry(entry, stackSize);
}

static bool
__push_cached_stack(
    _In_ void*        stackBase,
    _In_ unsigned int stackSize)
{
    struct __cached_stack* entry;
    bool                   cached;
    oserr_t                oserr;

    cached = false;
    entry = __entry_from_stack(stackBase, stackSize);

    oserr = MutexLock(&g_stackCacheLock);
    if (oserr != OS_EOK) {
        WARNING("__push_cached_stack: locking the stack cache failed: %u", oserr);
        return false;
    }

    if (g_cachedCount < __USCHED_STACK_CACHE_LIMIT) {
        entry->next = g_cachedStacks;
        g_cachedStacks = entry;
        g_cachedCount++;
        cached = true;
    }

    oserr = MutexUnlock(&g_stackCacheLock);
    if (oserr != OS_EOK) {
        ERROR("__push_cached_stack: unlocking the stack cache failed: %u", oserr);
    }
    return cached;
}

static bool
__stack_can_cache(
    _In_ void*        stackBase,
    _In_ unsigned int stackSize)
{
    size_t       pageSize;
    void*        watermarkAddress;
    unsigned int attributes;
    oserr_t      oserr;

    pageSize = MemoryPageSize();
    if (pageSize == 0 || pageSize > __USCHED_STACK_TRIM_BYTES || stackSize <= __USCHED_STACK_TRIM_BYTES) {
        return false;
    }

    // Check one page at the watermark. If it has backing RAM, the job grew
    // past the limit we want cached stacks to keep.
    watermarkAddress = (void*)((uintptr_t)stackBase + stackSize - __USCHED_STACK_TRIM_BYTES);
    attributes = 0;
    oserr = MemoryQueryAttributes(watermarkAddress, pageSize, &attributes);
    if (oserr != OS_EOK) {
        WARNING("__stack_can_cache: querying watermark page 0x%llx failed: %u",
                (unsigned long long)(uintptr_t)watermarkAddress, oserr);
        return false;
    }
    return (attributes & MEMORY_COMMIT) == 0;
}

oserr_t
__usched_stack_allocate(
    _In_  unsigned int  requestedSize,
    _Out_ void**        stackBaseOut,
    _Out_ unsigned int* stackSizeOut)
{
    size_t       pageSize;
    unsigned int alignedSize;
    void*        cachedStack;
    void*        stackTop;
    oserr_t      oserr;

    if (stackBaseOut == NULL || stackSizeOut == NULL) {
        return OS_EINVALPARAMS;
    }

    pageSize = MemoryPageSize();
    oserr = __align_stack_size(requestedSize, pageSize, &alignedSize);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Only default-sized stacks use the LIFO cache. Custom sizes map directly.
    if (alignedSize == USCHED_DEFAULT_STACK_SIZE) {
        cachedStack = __pop_cached_stack(alignedSize);
        if (cachedStack != NULL) {
            *stackBaseOut = cachedStack;
            *stackSizeOut = alignedSize;
            return OS_EOK;
        }
    }

    // Reserve addresses without MEMORY_COMMIT so pages are backed on demand.
    // MEMORY_STACK places an unmapped guard page below the returned range and
    // returns the top of the stack.
    stackTop = NULL;
    oserr = MemoryAllocate(
        NULL,
        alignedSize,
        MEMORY_STACK | MEMORY_READ | MEMORY_WRITE,
        &stackTop
    );
    if (oserr != OS_EOK) {
        ERROR("__usched_stack_allocate: reserving %u byte stack failed: %u", alignedSize, oserr);
        return oserr;
    }

    *stackBaseOut = (void*)((uintptr_t)stackTop - alignedSize);
    *stackSizeOut = alignedSize;
    return OS_EOK;
}

void
__usched_stack_release(
    _In_ void*                     stackBase,
    _In_ unsigned int              stackSize,
    _In_ enum usched_stack_release mode)
{
    oserr_t oserr;

    if (stackBase == NULL || stackSize == 0) {
        return;
    }

    // Error rollbacks pass UschedStackRelease_DISCARD and must not write to
    // stack memory because the reservation may have no committed pages yet.
    if (mode == UschedStackRelease_REUSE &&
        stackSize == USCHED_DEFAULT_STACK_SIZE &&
        __stack_can_cache(stackBase, stackSize) &&
        __push_cached_stack(stackBase, stackSize)) {
        return;
    }

    oserr = MemoryFree(stackBase, stackSize);
    if (oserr != OS_EOK) {
        ERROR("__usched_stack_release: freeing %u byte stack at 0x%llx failed: %u",
              stackSize, (unsigned long long)(uintptr_t)stackBase, oserr);
    }
}
