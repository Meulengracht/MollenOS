/**
 * Copyright 2017, Philip Meulengracht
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
 * System Calls
 */

#define __TRACE

#define __need_minmax
#include <arch/utils.h>
#include <component/timer.h>
#include <debug.h>
#include <machine.h>
#include <memoryspace.h>
#include <scheduler.h>
#include <string.h>
#include <threading.h>

oserr_t
ScSystemClockTick(
        _In_ enum OSClockSource source,
        _In_ UInteger64_t*      tickOut)
{
    if (!tickOut) {
        return OS_EINVALPARAMS;
    }

    switch (source) {
        case OSClockSource_HPC:
            return SystemTimerGetPerformanceTick(tickOut);

        case OSClockSource_THREAD:
            SystemTimerGetClockTick(tickOut);
            Thread_t* Thread = ThreadCurrentForCore(ArchGetProcessorCoreId());
            if (Thread != NULL) {
                tickOut->QuadPart -= ThreadStartTime(Thread)->QuadPart;
            }
            break;

        default:
            SystemTimerGetClockTick(tickOut);
            break;
    }
    return OS_EOK;
}

oserr_t
ScSystemClockFrequency(
        _In_ enum OSClockSource source,
        _In_ UInteger64_t*       frequencyOut)
{
    if (!frequencyOut) {
        return OS_EINVALPARAMS;
    }

    if (source == OSClockSource_HPC) {
        return SystemTimerGetPerformanceFrequency(frequencyOut);
    }

    SystemTimerGetClockFrequency(frequencyOut);
    return OS_EOK;
}

oserr_t
ScSystemTime(
        _In_ enum OSTimeSource source,
        _In_ OSTimestamp_t*    time)
{
    if (time == NULL) {
        return OS_EINVALPARAMS;
    }

    switch (source) {
        case OSTimeSource_MONOTONIC:
            SystemTimerGetMonotonicTime(time);
            break;
        case OSTimeSource_THREAD:
        case OSTimeSource_PROCESS:
            // TODO: implement this conversion
            return OS_ENOTSUPPORTED;
        case OSTimeSource_UTC:
            SystemTimerGetWallClockTime(time);
            break;
        default:
            return OS_EINVALPARAMS;
    }

    return OS_EOK;
}

oserr_t
ScTimeSleep(
    _In_      OSTimestamp_t* deadline,
    _Out_Opt_ OSTimestamp_t* remainingOut)
{
    OSTimestamp_t deadlineCopy;
    OSTimestamp_t remaining;
    OSTimestamp_t now;
    oserr_t       oserr;
    oserr_t       statusCopy;

    if (deadline == NULL) {
        return OS_EINVALPARAMS;
    }

    // The deadline is an absolute time on the monotonic clock. The scheduler
    // keeps its own copy, so it is read from user memory once, here.
    oserr = MemorySpaceCopyFromUser(&deadlineCopy, deadline, sizeof(OSTimestamp_t));
    if (oserr != OS_EOK) {
        ERROR("ScTimeSleep: reading the deadline failed: %u", oserr);
        return oserr;
    }
    TRACE("ScTimeSleep(deadline=%lli:%lli)", (long long)deadlineCopy.Seconds,
          (long long)deadlineCopy.Nanoseconds);

    oserr = SchedulerSleep(&deadlineCopy);
    if (oserr != OS_EINTERRUPTED || remainingOut == NULL) {
        return oserr;
    }

    // Woken early: report the time left until the deadline, or zero when the
    // deadline passed in the meantime.
    SystemTimerGetMonotonicTime(&now);
    if (OSTimestampCompare(&now, &deadlineCopy) >= 0) {
        remaining.Seconds = 0;
        remaining.Nanoseconds = 0;
    } else {
        OSTimestampSubtract(&remaining, &deadlineCopy, &now);
    }

    statusCopy = MemorySpaceCopyToUser(remainingOut, &remaining, sizeof(OSTimestamp_t));
    if (statusCopy != OS_EOK) {
        ERROR("ScTimeSleep: writing the remaining time failed: %u", statusCopy);
        return statusCopy;
    }
    return oserr;
}

oserr_t
ScTimeStall(
        _In_ UInteger64_t* duration)
{
    clock_t current;
    clock_t end;
    if (!duration) {
        return OS_EINVALPARAMS;
    }

    SystemTimerGetTimestamp(&current);
    end = current + duration->QuadPart;
    while (current < end) {
        SystemTimerGetTimestamp(&current);
    }
    return OS_EOK;
}
