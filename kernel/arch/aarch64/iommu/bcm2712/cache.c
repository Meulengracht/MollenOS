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
 * Shared cache controller (iommuc) for Broadcom BCM2712 IOMMU units.
 */

#include <debug.h>
#include <string.h>

#include "private.h"
#include <arm64/memory.h>

oserr_t
BCM2712IommuCacheInitialize(
    _In_ BCM2712IommuCache_t* cache,
    _In_ uint64_t             registerBase,
    _In_ uint64_t             registerLength)
{
    uintptr_t mapped;

    if (cache == NULL) {
        return OS_EINVALPARAMS;
    }

    if (cache->State != BCM2712IommuCacheEmpty) {
        return OS_EBUSY;
    }

    if (registerBase == 0 || registerLength < BCM2712_CACHE_WINDOW_MIN ||
        (registerBase & 3ULL) != 0 ||
        registerBase > UINT64_MAX - (registerLength - 1ULL)) {
        ERROR("BCM2712IommuCacheInitialize: invalid register window 0x%llx length 0x%llx",
              (unsigned long long)registerBase, (unsigned long long)registerLength);
        cache->State = BCM2712IommuCacheFailed;
        return OS_ENOTSUPPORTED;
    }

    mapped = Arm64MapDevice(registerBase, registerLength);
    if (mapped == 0) {
        ERROR("BCM2712IommuCacheInitialize: mapping cache window 0x%llx failed",
              (unsigned long long)registerBase);
        cache->State = BCM2712IommuCacheFailed;
        return OS_EOOM;
    }

    SpinlockConstruct(&cache->Lock);
    cache->RegisterBase = registerBase;
    cache->RegisterLength = registerLength;
    cache->Registers = mapped;
    cache->State = BCM2712IommuCacheReady;
    return OS_EOK;
}

oserr_t
BCM2712IommuCacheReadCtrl(
    _In_  BCM2712IommuCache_t* cache,
    _Out_ uint32_t*            valueOut)
{
    uint32_t value;

    if (cache == NULL || valueOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (cache->State != BCM2712IommuCacheReady) {
        return OS_ENOTSUPPORTED;
    }

    SpinlockAcquire(&cache->Lock);
    value = __BCM2712CacheRead32(cache->Registers, BCM2712_CACHE_REG_CTRL);
    SpinlockRelease(&cache->Lock);

    if (value == UINT32_MAX) {
        WARNING("BCM2712IommuCacheReadCtrl: cache at 0x%llx read all ones",
                (unsigned long long)cache->RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    *valueOut = value;
    return OS_EOK;
}

oserr_t
BCM2712IommuCacheFlush(
    _In_ BCM2712IommuCache_t*      cache,
    _In_ const DMAIOMMUDeadline_t* deadline)
{
    uint32_t value;
    oserr_t  status = OS_EOK;

    if (cache == NULL || deadline == NULL) {
        return OS_EINVALPARAMS;
    }

    if (cache->State != BCM2712IommuCacheReady) {
        return OS_ECANCELLED;
    }

    // Multiple IOMMU units share one iommuc control word, so serialize flushes.
    // Writing ENABLE | FLUSH turns the cache on if it was idle and drops stale entries.
    //
    // The wait below can last until the caller's deadline, up to
    // DMA_IOMMU_WAIT_MAX_NS (100 ms), so it must not run with interrupts off.
    // Every caller holds its unit's mutex, so this never runs in interrupt
    // context and no interrupt handler takes this lock. The plain spinlock is
    // only needed between units that share the cache, and the holder never
    // sleeps while it holds it.
    SpinlockAcquire(&cache->Lock);
    __BCM2712CacheWrite32(
        cache->Registers,
        BCM2712_CACHE_REG_CTRL,
        BCM2712_CACHE_ENABLE | BCM2712_CACHE_FLUSH
    );
    __BCM2712Barrier();

    for (;;) {
        value = __BCM2712CacheRead32(cache->Registers, BCM2712_CACHE_REG_CTRL);
        if ((value & BCM2712_CACHE_FLUSHING) == 0) {
            break;
        }
        if (DMAIOMMUDeadlineExpired(deadline)) {
            WARNING("BCM2712IommuCacheFlush: flush timed out at 0x%llx (CTRL=0x%x)",
                    (unsigned long long)cache->RegisterBase, value);
            status = OS_ETIMEOUT;
            break;
        }
    }
    SpinlockRelease(&cache->Lock);
    return status;
}
