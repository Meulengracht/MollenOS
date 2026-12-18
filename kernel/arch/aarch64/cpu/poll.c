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
 * Time limit for polling hardware registers (see poll.h).
 * The counter is read through ARM64_READ_SYSTEM, so host tests can
 * replace the counter together with the hardware register models.
 */

#include <arm64/cpu.h>
#include <arm64/poll.h>

oserr_t
Arm64PollStart(
    _Out_ struct Arm64Poll* poll)
{
    ARM64_READ_SYSTEM(cntfrq_el0, poll->Frequency);
    if (!poll->Frequency) {
        return OS_ENOTSUPPORTED;
    }

    ARM64_READ_SYSTEM(cntpct_el0, poll->Start);
    return OS_EOK;
}

bool
Arm64PollExpired(
    _In_ const struct Arm64Poll* poll)
{
    uint64_t now;

    // The subtraction gives the ticks since the start, also when the counter
    // has wrapped in between.
    ARM64_READ_SYSTEM(cntpct_el0, now);
    if (now - poll->Start >= poll->Frequency) {
        return true;
    }
    ARM64_RELAX();
    return false;
}
