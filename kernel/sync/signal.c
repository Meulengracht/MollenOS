/**
 * MollenOS
 *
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
 *
 * Threading Signal Implementation
 */

#define __MODULE "signal"
//#define __TRACE

#include <arch/thread.h>
#include <arch/irqstate.h>
#include <arch/utils.h>
#include <assert.h>
#include <component/cpu.h>
#include <debug.h>
#include <ds/streambuffer.h>
#include <handles/global.h>
#include <machine.h>
#include <scheduler.h>
#include <stdlib.h>
#include <threading.h>

#include "../threads/private.h"

static void
__ExecuteSignalOnCore(
    _In_ void* Context)
{
    Thread_t* thread = Context;
    TRACE("[signal] [execute]");
    
    // This function has determine the course of action for the given thread.
    // CASE 1: thread is currently running, Modify the current context and push
    //         the new signal handlers. The current context can be retrieved from
    //         the current core structure
    if (ThreadCurrentForCore(ArchGetProcessorCoreId()) == thread) {
        SystemCpuCore_t* core           = CpuCoreCurrent();
        Context_t*       currentContext = CpuCoreInterruptContext(core);
        
        // CASE 1.1: The thread is currently executing kernel code (syscall).
        //           The signal must stay queued. SyscallHandle adds it when the
        //           call returns. If the call waits before that, ThreadingAdvance
        //           breaks the wait. <Do Nothing>
        //           A thread that sends a signal to itself is here as well. No
        //           interrupt is being handled then, so the core has no
        //           interrupted context and the pointer is NULL.
        
        // CASE 1.2: The thread is currently executing user code. In this case
        //           we can simply process all the queued signals onto the current
        //           context.
        if (currentContext != NULL && !IS_KERNEL_CODE(CONTEXT_IP(currentContext))) {
            TRACE("[signal] [execute] case 1.2");
            // This runs in an interrupt, so there is one try. A signal that has
            // to wait stays queued.
            (void)SignalProcessQueued(thread, currentContext);
        }
    }
    
    // CASE 2: The thread is queued to run or currently blocked. So we need to
    //         expedite the thread in case of a block.
    else {
        
        // CASE 2.1: The thread is currently executing kernel code (syscall).
        //           In this case the signal must stay queued and be handled
        //           on exit of system call
        if (IS_KERNEL_CODE(CONTEXT_IP(thread->ContextActive))) {
            TRACE("[signal] [execute] case 2.1");
            SchedulerExpediteObject(thread->SchedulerObject);
        }
        
        // CASE 2.2: The thread is waiting to run user code. Another thread's
        //           memory space may be active on this core, so the signal frame
        //           cannot be written to its stack from here. The signals stay
        //           queued, and ThreadingAdvance adds them once the thread is
        //           selected and its memory space is active. The thread is not
        //           blocked, as that would require a system call.
        else {
            TRACE("[signal] [execute] case 2.2");
        }
    }
}

static void
__DeliverSignal(
    _In_ void* context)
{
    Thread_t*  thread = context;
    irqstate_t irqState;

    // The caller passes on a global reference, which is released at the end.
    // A stopped thread must not be queued again. A never-started thread will
    // process its pending signal when it first returns toward userspace.
    //
    // The signal may be gone by now. A thread that was on its way into a wait can
    // have taken it before this runs, and be in its next system call already. That
    // call must go on, or it would report an interruption without a handler.
    irqState = ArchIrqStateDisable();
    if (atomic_load(&thread->Signaling.Pending) > 0 &&
        atomic_load(&thread->State) == ThreadState_RUNNING &&
        thread->ContextActive != NULL) {
        __ExecuteSignalOnCore(thread);
    }
    ArchIrqStateRestore(irqState);
    ReleaseGlobalHandle(thread->Handle);
}

// The callback of the message stored in the thread. It runs on the target core.
// The order matters: first set the state to IDLE, then look at the signals.
// SignalSend does the opposite. It queues the signal first and looks at the
// state second. A sender that still finds SENT has therefore queued its signal
// before this callback looks, and does not need a message. A sender that comes
// later finds IDLE and sends the message again. With the state set to IDLE
// after the delivery, a signal queued in between would get no callback.
static void
__DeliverSignalMessage(
    _In_ void* context)
{
    Thread_t* thread = context;

    atomic_store(&thread->Signaling.MessageState, ThreadSignalMessage_IDLE);
    __DeliverSignal(thread);
}

