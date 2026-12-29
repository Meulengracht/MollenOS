/**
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
 * System call interface
 */

//#define __TRACE

#include <assert.h>
#include <arch/cpu.h>
#include <os/types/capabilities.h>
#include <os/types/interrupt_controller.h>
#include <os/types/interrupt_group.h>
#include <os/types/acpi_pci.h>
#include <os/types/firmware.h>
#include <os/types/video.h>
#include <os/types/deviceio.h>
#include <os/futex.h>
#include <os/types/grants.h>
#include <os/types/dma_region.h>
#include <os/types/shm.h>
#include <os/types/thread.h>
#include <os/types/memory.h>
#include <os/types/time.h>
#include <os/types/syscall.h>
#include <os/types/query.h>
#include <os/types/power.h>

#include <arch/thread.h>
#include <debug.h>
#include <handles/set.h>
#include <ipc_context.h>
#include <threading.h>

DECL_STRUCT(InterruptGroupRequest);
DECL_STRUCT(InterruptGroupResult);
DECL_STRUCT(InterruptBindRequest);
DECL_STRUCT(InterruptResourceTable);
DECL_STRUCT(InterruptMessageControllerIdentity);
DECL_STRUCT(DeviceInterruptMessage);
DECL_STRUCT(InterruptBusAttachRequest);
DECL_STRUCT(OSDmaAttachmentParameters);
DECL_STRUCT(OSDmaAttachmentId);
DECL_STRUCT(OSDmaAttachmentEvent);
DECL_STRUCT(OSDmaBindParameters);
DECL_STRUCT(OSDmaBoundOpenParameters);
DECL_STRUCT(OSDmaStopTicket);
DECL_STRUCT(OSDmaBindingResult);
DECL_STRUCT(OSDmaDomainParameters);
DECL_STRUCT(OSDmaDomainId);
DECL_STRUCT(OSDmaTranslatedAttachmentParameters);

struct MemoryMappingParameters;
struct SHMRegionRange;
struct SHMRegionSession;

///////////////////////////////////////////////
// Operating System Interface
// - Protected, services/modules

// System specific system calls
extern oserr_t ScSystemDebug(enum OSSysLogLevel level, const char* message, size_t length);
extern oserr_t ScLogRead(const uint64_t* sequence, void* buffer, size_t bufferSize, OSKernelLogReadResult_t* result);
extern oserr_t ScMapBootFramebuffer(void** bufferOut);
extern oserr_t ScMapRamdisk(void** bufferOut, size_t* lengthOut);
extern oserr_t ScCapabilityGrant(Capabilities_t capabilities, uuid_t memorySpaceHandle);

// Phoenix system calls
extern oserr_t ScCreateMemorySpace(unsigned int flags, MemorySpaceCreateResult_t* resultOut);
extern oserr_t ScGetThreadMemorySpaceHandle(uuid_t threadHandle, uuid_t* handleOut);
extern oserr_t ScCreateMemorySpaceMapping(uuid_t handle, struct MemoryMappingParameters* mappingParameters, void** addressOut);

// Driver system calls
extern oserr_t ScFirmwareQuery(OSFirmwareInfo_t* infoOut);
extern oserr_t ScFirmwareTableLocate(const OSFirmwareTableKey_t* key, OSFirmwareTable_t* tableOut);
extern oserr_t ScFirmwareTableRead(const OSFirmwareTableKey_t* key, void* buffer, size_t size, size_t* lengthOut);
extern oserr_t ScFirmwareTableMap(const OSFirmwareTableKey_t* key, const void** mappingOut, size_t* lengthOut);
extern oserr_t ScFirmwareMemoryMap(const OSFirmwareMemoryRequest_t* request, OSFirmwareMemoryMapping_t* mappingOut);
extern oserr_t ScFirmwareMemoryUnmap(void* address, size_t length);
extern oserr_t ScFirmwareMemoryQuery(const OSFirmwareMemoryRange_t* range, OSFirmwareMemoryEntry_t* entryOut);
extern oserr_t ScFirmwareDmaQuery(const OSFirmwareDmaQuery_t* query, OSFirmwareDmaRoute_t* routeOut);
extern oserr_t ScFirmwareSleepValuesSet(uint32_t sleepState, uint8_t sleepTypeA, uint8_t sleepTypeB);

