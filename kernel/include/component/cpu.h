/**
 * MollenOS
 *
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
 * System Component Infrastructure 
 * - The Central Processing Unit Component is one of the primary actors
 *   in a domain.
 * 
 * The processor object is the primary object and represents a physical
 * processor. A processor contains multiple core objects, and each core object
 * represents a physical core inside a processor. Each core object can contain
 * a number of TXU (Thread eXecution Units). The usual number would be one 
 * or two (HT). Each of these TXU's has the ability to schedule threads, handle
 * interrupts, send messages etc.
 * 
 */

#ifndef __COMPONENT_CPU__
#define __COMPONENT_CPU__

#include <arch/platform.h>
#include <ds/queue.h>
#include <memoryspace.h>
#include <threading.h>
#include <scheduler.h>

#define __CPU_MAX_COUNT 256

typedef void(*TxuFunction_t)(void*);
DECL_STRUCT(SystemCpuCore);

typedef enum SystemCpuState {
    CpuStateUnavailable     = 0x0U,
    CpuStateShutdown        = 0x1U,
    CpuStateRunning         = 0x2U,

    CpuStateInterruptActive = 0x10000U
} SystemCpuState_t;

typedef enum SystemCpuFunctionType {
    CpuFunctionHalt,
    CpuFunctionCustom,

    CpuFunctionCount
} SystemCpuFunctionType_t;

// Where the memory of a TxuMessage_t lives. This decides what the target core
// does with the message after it has run the callback.
typedef enum TxuMessageStorage {
    // Taken from the fixed pool. The target core gives it back to the pool.
    TxuMessageStoragePool,

    // Part of a structure of the sender. The target core never puts it in the
    // pool, and never touches it once the callback has started.
    TxuMessageStorageCaller
} TxuMessageStorage_t;

// A callback request that waits in the queue of a core.
typedef struct TxuMessage {
    element_t           Header;
    TxuMessageStorage_t Storage;
    _Atomic(int)        Delivered;
    TxuFunction_t       Handler;
    void*               Argument;
} TxuMessage_t;

/**
 * @brief Counts the walks of the interrupt table on one core.
 *
 * A walk is one run through the handlers of an interrupt. Only the core itself
 * writes the two counters, and any core may read them. All accesses use the
 * sequentially consistent atomics, as kernel/interrupts/core/internal.h explains.
 */
typedef struct CpuInterruptWalks {
    // Walks in progress. More than one when a handler of a walk dispatches
    // another interrupt.
    _Atomic(unsigned int) Depth;

    // How often Depth went back to zero. It may wrap.
    _Atomic(unsigned int) Finished;
} CpuInterruptWalks_t;

typedef struct SystemCpu {
    char               Vendor[16];     // zero terminated string
    char               Brand[64];      // zero terminated string
    int                NumberOfCores;  // always minimum 1
    SystemCpuCore_t*   Cores;
    struct SystemCpu*  Link;
    PlatformCpuBlock_t PlatformData;
} SystemCpu_t;

#define SYSTEM_CPU_INIT { { 0 }, { 0 }, 0, NULL, NULL }

/**
 * @brief Sets up the boot processor and registers its first core.
 *
 * Call during platform startup with both records allocated. The architecture code
 * fills in the processor details and core ID before the core is added to the table.
 *
 * @param cpu Processor record to initialize.
 * @param core Preallocated record for the calling boot core.
 */
KERNELAPI void KERNELABI
CpuInitializePlatform(
        _In_ SystemCpu_t*     cpu,
        _In_ SystemCpuCore_t* core);

/**
 * @brief If multiple cores are present this will boot them up. If multiple domains are present
 * it will boot all primary cores in each domain, then boot up rest of cores in our own domain.
 */
KERNELAPI void KERNELABI
CpuEnableMultiProcessorMode(void);

/**
 * @brief Allocates and registers another core in a processor's core list.
 *
 * Call during processor discovery after the boot core has been installed and the
 * processor reports multiple cores. coreId must be unused and below __CPU_MAX_COUNT.
 *
 * @param cpu Processor whose core list receives the new record.
 * @param coreId Hardware core ID used for direct lookup.
 * @param initialState Core state before startup.
 * @param external Nonzero for a core outside the current domain.
 */
KERNELAPI void KERNELABI
CpuCoreRegister(
        _In_ SystemCpu_t*     cpu,
        _In_ uuid_t           coreId,
        _In_ SystemCpuState_t initialState,
        _In_ int              external);

/**
 * @brief Sets up the calling core's memory space and idle thread, then runs it.
 *
 * The core must already be registered and have a working boot stack. Startup
 * installs per-core data, enables interrupts and scheduling, then enters the idle
 * loop. A domain's first core also starts the remaining cores in that domain.
 * Does not return.
 */
