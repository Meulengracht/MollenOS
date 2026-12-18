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
 */

#include <arm64/smmu-table.h>
#include <heap.h>

void
ArmSMMUDiscoveryDestroy(
    _InOut_ ArmSMMUDiscovery_t** discovery)
{
    ArmSMMUDiscovery_t* released;

    if (discovery == NULL || *discovery == NULL) {
        return;
    }

    released = *discovery;

    // Only AcpiPath strings are allocated separately on the heap, while every
    // other table lives inline inside ArmSMMUDiscovery_t.
    for (uint32_t i = 0; i < released->SourceCount; i++) {
        kfree(released->Sources[i].AcpiPath);
    }

    kfree(released);
    *discovery = NULL;
}