extern oserr_t ScIoSpaceRegister(DeviceIo_t* ioSpace);
extern oserr_t ScIoSpaceAcquire(DeviceIo_t* IoSpace);
extern oserr_t ScIoSpaceRelease(DeviceIo_t* ioSpace);
extern oserr_t ScIoSpaceDestroy(DeviceIo_t* ioSpace);
extern oserr_t ScIoSpaceMap(uuid_t, size_t, size_t, uintptr_t*);

extern oserr_t ScInterruptAllocate(InterruptGroupRequest_t*, InterruptGroupResult_t*);
extern oserr_t ScInterruptBind(uuid_t, InterruptBindRequest_t*);
extern oserr_t ScInterruptEnable(uuid_t);
extern oserr_t ScInterruptDisable(uuid_t);
extern oserr_t ScInterruptRelease(uuid_t);

extern oserr_t ScInterruptBusHandlerCreate(uuid_t*);
extern oserr_t ScInterruptBusHandlerBind(uuid_t, const InterruptResourceTable_t*);
extern oserr_t ScInterruptBusHandlerRelease(uuid_t);
extern oserr_t ScInterruptBusAttach(const InterruptBusAttachRequest_t*);
extern oserr_t ScInterruptBusStatus(uuid_t, uuid_t, uuid_t);
extern oserr_t ScInterruptBusClose(uuid_t, uuid_t, uuid_t);

extern oserr_t ScInterruptGetMessage(uuid_t, uint32_t, DeviceInterruptMessage_t*);
extern oserr_t ScInterruptLineSourceResolve(const InterruptLineSourceIdentity_t*, uuid_t*, unsigned int*);
extern oserr_t ScInterruptMessageControllerResolve(const InterruptMessageControllerIdentity_t*, uuid_t*);
extern oserr_t ScGetProcessBaseAddress(uintptr_t* baseAddress);

extern oserr_t ScMapThreadMemoryRegion(uuid_t, uintptr_t, void**, void**);

///////////////////////////////////////////////
// Operating System Interface
// - Unprotected, all

// Threading system calls
extern oserr_t ScThreadCreate(ThreadEntry_t, void*, OSThreadParameters_t*, uuid_t*);
extern oserr_t ScThreadExit(int ExitCode);
extern oserr_t ScThreadJoin(uuid_t ThreadId, int* ExitCode);
extern oserr_t ScThreadDetach(uuid_t ThreadId);
extern oserr_t ScThreadSignal(uuid_t ThreadId, int SignalCode);
extern oserr_t ScThreadYield(void);
extern uuid_t  ScThreadGetCurrentId(void);
extern uuid_t  ScThreadCookie(void);
extern oserr_t ScThreadSetCurrentName(const char* ThreadName);
extern oserr_t ScThreadGetCurrentName(char* ThreadNameBuffer, size_t MaxLength);

// Synchronization system calls
extern oserr_t ScFutexWait(OSAsyncContext_t*, OSFutexParameters_t*);
extern oserr_t ScFutexWake(OSFutexParameters_t*);
extern oserr_t ScEventCreate(unsigned int, unsigned int, uuid_t*, atomic_int**);

// Memory system calls
extern oserr_t ScMemoryAllocate(void*, size_t, unsigned int, void**);
extern oserr_t ScMemoryFree(uintptr_t, size_t);
extern oserr_t ScMemoryProtect(void*, size_t, unsigned int, unsigned int*);
extern oserr_t ScMemoryQueryAllocation(void*, OSMemoryDescriptor_t*);
extern oserr_t ScMemoryQueryAttributes(void*, size_t, unsigned int*);