KERNELAPI void KERNELABI
CpuCoreStart(void);

/**
 * @brief Asks the architecture code to start a registered secondary core.
 *
 * @param core Core record with the platform startup data already filled in.
 */
KERNELAPI void KERNELABI
StartApplicationCore(
    _In_ SystemCpuCore_t* core);

/**
 * @brief Queues a callback request and sends an interrupt to a registered core.
 *
 * Interrupt handlers and the message cache must be initialized. Function and its
 * Argument must be usable on the target core. Keep any pointed-to data valid until
 * the callback is done. Delivered is set before the handler runs, so waiting for
 * it does not guarantee that the callback has finished.
 *
 * The message comes from a small pool of fixed size. When the pool is empty the
 * call fails with OS_EBUFFER, and nothing has been queued. Function will not run,
 * so the caller must release what the callback would have released.
 *
 * The message is queued before the interrupt is sent. Any other error is a delivery
 * error, which leaves the message queued. Callbacks that release references must
 * still do so if they run later.
 *
 * @param CoreId Registered destination core.
 * @param Type Interrupt and queue to use. CpuFunctionCustom executes Function.
 * @param Function Callback to invoke on the destination core. Must not be NULL.
 * @param Argument Value passed to Function without copying pointed-to data.
 * @param Asynchronous Nonzero to return after sending. Zero waits for the core
 *                     to take the message, with a bounded wait that logs a timeout.
 * @return OS_EBUFFER when no message was free, else the interrupt delivery status.
 *         A wait timeout does not change that status.
 */
KERNELAPI oserr_t KERNELABI
TxuMessageSend(
        _In_ uuid_t                  CoreId,
        _In_ SystemCpuFunctionType_t Type,
        _In_ TxuFunction_t           Function,
        _In_ void*                   Argument,
        _In_ int                     Asynchronous);

/**
 * @brief Allocates the TXU message pool and registers the halt and function
 * execution software interrupts.
 *
 * Call once during interrupt initialization, after the interrupt table is
 * constructed.
 */
KERNELAPI void KERNELABI
InitializeInterruptHandlers(void);

/**
 * @brief Queues a callback request in a message that the caller stores, and sends
 * an interrupt to a registered core. Takes nothing from the message pool.
 *
 * Use this when many requests can be on their way at once, such as thread wakes,
 * or when the request must not fail for lack of a message, such as signals.
 * The message must stay allocated, and must not be sent again, until Function
 * has started on the target core. From then on it can be sent again, even
 * before Function returns. Returns without waiting for the target core.
 *
 * The message is queued before the interrupt is sent. A delivery error leaves it
 * queued, and Function runs when the core takes its next function interrupt.
 *
 * @param coreId Registered destination core.
 * @param message Message to fill in and queue. It needs no setup by the caller.
 * @param function Callback to invoke on the destination core. Must not be NULL.
 * @param argument Value passed to function without copying pointed-to data.
 * @return The interrupt delivery status.
 */
KERNELAPI oserr_t KERNELABI
TxuMessageSendStored(
        _In_ uuid_t        coreId,
        _In_ TxuMessage_t* message,
        _In_ TxuFunction_t function,
        _In_ void*         argument);

/**
 * @brief Sends the same callback request to running cores in the current domain.
 *
 * Without a current domain, uses the machine's processor core list. The callback
 * may run on several cores, so shared Argument data needs suitable synchronization.
 * The data lifetime and completion rules are those of TxuMessageSend.
 *
 * @param ExcludeSelf Nonzero to skip the calling core.
 * @param Type Interrupt and queue to use.
 * @param Function Callback to send. Must not be NULL.
 * @param Argument Value passed unchanged to every callback.
 * @param Asynchronous Nonzero to send without waiting for each core to take its message.
 * @return Number of sends that returned OS_EOK.
 */
KERNELAPI int KERNELABI
ProcessorMessageSend(
    _In_ int                     ExcludeSelf,
    _In_ SystemCpuFunctionType_t Type,
    _In_ TxuFunction_t           Function,
    _In_ void*                   Argument,
    _In_ int                     Asynchronous);

/**
 * @brief Asks every running core except the calling one to halt.
 *
 * Covers the cores of every domain, or the machine's processor when there are
 * no domains. Sends the halt interrupt and returns without waiting. A core
 * that takes it sets its state to CpuStateShutdown and stops for good with
 * interrupts disabled. Used by a kernel panic and by the power system call.
 *
 * @return The number of cores the halt request was sent to.
 */
KERNELAPI int KERNELABI
ProcessorHaltOthers(void);

/**
 * @brief Waits until no core other than the calling one is running.
 *
 * Call after ProcessorHaltOthers, with the system timer working. Checks every
 * 10 ms, for at most timeoutMs milliseconds.
 *
 * @param timeoutMs Longest time to wait.
 * @return OS_EOK when every other core has halted, OS_ETIMEOUT when some still
 *         run. The cores that still run are logged.
 */