oserr_t
SignalSend(
    _In_ uuid_t threadId,
    _In_ int    signal,
    _In_ void*  argument)
{
    Thread_t*      target;
    uuid_t         targetCore;
    int            messageState = ThreadSignalMessage_IDLE;
    irqstate_t     irqState;
    oserr_t        oserr;
    ThreadSignal_t signalInfo = {
        .Signal   = signal,
        .Argument = argument,
        .Flags    = 0
    };

    if (signal < 0 || signal >= NUMSIGNALS) {
        return OS_EINVALPARAMS;
    }

    oserr = AcquireGlobalHandle(threadId, HandleTypeThread, (void**)&target);
    if (oserr != OS_EOK) {
        return oserr;
    }
    
    if (atomic_load(&target->State) != ThreadState_RUNNING) {
        ReleaseGlobalHandle(threadId);
        return OS_ENOENT;
    }

    if (target->Signaling.Mask & (1U << signal)) {
        ReleaseGlobalHandle(threadId);
        return OS_EBLOCKED;
    }

    streambuffer_stream_out(
        target->Signaling.Signals,
        &signalInfo,
        sizeof(ThreadSignal_t),
        0
    );
    atomic_fetch_add(&target->Signaling.Pending, 1);

    targetCore = SchedulerObjectGetAffinity(target->SchedulerObject);
    if (targetCore == ArchGetProcessorCoreId()) {
        // No message is used here, so MessageState must stay as it is. The
        // message may be in the queue of this core. If the state said IDLE, the
        // next sender would queue it a second time and damage that queue.
        __DeliverSignal(target);
        return OS_EOK;
    }

    // The signal is in the queue before the state is looked at. This order
    // matters, see __DeliverSignalMessage. If the state is SENT, the callback
    // has not looked at the queue yet and will find this signal there. That
    // callback has the reference of the sender that sent the message, so this
    // sender releases its own.
    //
    // Interrupts stay off from the swap until the message is queued. A sender
    // that is switched out in between would leave the state at SENT with no
    // message in any queue, and later signals would get no callback until it
    // runs again.
    irqState = ArchIrqStateDisable();
    if (!atomic_compare_exchange_strong(
            &target->Signaling.MessageState,
            &messageState,
            ThreadSignalMessage_SENT)) {
        ArchIrqStateRestore(irqState);
        ReleaseGlobalHandle(threadId);
        return OS_EOK;
    }

    // The message is queued before the interrupt is sent. Even when the
    // interrupt reports an error, the queued callback still holds this
    // reference and must be the one to release it.
    oserr = TxuMessageSendStored(
        targetCore,
        &target->Signaling.Message,
        __DeliverSignalMessage,
        target
    );
    ArchIrqStateRestore(irqState);
    return oserr;
}

void
SignalExecuteLocalThreadTrap(
    _In_ Context_t*   context,
    _In_ int          signal,
    _In_ unsigned int flags,
    _In_ void*        argument0,
    _In_ void*        argument1)
{
    Thread_t*    thread = ThreadCurrentForCore(ArchGetProcessorCoreId());
    unsigned int argument = ((unsigned int)(signal & 0xFF) << 24 | SIGNAL_FLAG_SEPERATE_STACK | SIGNAL_FLAG_HARDWARE_TRAP | flags);
    oserr_t      status;

    assert(thread != NULL);

    TRACE("[signal] [execute_trap] signal %i", signal);

    // Do not support signals that occur in kernel code, those should __NOT__ occur
    // but rather we should protect against or fix why it fails.
    // However if we wanted to support this, we could
    if (CONTEXT_IP(context) != 0 && IS_KERNEL_CODE(CONTEXT_IP(context))) {
        DebugPanic(
            FATAL_SCOPE_KERNEL,
            context,
            "Crash at address 0x%" PRIxIN, CONTEXT_IP(context)
        );
    }

#ifdef __OSCONFIG_DISABLE_SIGNALLING
        WARNING("[signal] [execute_trap] signals are DISABLED");
#else
    assert(MemorySpaceSignalHandler(thread->MemorySpace) != 0);

    // We do absolutely not care about the existing signal stack
    // in case of local trap signals
    status = ArchThreadContextPushInterceptor(
        context,
        (uintptr_t)thread->Contexts[THREADING_CONTEXT_SIGNAL],
        MemorySpaceSignalHandler(thread->MemorySpace),
        argument,
        (uintptr_t)argument0,
        (uintptr_t)argument1
    );
    if (status == OS_EOK) {
        return;
    }

    // Another thread is changing the mappings of this memory space. The context
    // is unchanged, so the faulting instruction runs again and traps again.
    if (status == OS_EBUSY) {
        TRACE("[signal] [execute_trap] mappings busy, retrying signal %i", signal);
        return;
    }

    // The signal stack is no longer writable userspace memory, for example
    // because the thread unmapped it. The handler cannot run, and returning
    // would only trap again, so the thread is ended. A trap from userspace runs
    // in the thread's own context, so it may block while ending the thread.
    ERROR("[signal] [execute_trap] thread %s cannot receive signal %i at 0x%" PRIxIN ": %u",
          ThreadName(thread), signal, CONTEXT_IP(context), status);
    ArchIrqStateEnable();
    ThreadExit(EXIT_FAILURE);
#endif
}