extern oserr_t ScSHMCreate(SHM_t*, SHMHandle_t*);
extern oserr_t ScSHMAttach(uuid_t, SHMHandle_t*);
extern oserr_t ScSHMAttachToken(const GrantToken_t*, SHMHandle_t*);
extern oserr_t ScSHMMap(SHMHandle_t*, size_t, size_t, unsigned int);
extern oserr_t ScSHMCommit(SHMHandle_t*, void*, size_t);
extern oserr_t ScSHMUnmap(SHMHandle_t*, void*, size_t);
extern oserr_t ScSHMDetach(SHMHandle_t*);
extern oserr_t ScSHMMetrics(uuid_t, int*, SHMSG_t*);

extern oserr_t ScCreateHandle(uuid_t, uint32_t, uuid_t*);
extern oserr_t ScHandleRegisterProvider(uuid_t, uuid_t*);
extern oserr_t ScHandleImport(const GrantToken_t*, uuid_t, uuid_t*);
extern oserr_t ScHandleValidate(uuid_t, const uint64_t*, uuid_t, uint32_t, uuid_t*);
extern oserr_t ScHandleProviderGetEvents(uuid_t, uuid_t*, uint32_t, uint32_t*);
extern oserr_t ScDestroyHandle(uuid_t Handle);
extern oserr_t ScLookupHandle(const char*, uuid_t*);
extern oserr_t ScSetHandleActivity(uuid_t, unsigned int);

extern oserr_t ScGrantTokenCreate(uuid_t, const GrantTokenOptions_t*, GrantToken_t*);
extern oserr_t ScGrantTokenRevoke(uuid_t);

extern oserr_t ScCreateHandleSet(unsigned int, uuid_t*);
extern oserr_t ScControlHandleSet(uuid_t, int, uuid_t, struct ioset_event*);
extern oserr_t ScListenHandleSet(uuid_t, OSAsyncContext_t*, HandleSetWaitParameters_t*, int*);

// Misc interface
extern oserr_t ScInstallSignalHandler(uintptr_t handler);
extern oserr_t ScFlushHardwareCache(int Cache, void* Start, size_t Length);
extern oserr_t ScSystemQuery(enum OSSystemQueryRequest, void*, size_t, size_t*);

// Timing interface
extern oserr_t ScSystemClockTick(enum OSClockSource, UInteger64_t*);
extern oserr_t ScSystemClockFrequency(enum OSClockSource, UInteger64_t*);
extern oserr_t ScSystemTime(enum OSTimeSource, OSTimestamp_t*);
extern oserr_t ScTimeSleep(OSTimestamp_t*, OSTimestamp_t*);
extern oserr_t ScTimeStall(UInteger64_t*);

extern oserr_t ScDmaManagerCreate(uuid_t*);
extern oserr_t ScDmaAttachmentRegister(uuid_t, const OSDmaAttachmentParameters_t*, OSDmaAttachmentId_t*);
extern oserr_t ScDmaManagerReadEvents(uuid_t, OSDmaAttachmentEvent_t*, uint32_t, uint32_t*);
extern oserr_t ScDmaAttachmentRemove(uuid_t, const OSDmaAttachmentId_t*);
extern oserr_t ScDmaAttachmentBind(uuid_t, const OSDmaBindParameters_t*, OSDmaBindingResult_t*);
extern oserr_t ScDmaAttachmentPrepareStop(uuid_t, const OSDmaAttachmentId_t*, OSDmaStopTicket_t*);
extern oserr_t ScDmaAttachmentCompleteStop(uuid_t, const OSDmaStopTicket_t*);
extern oserr_t ScDmaOpenBound(uuid_t, const OSDmaBoundOpenParameters_t*, uuid_t*);
extern oserr_t ScDmaDomainCreate(uuid_t, const OSDmaDomainParameters_t*, OSDmaDomainId_t*);
extern oserr_t ScDmaDomainDestroy(uuid_t, const OSDmaDomainId_t*);
extern oserr_t ScDmaAttachmentRegisterTranslated(uuid_t, const OSDmaTranslatedAttachmentParameters_t*,
                                                 OSDmaAttachmentId_t*);