KERNELAPI oserr_t KERNELABI
ProcessorWaitForOthersHalted(
    _In_ unsigned int timeoutMs);

/**
 * @brief Looks up a core in the table populated during processor startup.
 *
 * @param coreId Core ID below __CPU_MAX_COUNT.
 * @return The registered record, or NULL if that table entry is unused.
 */
KERNELAPI SystemCpuCore_t* KERNELABI
GetProcessorCore(
        _In_ uuid_t coreId);

/**
 * @brief Looks up the calling core using its hardware core ID.
 *
 * @return The core record, or NULL before that core has been registered.
 */
KERNELAPI SystemCpuCore_t* KERNELABI
CpuCoreCurrent(void);

/**
 * @brief Records an interrupt entry and finishes any thread awaiting stack cleanup.
 *
 * Call on a registered core with interrupts disabled, before running its handler.
 * The outer interrupt saves the register context. A nested interrupt only
 * increases the nesting count, since it may still be using the stack of the
 * outgoing thread.
 *
 * At the next outer entry, the preceding interrupt has returned on the selected
 * thread's stack. PendingFinish is cleared before ThreadingFinish is called, so
 * that thread is finished once. Nested interrupts are enabled afterwards when
 * configured. Pair every entry with CpuCoreExitInterrupt.
 *
 * Interrupt priorities are not handled here. An architecture that has them
 * raises and restores its priority around the shared code (see
 * CpuCoreSetPriority).
 *
 * @param InterruptContext Registers saved at interrupt entry.
 */
KERNELAPI void KERNELABI
CpuCoreEnterInterrupt(
    _In_ Context_t* InterruptContext);

/**
 * @brief Runs one step of the idle loop: finishes an ended thread, then halts.
 *
 * Call in a loop from the core's idle thread, outside an interrupt. A core
 * without a runnable thread or a sleep deadline has no timer set, so its next
 * interrupt can be far away. A thread that ended just before (see
 * CpuCoreDeferFinish) is therefore finished here, before the core halts.
 * Interrupts are off from that check to the halt, so no thread can end in
 * between. Returns with interrupts enabled after the interrupt that ended the
 * halt has been handled.
 */
KERNELAPI void KERNELABI
CpuCoreIdleStep(void);

/**
 * @brief Records a terminating thread to finish once its kernel stack is unused.
 *
 * Call from ThreadingAdvance on the current core with interrupts disabled, after
 * selecting the next thread. The outgoing thread must be TERMINATING or STOPPED,
 * and removed from scheduling. Its kernel stack is still used by the current
 * interrupt return, so releasing the scheduler reference here could allow that
 * stack to be freed.
 *
 * Only one thread can wait in PendingFinish. The slot must be empty on entry.
 * The next outer CpuCoreEnterInterrupt clears it and calls ThreadingFinish. If
 * the core goes idle first, CpuCoreIdleStep does so before it halts. The old
 * stack is unused in both places. This call adds no reference.
 *
 * @param core The calling core.
 * @param threadHandle Outgoing thread ID. The core becomes responsible for passing
 *                     its existing scheduler reference to ThreadingFinish.
 */
KERNELAPI void KERNELABI
CpuCoreDeferFinish(
    _In_ SystemCpuCore_t* core,
    _In_ uuid_t           threadHandle);

/**
 * @brief Leaves an interrupt and selects the register context to restore.
 *
 * Must match an earlier CpuCoreEnterInterrupt on this core. A nested return uses
 * its supplied context. The outer return uses the core's saved context, which
 * the scheduler may have changed to run another thread. Returns with interrupts
 * disabled.
 *
 * @param InterruptContext Registers saved for this interrupt.
 * @return Context for the architecture code to restore during interrupt return.
 */
KERNELAPI Context_t* KERNELABI
CpuCoreExitInterrupt(
    _In_ Context_t* InterruptContext);

/**
 * @brief Removes the next custom callback message from a core's queue.
 *
 * @param cpuCore Core whose CpuFunctionCustom queue is read, or NULL.
 * @return The message's list element, or NULL for an empty queue or NULL core.
 */
