/**
 * MollenOS
 *
 * Copyright 2011, Philip Meulengracht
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
 * Interrupt Interface
 * - Contains the shared kernel interrupt interface
 *   that is generic and can be shared/used by all systems
 */

#include <arch/io.h>
#include <os/types/interrupt.h>
#include <os/volatile.h>
#include <debug.h>
#include <ds/streambuffer.h>
#include <interrupts/interrupts.h>
#include <userevent.h>
#include <shm/shm.h>
#include <stdarg.h>
#include <stdio.h>

static InterruptFunctionTable_t FastInterruptTable = {0 };

InterruptFunctionTable_t*
GetFastInterruptTable(void)
{
    return &FastInterruptTable;
}

// ReadIoSpace
static size_t
__FunctionReadIoSpace(
    _In_ DeviceIo_t* IoSpace,
    _In_ size_t      Offset,
    _In_ size_t      Length)
{
    size_t Value = 0;
    if (IoSpace->Type == DeviceIoPortBased) {
        ReadDirectIo(IoSpace->Type, IoSpace->Access.Port.Base + Offset, Length, &Value);
    } else if (IoSpace->Type == DeviceIoMemoryBased) {
        // Interrupt resources contain a kernel mapping of the BAR. Preserve
        // the requested access width for registers with read side effects.
        if ((Length != 1 && Length != 2 && Length != 4 && Length != 8) ||
            Length > sizeof(Value) || IoSpace->Access.Memory.VirtualBase == 0 ||
            Offset > IoSpace->Access.Memory.Length ||
            Length > IoSpace->Access.Memory.Length - Offset) {
            return 0;
        }
        ReadVolatileMemory(
            (const volatile void*)(IoSpace->Access.Memory.VirtualBase + Offset),
            &Value,
            Length
        );
    }
    return Value;
}

// WriteIoSpace
static oserr_t
__FunctionWriteIoSpace(
    _In_ DeviceIo_t*    IoSpace,
    _In_ size_t         Offset,
    _In_ size_t         Value,
    _In_ size_t         Length)
{
    if (IoSpace->Type == DeviceIoPortBased) {
        return WriteDirectIo(IoSpace->Type, IoSpace->Access.Port.Base + Offset, Length, Value);
    } else if (IoSpace->Type == DeviceIoMemoryBased) {
        if ((Length != 1 && Length != 2 && Length != 4 && Length != 8) ||
            Length > sizeof(Value) || IoSpace->Access.Memory.VirtualBase == 0 ||
            Offset > IoSpace->Access.Memory.Length ||
            Length > IoSpace->Access.Memory.Length - Offset) {
            return OS_EINVALPARAMS;
        }
        WriteVolatileMemory(
            (volatile void*)(IoSpace->Access.Memory.VirtualBase + Offset),
            &Value,
            Length
        );
        return OS_EOK;
    }
    return OS_EUNKNOWN;
}

static void
__FunctionTrace(
        _In_ const char* format, ...)
{
    char    buffer[128];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(&buffer[0], sizeof(buffer) - 1, format, arguments);
    va_end(arguments);

    LogAppendMessage(OSSYSLOGLEVEL_TRACE, &buffer[0]);
}

oserr_t
InitializeInterruptTable(void)
{
    oserr_t status;

    // The handler table must exist before InitializeInterruptHandlers
    // reserves the first interrupts.
    status = InterruptTableConstruct();
    if (status != OS_EOK) {
        return status;
    }

    FastInterruptTable.ReadIoSpace  = __FunctionReadIoSpace;
    FastInterruptTable.WriteIoSpace = __FunctionWriteIoSpace;
    FastInterruptTable.EventSignal  = UserEventSignal;
    FastInterruptTable.Trace        = __FunctionTrace;
    return OS_EOK;
}