extern oserr_t ScDmaAllocate(uuid_t, const struct DMARequirements*, struct OSDmaAllocationResult*);
extern oserr_t ScDmaCreateStorage(uuid_t, size_t, SHMHandle_t*);
extern oserr_t ScDmaMapShm(uuid_t, uuid_t, const struct OSDmaMapParameters*, struct OSDmaMappingResult*);
extern oserr_t ScDmaGetSegments(uuid_t, struct DMASegment*, uint32_t, uint32_t*);
extern oserr_t ScResourceRelease(uuid_t);
extern oserr_t ScShmAccessEnd(uuid_t, enum SHMAccessKind, size_t);
extern oserr_t ScShmAccessBegin(OSAsyncContext_t*, uuid_t, const struct SHMAccessBeginParameters*);
extern oserr_t ScShmAccessCreate(uuid_t, size_t, size_t, uuid_t*);

extern oserr_t ScShmRegionsRegister(uuid_t, const struct SHMRegionRange*, unsigned int);
extern oserr_t ScShmRegionSessionOpen(uuid_t, unsigned int, unsigned int, struct SHMRegionSession*);
extern oserr_t ScShmRegionBeginCpu(uuid_t, unsigned int, unsigned int, enum SHMCpuAccess);
extern oserr_t ScShmRegionEndCpu(uuid_t, unsigned int, unsigned int);
extern oserr_t ScDmaRegionSessionOpen(uuid_t, const OSBufferIdentity_t*, unsigned int, OSDmaRegionSession_t*);
extern oserr_t ScDmaRegionBeginUse(uuid_t, unsigned int, unsigned int, enum DMADirection);
extern oserr_t ScDmaRegionEndUse(uuid_t, unsigned int, unsigned int);
extern oserr_t ScAsyncQueueCreate(uuid_t, uuid_t*);
extern oserr_t ScAsyncQueueWait(uuid_t, int, OSTimestamp_t*);
extern oserr_t ScAsyncQueueCancel(uuid_t, OSAsyncContext_t*);
extern oserr_t ScSystemPower(enum OSSystemPowerKind);

// BEGIN GENERATED SYSCALL COUNT - tools/generate_syscalls.py
#define SYSTEM_CALL_COUNT 116
// END GENERATED SYSCALL COUNT

typedef size_t(*SystemCallHandlerFn)(void*,void*,void*,void*,void*);

#define DefineSyscall(Index, Fn) { Index, #Fn, ((uintptr_t)&(Fn)) }

