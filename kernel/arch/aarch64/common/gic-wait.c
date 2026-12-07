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
 * Time limit for polling GIC registers (see gic-wait.h)
 * The counter is read through GIC_READ_SYSTEM, so the host tests can
 * replace the counter together with the GIC registers.
 */

#include "gic-wait.h"
#include "gicv3-registers.h"

oserr_t
Arm64GicWaitStart(
    _Out_ struct Arm64GicWait* wait)
{
    GIC_READ_SYSTEM(cntfrq_el0, wait->Frequency);
    if (!wait->Frequency) {
        return OS_ENOTSUPPORTED;
    }

    GIC_READ_SYSTEM(cntpct_el0, wait->Start);
    return OS_EOK;
}

bool
Arm64GicWaitExpired(
    _In_ const struct Arm64GicWait* wait)
{
    uint64_t now;

    // The subtraction gives the ticks since the start, also when the counter
    // has wrapped in between.
    GIC_READ_SYSTEM(cntpct_el0, now);
    if (now - wait->Start >= wait->Frequency) {
        return true;
    }
    GIC_RELAX();
    return false;
}
