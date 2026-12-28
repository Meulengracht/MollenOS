/**
 * Copyright 2018, Philip Meulengracht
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
 * Cross-CPU function call (TXU) messaging and software interrupt handlers.
 */

#define __MODULE "irqs"
//#define __TRACE

#include <arch/interrupts.h>
#include <arch/utils.h>
#include <assert.h>
#include <component/cpu.h>
#include <component/timer.h>
#include <debug.h>
#include <os/barrier.h>
#include <heap.h>
#include <interrupts/interrupts.h>
#include <machine.h>

static uuid_t         InterruptHandlers[CpuFunctionCount] = {0 };
static MemoryCache_t* TxuMessageCache                     = NULL;
static queue_t        TxuReusableBin                      = QUEUE_INIT;

// Stops this core for good. The state tells ProcessorWaitForOthersHalted
// that the core no longer runs. The halt is repeated, as an x86 core leaves
// HLT again on a non-maskable interrupt.
irqstatus_t
ProcessorHaltHandler(
    _In_ InterruptFunctionTable_t* NotUsed,
    _In_ void*                      NotUsedEither)
{
    _CRT_UNUSED(NotUsed);
    _CRT_UNUSED(NotUsedEither);
    CpuCoreSetState(CpuCoreCurrent(), CpuStateShutdown);
    for (;;) {
        ArchProcessorHalt();
    }
    return IRQSTATUS_HANDLED;
}

irqstatus_t
FunctionExecutionInterruptHandler(
    _In_ InterruptFunctionTable_t* NotUsed,
    _In_ void*                     NotUsedEither)
{
    SystemCpuCore_t*    Core = CpuCoreCurrent();
    TxuMessage_t*       Message;
    element_t*          Element;
    TxuFunction_t       Function;
    void*               Argument;
    TxuMessageStorage_t Storage;
    TRACE("FunctionExecutionInterruptHandler(%u)", Core->Id);

    _CRT_UNUSED(NotUsed);
    _CRT_UNUSED(NotUsedEither);

    Element = CpuCorePopQueuedIpc(Core);
    while (Element != NULL) {
        Message = Element->value;

        // Read everything that is needed before the function runs. A message
        // stored by its sender must not be touched after that. The wake of a
        // thread is one: the thread can run, block and be woken again, which
        // sends the same message again, or it can end and be freed.
        Function = Message->Handler;
        Argument = Message->Argument;
        Storage  = Message->Storage;
        atomic_store(&Message->Delivered, 1);

        Function(Argument);

        // Only a pool message goes in the bin, where the next send can take it.
        if (Storage == TxuMessageStoragePool) {
            queue_push(&TxuReusableBin, Element);
        }
        Element = CpuCorePopQueuedIpc(Core);
    }
    return IRQSTATUS_HANDLED;
}

// Takes a message from the bin of used messages, or from the cache when the bin
// is empty. Returns NULL when all messages of the cache are in use.
static TxuMessage_t*
__AllocatePoolMessage(void)
{
    element_t* element = queue_pop(&TxuReusableBin);

    if (element != NULL) {
        return element->value;
    }
    return MemoryCacheAllocate(TxuMessageCache);
}

// Fills in a message, queues it on the core and sends the interrupt. The order
// matters: the target core can take the message as soon as it is queued, so it
// must be complete by then. A message stored by the caller can be sent again from
// that moment, so nothing here may touch it after CpuCoreQueueIpc. When the
// interrupt cannot be sent the message stays queued.
static oserr_t
__QueueMessage(
    _In_ uuid_t                  coreId,
    _In_ SystemCpuFunctionType_t type,
    _In_ TxuMessage_t*           message,
    _In_ TxuMessageStorage_t     storage,
    _In_ TxuFunction_t           function,
    _In_ void*                   argument)
{
    ELEMENT_INIT(&message->Header, 0, message);
    message->Storage  = storage;
    message->Handler  = function;
    message->Argument = argument;
    atomic_store(&message->Delivered, 0);
    smp_wmb();

    CpuCoreQueueIpc(GetProcessorCore(coreId), type, &message->Header);
    return ArchProcessorSendInterrupt(coreId, InterruptHandlers[type]);
}

