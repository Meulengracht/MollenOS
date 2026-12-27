/**
 * Copyright 2022, Philip Meulengracht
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
 */

#include <internal/_async.h>
#include <internal/_syscalls.h>
#include <os/futex.h>

oserr_t
OSFutex(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    asyncContext)
{
    oserr_t oserr;

    if (FUTEX_FLAG_ACTION(parameters->Flags) == FUTEX_FLAG_WAIT) {
        // Every wait starts with a clean context, as a caller can wait several
        // times in one call. The result of an earlier wait would otherwise end
        // this wait at once and leave its record behind in the kernel.
        // A signal handler that waits uses the same context as the job it
        // interrupted, and can wipe a result that was already delivered. The
        // job then never wakes up. Such a handler is not supported.
        if (asyncContext != NULL) {
            OSAsyncContextInitialize(asyncContext);
        }
        oserr = Syscall_FutexWait(asyncContext, parameters);
    } else {
        return Syscall_FutexWake(parameters);
    }

    return __SyscallAwaitForkUntil(
        oserr,
        asyncContext,
        parameters->Deadline
    );
}