// Syscall numbers and handlers are defined in syscalls.table.
static struct SystemCallDescriptor {
    int         Index;
    const char* Name;
    uintptr_t   HandlerAddress;
} g_systemCallsTable[SYSTEM_CALL_COUNT] = {
// BEGIN GENERATED SYSCALL TABLE - tools/generate_syscalls.py
    DefineSyscall(0, ScSystemDebug),
    DefineSyscall(1, ScLogRead),
    DefineSyscall(2, ScMapBootFramebuffer),
    DefineSyscall(3, ScMapRamdisk),
    DefineSyscall(4, ScCapabilityGrant),
    DefineSyscall(5, ScCreateMemorySpace),
    DefineSyscall(6, ScGetThreadMemorySpaceHandle),
    DefineSyscall(7, ScCreateMemorySpaceMapping),
    DefineSyscall(8, ScFirmwareQuery),
    DefineSyscall(9, ScFirmwareTableLocate),
    DefineSyscall(10, ScFirmwareTableRead),
    DefineSyscall(11, ScFirmwareTableMap),
    DefineSyscall(12, ScIoSpaceRegister),
    DefineSyscall(13, ScIoSpaceAcquire),
    DefineSyscall(14, ScIoSpaceMap),
    DefineSyscall(15, ScIoSpaceRelease),
    DefineSyscall(16, ScIoSpaceDestroy),
    DefineSyscall(17, ScInterruptAllocate),
    DefineSyscall(18, ScInterruptBind),
    DefineSyscall(19, ScInterruptEnable),
    DefineSyscall(20, ScInterruptDisable),
    DefineSyscall(21, ScInterruptLineSourceResolve),
    DefineSyscall(22, ScInterruptRelease),
    DefineSyscall(23, ScInterruptGetMessage),
    DefineSyscall(24, ScInterruptBusHandlerCreate),
    DefineSyscall(25, ScInterruptBusHandlerBind),
    DefineSyscall(26, ScInterruptBusHandlerRelease),
    DefineSyscall(27, ScInterruptBusAttach),
    DefineSyscall(28, ScInterruptBusStatus),
    DefineSyscall(29, ScInterruptBusClose),
    DefineSyscall(30, ScInterruptMessageControllerResolve),
    DefineSyscall(31, ScGetProcessBaseAddress),
    DefineSyscall(32, ScMapThreadMemoryRegion),
    DefineSyscall(33, ScThreadCreate),
    DefineSyscall(34, ScThreadExit),
    DefineSyscall(35, ScThreadSignal),
    DefineSyscall(36, ScThreadJoin),
    DefineSyscall(37, ScThreadDetach),
    DefineSyscall(38, ScThreadYield),
    DefineSyscall(39, ScThreadGetCurrentId),
    DefineSyscall(40, ScThreadCookie),
    DefineSyscall(41, ScThreadSetCurrentName),
    DefineSyscall(42, ScThreadGetCurrentName),
    DefineSyscall(43, ScFutexWait),
    DefineSyscall(44, ScFutexWake),
    DefineSyscall(45, ScEventCreate),
    DefineSyscall(46, IpcContextSendMultiple),
    DefineSyscall(47, ScMemoryAllocate),
    DefineSyscall(48, ScMemoryFree),
    DefineSyscall(49, ScMemoryProtect),
    DefineSyscall(50, ScMemoryQueryAllocation),
    DefineSyscall(51, ScMemoryQueryAttributes),
    DefineSyscall(52, ScSHMCreate),
    DefineSyscall(53, ScSHMAttachToken),
    DefineSyscall(54, ScSHMAttach),
    DefineSyscall(55, ScSHMMap),
    DefineSyscall(56, ScSHMCommit),
    DefineSyscall(57, ScSHMUnmap),
    DefineSyscall(58, ScSHMDetach),
    DefineSyscall(59, ScSHMMetrics),
    DefineSyscall(60, ScCreateHandle),
    DefineSyscall(61, ScHandleImport),
    DefineSyscall(62, ScDestroyHandle),
    DefineSyscall(63, ScLookupHandle),
    DefineSyscall(64, ScSetHandleActivity),
    DefineSyscall(65, ScHandleRegisterProvider),
    DefineSyscall(66, ScHandleValidate),
    DefineSyscall(67, ScHandleProviderGetEvents),
    DefineSyscall(68, ScGrantTokenCreate),
    DefineSyscall(69, ScGrantTokenRevoke),
    DefineSyscall(70, ScCreateHandleSet),
    DefineSyscall(71, ScControlHandleSet),
    DefineSyscall(72, ScListenHandleSet),
    DefineSyscall(73, ScInstallSignalHandler),
    DefineSyscall(74, ScFlushHardwareCache),
    DefineSyscall(75, ScSystemQuery),
    DefineSyscall(76, ScSystemClockTick),
    DefineSyscall(77, ScSystemClockFrequency),
    DefineSyscall(78, ScSystemTime),
    DefineSyscall(79, ScTimeSleep),
    DefineSyscall(80, ScTimeStall),
    DefineSyscall(81, ScDmaAllocate),
    DefineSyscall(82, ScDmaMapShm),
    DefineSyscall(83, ScDmaGetSegments),
    DefineSyscall(84, ScShmAccessCreate),
    DefineSyscall(85, ScShmAccessBegin),
    DefineSyscall(86, ScShmAccessEnd),
    DefineSyscall(87, ScResourceRelease),
    DefineSyscall(88, ScShmRegionsRegister),
    DefineSyscall(89, ScShmRegionSessionOpen),
    DefineSyscall(90, ScShmRegionBeginCpu),
    DefineSyscall(91, ScShmRegionEndCpu),
    DefineSyscall(92, ScDmaManagerCreate),
    DefineSyscall(93, ScDmaAttachmentRegister),
    DefineSyscall(94, ScDmaManagerReadEvents),
    DefineSyscall(95, ScDmaAttachmentRemove),
    DefineSyscall(96, ScDmaAttachmentBind),
    DefineSyscall(97, ScDmaOpenBound),
    DefineSyscall(98, ScDmaAttachmentPrepareStop),
    DefineSyscall(99, ScDmaAttachmentCompleteStop),
    DefineSyscall(100, ScDmaRegionSessionOpen),
    DefineSyscall(101, ScDmaRegionBeginUse),
    DefineSyscall(102, ScDmaRegionEndUse),
    DefineSyscall(103, ScAsyncQueueCreate),
    DefineSyscall(104, ScAsyncQueueWait),
    DefineSyscall(105, ScAsyncQueueCancel),
    DefineSyscall(106, ScSystemPower),
    DefineSyscall(107, ScDmaDomainCreate),
    DefineSyscall(108, ScDmaDomainDestroy),
    DefineSyscall(109, ScDmaAttachmentRegisterTranslated),
    DefineSyscall(110, ScFirmwareMemoryMap),
    DefineSyscall(111, ScFirmwareMemoryUnmap),
    DefineSyscall(112, ScFirmwareDmaQuery),
    DefineSyscall(113, ScFirmwareSleepValuesSet),
    DefineSyscall(114, ScDmaCreateStorage),
    DefineSyscall(115, ScFirmwareMemoryQuery),
// END GENERATED SYSCALL TABLE
};