KERNELAPI element_t* KERNELABI
CpuCorePopQueuedIpc(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Adds a message to the selected core queue without sending an interrupt.
 *
 * Keep the message allocated until the destination has processed it.
 *
 * @param cpuCore Destination core. NULL does nothing.
 * @param functionType Queue index below CpuFunctionCount.
 * @param element Message list element to insert.
 */
KERNELAPI void KERNELABI
CpuCoreQueueIpc(
        _In_ SystemCpuCore_t*        cpuCore,
        _In_ SystemCpuFunctionType_t functionType,
        _In_ element_t*              element);

/**
 * @brief Reads the hardware core ID stored during registration.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return The core ID, or UUID_INVALID for NULL.
 */
KERNELAPI uuid_t KERNELABI
CpuCoreId(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Stores the hardware core ID inside a core record during startup.
 *
 * @param cpuCore Core to update. NULL does nothing.
 * @param coreId  Hardware core ID to store.
 */
KERNELAPI void KERNELABI
CpuCoreSetId(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ uuid_t           coreId);

/**
 * @brief Replaces the stored core state and its status bits.
 *
 * @param cpuCore Core to update. NULL does nothing.
 * @param cpuState Complete new state, including any status bits to keep.
 */
KERNELAPI void KERNELABI
CpuCoreSetState(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ SystemCpuState_t cpuState);

/**
 * @brief Reads the stored core state and status bits.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return The state, or CpuStateUnavailable for NULL.
 */
KERNELAPI SystemCpuState_t KERNELABI
CpuCoreState(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Reads the next core in the processor's linked list.
 *
 * @param cpuCore Current core, or NULL.
 * @return The next core, or NULL at the end of the list or for NULL input.
 */
KERNELAPI SystemCpuCore_t* KERNELABI
CpuCoreNext(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Reads the interrupt walk counters stored inside a core record.
 *
 * Both counters are zero from the registration of the core until its first
 * interrupt.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return Pointer to its counters, or NULL. The core record contains the storage.
 */
KERNELAPI CpuInterruptWalks_t* KERNELABI
CpuCoreInterruptWalks(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Reads the architecture-specific data stored inside a core record.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return Pointer to its platform data, or NULL. The core record contains the storage.
 */
KERNELAPI PlatformCpuCoreBlock_t* KERNELABI
CpuCorePlatformBlock(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Stores the interrupt priority that the core's current thread runs at.
 *
 * CpuCoreSetCurrentThread sets it when the scheduler selects a thread. This only
 * updates the core record and never changes interrupt hardware. The architecture
 * may apply the value when it leaves the outer interrupt. x86 also stores the
 * priority of the interrupted thread here at the outer entry, and writes the
 * value to the task priority register of the local APIC at the outer exit
 * (X86InterruptHandle). AArch64 does not use it.
 *
 * @param cpuCore Core to update. NULL does nothing.
 * @param priority Priority value to store.
 */
KERNELAPI void KERNELABI
CpuCoreSetPriority(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ int              priority);

/**
 * @brief Reads the interrupt priority stored by CpuCoreSetPriority.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return The stored priority, or zero for NULL.
 */
KERNELAPI int KERNELABI
CpuCorePriority(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Records the selected thread and its scheduler priority.
 *
 * Call during startup or scheduling while the core cannot switch threads. This
 * sets the software record. The scheduler must also install the thread's address
 * space and register context before returning from the interrupt.
 *
 * @param cpuCore Core to update. NULL does nothing.
 * @param thread Selected thread with an existing scheduler reference.
 */
KERNELAPI void KERNELABI
CpuCoreSetCurrentThread(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ Thread_t*        thread);

/**
 * @brief Reads the thread currently selected on a core.
 *
 * The pointer adds no reference and can change on the next scheduling step.
 * Callers inspecting another core must keep the result valid while using it.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return Selected thread, or NULL before threading starts or for NULL input.
 */
KERNELAPI Thread_t* KERNELABI
CpuCoreCurrentThread(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Reads the idle thread record stored inside a core.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return Pointer to the embedded record, or NULL. ThreadingEnable initializes it.
 */
KERNELAPI Thread_t* KERNELABI
CpuCoreIdleThread(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Reads the scheduler data stored inside a core.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return Pointer to the embedded scheduler, or NULL.
 */
KERNELAPI Scheduler_t* KERNELABI
CpuCoreScheduler(
        _In_ SystemCpuCore_t* cpuCore);

/**
 * @brief Selects the saved registers to restore on the outer interrupt return.
 *
 * Call while handling an interrupt on this core, with scheduling changes protected
 * by disabling interrupts. This can select a different thread's saved context.
 *
 * @param cpuCore Core to update. NULL does nothing.
 * @param context Saved register context to install for return.
 */
KERNELAPI void KERNELABI
CpuCoreSetInterruptContext(
        _In_ SystemCpuCore_t* cpuCore,
        _In_ Context_t*       context);

/**
 * @brief Reads the context selected for the outer interrupt return.
 *
 * @param cpuCore Core to inspect, or NULL.
 * @return Saved register context, or NULL outside an outer interrupt or for NULL input.
 */
KERNELAPI Context_t* KERNELABI
CpuCoreInterruptContext(
        _In_ SystemCpuCore_t* cpuCore);

#endif // !__COMPONENT_CPU__
