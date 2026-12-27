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
 * Private representation of one IOMMU unit, internal to kernel/memory/dma/iommu/.
 */

#ifndef __DMA_IOMMU_UNIT_INTERNAL_H__
#define __DMA_IOMMU_UNIT_INTERNAL_H__

#include <dma/iommu/backend.h>
#include <mutex.h>
#include <stdatomic.h>

/**
 * @brief State for one IOMMU unit, shared by all the domains it serves.
 *
 * Lock is held around every backend call and protects Spaces, which also
 * counts spaces that are still being created. Failure holds the reason the
 * unit failed. It is set once and never cleared, and OS_EOK means the unit is
 * healthy and accepts new work. Config, Ops and Context never change after
 * creation. The backend must keep Context valid until the code that created
 * the unit has destroyed it successfully.
 */
struct DMAIOMMUUnit {
    Mutex_t              Lock;
    _Atomic(oserr_t)     Failure;
    unsigned int         Spaces;
    DMAIOMMUUnitConfig_t Config;
    DMAIOMMUBackendOps_t Ops;
    void*                Context;
};

#endif //!__DMA_IOMMU_UNIT_INTERNAL_H__