oserr_t
SignalProcessQueued(
    _In_ Thread_t*  thread,
    _In_ Context_t* context)
{
    ThreadSignal_t threadSignal;
    uintptr_t      stack;
    uintptr_t      handler;
    size_t         flags;
    size_t         bytesRead;
    oserr_t        status;
    TRACE("SignalProcessQueued(thread=0x%" PRIxIN ", context=" PRIxIN ")", thread, context);

    if (!thread || !context) {
        return OS_EOK;
    }

#ifndef __OSCONFIG_DISABLE_SIGNALLING
    // Protect against signals received before the signal handler
    // has been installed
    handler = MemorySpaceSignalHandler(thread->MemorySpace);
    if (!handler) {
        return OS_EOK;
    }

    for (;;) {
        // Look at the next signal without removing it. It is only removed once
        // its frame has been written, or once it is clear it can never be.
        bytesRead = streambuffer_stream_in(
            thread->Signaling.Signals,
            &threadSignal,
            sizeof(ThreadSignal_t),
            &(streambuffer_rw_options_t) {
                .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_PEEK,
                .async_context = NULL,
                .deadline = NULL
            }
        );
        if (!bytesRead) {
            break;
        }

        // A separate stack means the thread's signal stack, the same stack that
        // hardware traps use. Otherwise the frame goes on the current user stack.
        stack = 0;
        if (threadSignal.Flags & SIGNAL_FLAG_SEPERATE_STACK) {
            stack = (uintptr_t)thread->Contexts[THREADING_CONTEXT_SIGNAL];
        }

        flags = ((uint32_t)threadSignal.Signal << 24 | threadSignal.Flags);
        status = ArchThreadContextPushInterceptor(
            context,
            stack,
            handler,
            flags,
            (uintptr_t)threadSignal.Argument,
            0
        );

        // Another thread holds the mapping lock. Leave this and later signals
        // queued, as the caller may not be allowed to wait. SyscallHandle tries
        // again. For the others the signals are added the next time the thread
        // returns to userspace.
        if (status == OS_EBUSY) {
            TRACE("SignalProcessQueued: mappings busy, keeping signal %i queued", threadSignal.Signal);
            return OS_EBUSY;
        }

        // The stack is not writable userspace memory. The handler cannot run
        // for this signal, so it is dropped instead of being retried forever.
        if (status != OS_EOK) {
            ERROR("SignalProcessQueued: dropping signal %i for thread %s, stack is not writable: %u",
                  threadSignal.Signal, ThreadName(thread), status);
        }

        bytesRead = streambuffer_stream_in(
            thread->Signaling.Signals,
            &threadSignal,
            sizeof(ThreadSignal_t),
            &(streambuffer_rw_options_t) {
                .flags = STREAMBUFFER_NO_BLOCK,
                .async_context = NULL,
                .deadline = NULL
            }
        );
        if (bytesRead != sizeof(ThreadSignal_t)) {
            ERROR("SignalProcessQueued: signal queue for thread %s changed while reading", ThreadName(thread));
            break;
        }
        atomic_fetch_sub(&thread->Signaling.Pending, 1);
    }
#endif // !__OSCONFIG_DISABLE_SIGNALLING
    return OS_EOK;
}