Context_t*
SyscallHandle(
    _In_ Context_t* context)
{
    struct SystemCallDescriptor* handler;
    Thread_t*                    thread;
    OSAsyncContext_t*            asyncContext;
    uuid_t                       notificationHandle;
    size_t                       index = CONTEXT_SC_FUNC(context);
    size_t                       returnValue;

    // A thread whose exit was requested while it ran in user code does not start
    // another system call. This call does not return for such a thread.
    ThreadExitIfRequested();

    if (index >= SYSTEM_CALL_COUNT) {
        CONTEXT_SC_RET0(context) = (size_t)OS_EINVALPARAMS;
        return context;
    }

    handler = &g_systemCallsTable[index];

    TRACE("SyscallHandle %s", handler->Name);
    returnValue = ((SystemCallHandlerFn)handler->HandlerAddress)(
            (void*)CONTEXT_SC_ARG0(context), (void*)CONTEXT_SC_ARG1(context),
            (void*)CONTEXT_SC_ARG2(context), (void*)CONTEXT_SC_ARG3(context),
            (void*)CONTEXT_SC_ARG4(context));

    // Is the thread that is handling the system call a fork? Then the original
    // thread has already returned to userspace and this thread should notify
    // the main thread and then die peacefully. We also intentionally do not retrieve
    // the current thread before this point as we may be a different thread at exit
    // than we were on entry.
    thread = ThreadCurrentForCore(ArchProcessorCoreId());
    if (ThreadFlags(thread) & THREADING_FORKED) {
        asyncContext = ThreadSyscallContext(thread);
        notificationHandle = asyncContext->NotificationHandle;

        // Publishing completion allows another execution unit to resume and
        // release the job's context. Do not read it after the release store.
        __atomic_store_n(&asyncContext->ErrorCode, (oserr_t)returnValue, __ATOMIC_RELEASE);
        (void)MarkHandle(notificationHandle, 0x8);
        ThreadExit(0);
    }

    // The system call is complete and holds nothing of the kernel anymore, so
    // this is where a thread ends if its exit was requested during the call.
    ThreadExitIfRequested();

    // Set the return code for the context before exitting the syscall handler
    CONTEXT_SC_RET0(context) = returnValue;

    // Before returning to userspace code, queue up any signals that might
    // have been queued up for us. A program can expect that its handler has run
    // when an interrupted call returns, so a signal must not stay behind because
    // another thread holds the mapping lock. Let other threads run and try again.
    // The thread holds nothing of the kernel here, so it may also end in between.
    // A wait for the lock would be no better, as a pending signal breaks every wait.
    while (SignalProcessQueued(thread, context) == OS_EBUSY) {
        ArchThreadYield();
        ThreadExitIfRequested();
    }
    return context;
}