oserr_t
TxuMessageSendStored(
    _In_ uuid_t        coreId,
    _In_ TxuMessage_t* message,
    _In_ TxuFunction_t function,
    _In_ void*         argument)
{
    oserr_t oserr;

    assert(GetProcessorCore(coreId) != NULL);
    assert(InterruptHandlers[CpuFunctionCustom] != UUID_INVALID);
    assert(message != NULL);
    assert(function != NULL);

    oserr = __QueueMessage(
        coreId,
        CpuFunctionCustom,
        message,
        TxuMessageStorageCaller,
        function,
        argument
    );
    if (oserr != OS_EOK) {
        ERROR("[txu] [send] failed to interrupt core %u: %u, its message stays queued", coreId, oserr);
    }
    return oserr;
}

oserr_t
TxuMessageSend(
    _In_ uuid_t                  CoreId,
    _In_ SystemCpuFunctionType_t Type,
    _In_ TxuFunction_t           Function,
    _In_ void*                   Argument,
    _In_ int                     Asynchronous)
{
    TxuMessage_t* Message;
    oserr_t       Status;
    
    assert(GetProcessorCore(CoreId) != NULL);
    assert(Type < CpuFunctionCount);
    assert(InterruptHandlers[Type] != UUID_INVALID);
    assert(Function != NULL);
    
    Message = __AllocatePoolMessage();
    if (Message == NULL) {
        ERROR("[txu] [send] no free message for core %u (type %i), nothing was sent", CoreId, Type);
        return OS_EBUFFER;
    }

    Status = __QueueMessage(CoreId, Type, Message, TxuMessageStoragePool, Function, Argument);
    if (Status != OS_EOK) {
        if (!Asynchronous) {
            ERROR("[txu] [send] failed to execute a synchronous handler");
        }
        return Status;
    }
    
    if (!Asynchronous) {
        OSTimestamp_t deadline;
        int           tries = 100;
        SystemTimerGetMonotonicTime(&deadline);
        do {
            OSTimestampAddNsec(&deadline, &deadline, 10 * NSEC_PER_MSEC);
            SystemTimerStall(&deadline);
        } while(atomic_load(&Message->Delivered) == 0 && (--tries) > 0);
        if (!tries) {
            ERROR("[txu] [send] timeout executing synchronous handler");
        }
    }
    return Status;
}

void
InitializeInterruptHandlers(void)
{
    InterruptDescriptor_t Interrupt = { { 0 } };
    int                   MinimumCount;
    int                   i;

    MinimumCount = atomic_load(&GetMachine()->NumberOfCores);
    MinimumCount *= 8; // Allow each core to queue up 8 messages

    // Disable SMP optimizations, we run too quickly out of cache elements, and we
    // are not allowed to expand the cache as it can cause issues with memory sync.
    // Also set a minimum slab count based on the number of cores in the system
    TxuMessageCache = MemoryCacheCreate("txu_message_cache", sizeof(TxuMessage_t), 0, 
        MinimumCount, HEAP_SLAB_NO_ATOMIC_CACHE | HEAP_INITIAL_SLAB | HEAP_SINGLE_SLAB, 
        NULL, NULL);
    assert(TxuMessageCache != NULL);
    
    // Initialize the interrupt handlers array
    for (i = 0; i < CpuFunctionCount; i++) {
        InterruptHandlers[i] = UUID_INVALID;
    }

    // Install default software interrupts
    Interrupt.Vectors[0]            = INTERRUPT_NONE;
    Interrupt.Pin                   = INTERRUPT_NONE;
    Interrupt.Line                  = INTERRUPT_NONE;
    
    // Halt
    Interrupt.ResourceTable.Handler = ProcessorHaltHandler;
    InterruptHandlers[CpuFunctionHalt] = InterruptRegister(&Interrupt,
                                                           INTERRUPT_SOFT | INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE);

    // Custom
    Interrupt.Line                  = INTERRUPT_NONE;
    Interrupt.ResourceTable.Handler = FunctionExecutionInterruptHandler;
    InterruptHandlers[CpuFunctionCustom] = InterruptRegister(&Interrupt,
                                                             INTERRUPT_SOFT | INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE);
    MemorySpaceSyncInitialize();
}
