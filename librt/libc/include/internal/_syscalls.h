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
 */

#ifndef __INTERNAL_CRT_SYSCALLS__
#define __INTERNAL_CRT_SYSCALLS__

#include <os/osdefs.h>

#if defined(i386) || defined(__i386__)
#define SCTYPE int
#elif defined(amd64) || defined(__amd64__) || defined(__aarch64__)
#define SCTYPE long long
#endif
#define SCPARAM(Arg) ((SCTYPE)(Arg))

_CODE_BEGIN
CRTDECL(SCTYPE, syscall0(SCTYPE Function));
CRTDECL(SCTYPE, syscall1(SCTYPE Function, SCTYPE Arg0));
CRTDECL(SCTYPE, syscall2(SCTYPE Function, SCTYPE Arg0, SCTYPE Arg1));
CRTDECL(SCTYPE, syscall3(SCTYPE Function, SCTYPE Arg0, SCTYPE Arg1, SCTYPE Arg2));
CRTDECL(SCTYPE, syscall4(SCTYPE Function, SCTYPE Arg0, SCTYPE Arg1, SCTYPE Arg2, SCTYPE Arg3));
CRTDECL(SCTYPE, syscall5(SCTYPE Function, SCTYPE Arg0, SCTYPE Arg1, SCTYPE Arg2, SCTYPE Arg3, SCTYPE Arg4));
_CODE_END

// BEGIN GENERATED SYSCALL WRAPPERS - tools/generate_syscalls.py
#define Syscall_Debug(_level, _msg, _length) (oserr_t)syscall3(0, SCPARAM(_level), SCPARAM(_msg), SCPARAM(_length))
#define Syscall_LogRead(_sequence, _buffer, _size, _result) (oserr_t)syscall4(1, SCPARAM(_sequence), SCPARAM(_buffer), SCPARAM(_size), SCPARAM(_result))
#define Syscall_MapBootFramebuffer(BufferOut) (oserr_t)syscall1(2, SCPARAM(BufferOut))
#define Syscall_MapRamdisk(BufferOut, LengthOut) (oserr_t)syscall2(3, SCPARAM(BufferOut), SCPARAM(LengthOut))
#define Syscall_CapabilityGrant(_capability, _handle) (oserr_t)syscall2(4, SCPARAM(_capability), SCPARAM(_handle))
#define Syscall_CreateMemorySpace(Flags, ResultOut) (oserr_t)syscall2(5, SCPARAM(Flags), SCPARAM(ResultOut))
#define Syscall_GetMemorySpaceForThread(ThreadHandle, HandleOut) (oserr_t)syscall2(6, SCPARAM(ThreadHandle), SCPARAM(HandleOut))
#define Syscall_CreateMemorySpaceMapping(Handle, Parameters, AddressOut) (oserr_t)syscall3(7, SCPARAM(Handle), SCPARAM(Parameters), SCPARAM(AddressOut))
#define Syscall_FirmwareQuery(InfoOut) (oserr_t)syscall1(8, SCPARAM(InfoOut))
#define Syscall_FirmwareTableLocate(Key, TableOut) (oserr_t)syscall2(9, SCPARAM(Key), SCPARAM(TableOut))
#define Syscall_FirmwareTableRead(Key, Buffer, Size, LengthOut) (oserr_t)syscall4(10, SCPARAM(Key), SCPARAM(Buffer), SCPARAM(Size), SCPARAM(LengthOut))
#define Syscall_FirmwareTableMap(Key, MappingOut, LengthOut) (oserr_t)syscall3(11, SCPARAM(Key), SCPARAM(MappingOut), SCPARAM(LengthOut))
#define Syscall_IoSpaceRegister(IoSpace) (oserr_t)syscall1(12, SCPARAM(IoSpace))
#define Syscall_IoSpaceAcquire(IoSpace) (oserr_t)syscall1(13, SCPARAM(IoSpace))
#define Syscall_IoSpaceMap(Id, Offset, Length, Mapping) (oserr_t)syscall4(14, SCPARAM(Id), SCPARAM(Offset), SCPARAM(Length), SCPARAM(Mapping))
#define Syscall_IoSpaceRelease(IoSpace) (oserr_t)syscall1(15, SCPARAM(IoSpace))
#define Syscall_IoSpaceDestroy(IoSpaceId) (oserr_t)syscall1(16, SCPARAM(IoSpaceId))
#define Syscall_InterruptAllocate(Request, Result) (oserr_t)syscall2(17, SCPARAM(Request), SCPARAM(Result))
#define Syscall_InterruptBind(Handle, Request) (oserr_t)syscall2(18, SCPARAM(Handle), SCPARAM(Request))
#define Syscall_InterruptEnable(Handle) (oserr_t)syscall1(19, SCPARAM(Handle))
#define Syscall_InterruptDisable(Handle) (oserr_t)syscall1(20, SCPARAM(Handle))
#define Syscall_InterruptLineSourceResolve(Query, Controller, AcpiConform) (oserr_t)syscall3(21, SCPARAM(Query), SCPARAM(Controller), SCPARAM(AcpiConform))
#define Syscall_InterruptRelease(Handle) (oserr_t)syscall1(22, SCPARAM(Handle))
#define Syscall_InterruptGetMessage(Handle, Index, Message) (oserr_t)syscall3(23, SCPARAM(Handle), SCPARAM(Index), SCPARAM(Message))
#define Syscall_InterruptBusHandlerCreate(HandleOut) (oserr_t)syscall1(24, SCPARAM(HandleOut))
#define Syscall_InterruptBusHandlerBind(Handle, Resources) (oserr_t)syscall2(25, SCPARAM(Handle), SCPARAM(Resources))
#define Syscall_InterruptBusHandlerRelease(Handle) (oserr_t)syscall1(26, SCPARAM(Handle))
#define Syscall_InterruptBusAttach(Request) (oserr_t)syscall1(27, SCPARAM(Request))
#define Syscall_InterruptBusStatus(Handle, Principal, Device) (oserr_t)syscall3(28, SCPARAM(Handle), SCPARAM(Principal), SCPARAM(Device))
#define Syscall_InterruptBusClose(Handle, Principal, Device) (oserr_t)syscall3(29, SCPARAM(Handle), SCPARAM(Principal), SCPARAM(Device))
#define Syscall_InterruptMessageControllerResolve(Query, Controller) (oserr_t)syscall2(30, SCPARAM(Query), SCPARAM(Controller))
#define Syscall_GetProcessBaseAddress(BaseAddressOut) (oserr_t)syscall1(31, SCPARAM(BaseAddressOut))
#define Syscall_MapThreadMemoryRegion(ThreadHandle, Address, TopOfStack, PointerOut) (oserr_t)syscall4(32, SCPARAM(ThreadHandle), SCPARAM(Address), SCPARAM(TopOfStack), SCPARAM(PointerOut))
#define Syscall_ThreadCreate(Entry, Argument, Parameters, HandleOut) (oserr_t)syscall4(33, SCPARAM(Entry), SCPARAM(Argument), SCPARAM(Parameters), SCPARAM(HandleOut))
#define Syscall_ThreadExit(ExitCode) (oserr_t)syscall1(34, SCPARAM(ExitCode))
#define Syscall_ThreadSignal(ThreadId, Signal) (oserr_t)syscall2(35, SCPARAM(ThreadId), SCPARAM(Signal))
#define Syscall_ThreadJoin(ThreadId, ExitCode) (oserr_t)syscall2(36, SCPARAM(ThreadId), SCPARAM(ExitCode))
#define Syscall_ThreadDetach(ThreadId) (oserr_t)syscall1(37, SCPARAM(ThreadId))
#define Syscall_ThreadYield() (oserr_t)syscall0(38)
#define Syscall_ThreadId() (uuid_t)syscall0(39)
#define Syscall_ThreadCookie() (UUId_t)syscall0(40)
#define Syscall_ThreadSetCurrentName(Name) (uuid_t)syscall1(41, SCPARAM(Name))
#define Syscall_ThreadGetCurrentName(NameBuffer, MaxLength) (uuid_t)syscall2(42, SCPARAM(NameBuffer), SCPARAM(MaxLength))
#define Syscall_FutexWait(context, params) (oserr_t)syscall2(43, SCPARAM(context), SCPARAM(params))
#define Syscall_FutexWake(Parameters) (oserr_t)syscall1(44, SCPARAM(Parameters))
#define Syscall_EventCreate(InitialValue, Flags, HandleOut, SyncAddress) (oserr_t)syscall4(45, SCPARAM(InitialValue), SCPARAM(Flags), SCPARAM(HandleOut), SCPARAM(SyncAddress))
#define Syscall_IPCSend(Messages, MessageCount, Deadline, Context) (oserr_t)syscall4(46, SCPARAM(Messages), SCPARAM(MessageCount), SCPARAM(Deadline), SCPARAM(Context))
#define Syscall_MemoryAllocate(Hint, Size, Flags, MemoryOut) (oserr_t)syscall4(47, SCPARAM(Hint), SCPARAM(Size), SCPARAM(Flags), SCPARAM(MemoryOut))
#define Syscall_MemoryFree(Pointer, Size) (oserr_t)syscall2(48, SCPARAM(Pointer), SCPARAM(Size))
#define Syscall_MemoryProtect(MemoryPointer, Length, Flags, PreviousFlags) (oserr_t)syscall4(49, SCPARAM(MemoryPointer), SCPARAM(Length), SCPARAM(Flags), SCPARAM(PreviousFlags))
#define Syscall_MemoryQueryAllocation(MemoryPointer, Descriptor) (oserr_t)syscall2(50, SCPARAM(MemoryPointer), SCPARAM(Descriptor))
#define Syscall_MemoryQueryAttributes(MemoryPointer, Length, Attributes) (oserr_t)syscall3(51, SCPARAM(MemoryPointer), SCPARAM(Length), SCPARAM(Attributes))
#define Syscall_SHMCreate(_shm, _handle) (oserr_t)syscall2(52, SCPARAM(_shm), SCPARAM(_handle))
#define Syscall_SHMAttachToken(_token, _handleOut) (oserr_t)syscall2(53, SCPARAM(_token), SCPARAM(_handleOut))
#define Syscall_SHMAttach(_key, _handle) (oserr_t)syscall2(54, SCPARAM(_key), SCPARAM(_handle))
#define Syscall_SHMMap(_handle, _offset, _length, _flags) (oserr_t)syscall4(55, SCPARAM(_handle), SCPARAM(_offset), SCPARAM(_length), SCPARAM(_flags))
#define Syscall_SHMCommit(_handle, _address, _length) (oserr_t)syscall3(56, SCPARAM(_handle), SCPARAM(_address), SCPARAM(_length))
#define Syscall_SHMUnmap(_handle, _address, _length) (oserr_t)syscall3(57, SCPARAM(_handle), SCPARAM(_address), SCPARAM(_length))
#define Syscall_SHMDetach(_handle) (oserr_t)syscall1(58, SCPARAM(_handle))
#define Syscall_SHMMetrics(_handle, _sizeOut, _vectorsOut) (oserr_t)syscall3(59, SCPARAM(_handle), SCPARAM(_sizeOut), SCPARAM(_vectorsOut))
#define Syscall_HandleCreate(Registration, Access, HandleOut) (oserr_t)syscall3(60, SCPARAM(Registration), SCPARAM(Access), SCPARAM(HandleOut))
#define Syscall_HandleImport(_token, _memorySpace, _out) (oserr_t)syscall3(61, SCPARAM(_token), SCPARAM(_memorySpace), SCPARAM(_out))
#define Syscall_HandleDestroy(_handle) (oserr_t)syscall1(62, SCPARAM(_handle))
#define Syscall_HandleLookup(_path, _handleOut) (oserr_t)syscall2(63, SCPARAM(_path), SCPARAM(_handleOut))
#define Syscall_HandleSetActivity(_handle, _flags) (oserr_t)syscall2(64, SCPARAM(_handle), SCPARAM(_flags))
#define Syscall_HandleProviderRegister(_queue, _out) (oserr_t)syscall2(65, SCPARAM(_queue), SCPARAM(_out))
#define Syscall_HandleValidate(_registration, _group, _reference, _access, _out) (oserr_t)syscall5(66, SCPARAM(_registration), SCPARAM(_group), SCPARAM(_reference), SCPARAM(_access), SCPARAM(_out))
#define Syscall_HandleProviderGetEvents(_registration, _ids, _capacity, _count) (oserr_t)syscall4(67, SCPARAM(_registration), SCPARAM(_ids), SCPARAM(_capacity), SCPARAM(_count))
#define Syscall_GrantTokenCreate(Handle, Options, TokenOut) (oserr_t)syscall3(68, SCPARAM(Handle), SCPARAM(Options), SCPARAM(TokenOut))
#define Syscall_GrantTokenRevoke(ControlHandle) (oserr_t)syscall1(69, SCPARAM(ControlHandle))
#define Syscall_CreateHandleSet(Flags, HandleOut) (oserr_t)syscall2(70, SCPARAM(Flags), SCPARAM(HandleOut))
#define Syscall_ControlHandleSet(SetHandle, Operation, Handle, Event) (oserr_t)syscall4(71, SCPARAM(SetHandle), SCPARAM(Operation), SCPARAM(Handle), SCPARAM(Event))
#define Syscall_ListenHandleSet(handle, context, params, eventsOut) (oserr_t)syscall4(72, SCPARAM(handle), SCPARAM(context), SCPARAM(params), SCPARAM(eventsOut))
#define Syscall_InstallSignalHandler(HandlerAddress) (oserr_t)syscall1(73, SCPARAM(HandlerAddress))
#define Syscall_FlushHardwareCache(CacheType, AddressStart, Length) (oserr_t)syscall3(74, SCPARAM(CacheType), SCPARAM(AddressStart), SCPARAM(Length))
#define Syscall_SystemQuery(_req, _buffer, _size, _sizeOut) (oserr_t)syscall4(75, SCPARAM(_req), SCPARAM(_buffer), SCPARAM(_size), SCPARAM(_sizeOut))
#define Syscall_ClockTick(Source, TickOut) (oserr_t)syscall2(76, SCPARAM(Source), SCPARAM(TickOut))
#define Syscall_ClockFrequency(Source, FrequencyOut) (oserr_t)syscall2(77, SCPARAM(Source), SCPARAM(FrequencyOut))
#define Syscall_Time(source, timeOut) (oserr_t)syscall2(78, SCPARAM(source), SCPARAM(timeOut))
#define Syscall_Sleep(Deadline, RemainingOut) (oserr_t)syscall2(79, SCPARAM(Deadline), SCPARAM(RemainingOut))
#define Syscall_Stall(DurationNs) (oserr_t)syscall1(80, SCPARAM(DurationNs))
#define Syscall_DmaAllocate(Context, Requirements, ResultOut) (oserr_t)syscall3(81, SCPARAM(Context), SCPARAM(Requirements), SCPARAM(ResultOut))
#define Syscall_DmaMapShm(Context, Shm, Parameters, ResultOut) (oserr_t)syscall4(82, SCPARAM(Context), SCPARAM(Shm), SCPARAM(Parameters), SCPARAM(ResultOut))
#define Syscall_DmaGetSegments(Mapping, Entries, Capacity, CountOut) (oserr_t)syscall4(83, SCPARAM(Mapping), SCPARAM(Entries), SCPARAM(Capacity), SCPARAM(CountOut))
#define Syscall_ShmAccessCreate(Shm, Offset, Length, Handle) (oserr_t)syscall4(84, SCPARAM(Shm), SCPARAM(Offset), SCPARAM(Length), SCPARAM(Handle))
#define Syscall_ShmAccessBegin(Async, Handle, Parameters) (oserr_t)syscall3(85, SCPARAM(Async), SCPARAM(Handle), SCPARAM(Parameters))
#define Syscall_ShmAccessEnd(Handle, Kind, CompletedLength) (oserr_t)syscall3(86, SCPARAM(Handle), SCPARAM(Kind), SCPARAM(CompletedLength))
#define Syscall_ResourceRelease(Handle) (oserr_t)syscall1(87, SCPARAM(Handle))
#define Syscall_ShmRegionsRegister(Shm, Ranges, Count) (oserr_t)syscall3(88, SCPARAM(Shm), SCPARAM(Ranges), SCPARAM(Count))
#define Syscall_ShmRegionSessionOpen(Shm, Region, Capacity, Result) (oserr_t)syscall4(89, SCPARAM(Shm), SCPARAM(Region), SCPARAM(Capacity), SCPARAM(Result))
#define Syscall_ShmRegionBeginCpu(Handle, Slot, Generation, Access) (oserr_t)syscall4(90, SCPARAM(Handle), SCPARAM(Slot), SCPARAM(Generation), SCPARAM(Access))
#define Syscall_ShmRegionEndCpu(Handle, Slot, Generation) (oserr_t)syscall3(91, SCPARAM(Handle), SCPARAM(Slot), SCPARAM(Generation))
#define Syscall_DmaManagerCreate(managerOut) (oserr_t)syscall1(92, SCPARAM(managerOut))
#define Syscall_DmaAttachmentRegister(manager, parameters, attachmentOut) (oserr_t)syscall3(93, SCPARAM(manager), SCPARAM(parameters), SCPARAM(attachmentOut))
#define Syscall_DmaManagerReadEvents(manager, entries, capacity, countOut) (oserr_t)syscall4(94, SCPARAM(manager), SCPARAM(entries), SCPARAM(capacity), SCPARAM(countOut))
#define Syscall_DmaAttachmentRemove(manager, attachment) (oserr_t)syscall2(95, SCPARAM(manager), SCPARAM(attachment))
#define Syscall_DmaAttachmentBind(manager, parameters, bindingOut) (oserr_t)syscall3(96, SCPARAM(manager), SCPARAM(parameters), SCPARAM(bindingOut))
#define Syscall_DmaOpenBound(binding, parameters, contextOut) (oserr_t)syscall3(97, SCPARAM(binding), SCPARAM(parameters), SCPARAM(contextOut))
#define Syscall_DmaAttachmentPrepareStop(manager, attachment, ticketOut) (oserr_t)syscall3(98, SCPARAM(manager), SCPARAM(attachment), SCPARAM(ticketOut))
#define Syscall_DmaAttachmentCompleteStop(manager, ticket) (oserr_t)syscall2(99, SCPARAM(manager), SCPARAM(ticket))
#define Syscall_DmaRegionSessionOpen(mapping, identity, capacity, result) (oserr_t)syscall4(100, SCPARAM(mapping), SCPARAM(identity), SCPARAM(capacity), SCPARAM(result))
#define Syscall_DmaRegionBeginUse(session, slot, generation, direction) (oserr_t)syscall4(101, SCPARAM(session), SCPARAM(slot), SCPARAM(generation), SCPARAM(direction))
#define Syscall_DmaRegionEndUse(session, slot, generation) (oserr_t)syscall3(102, SCPARAM(session), SCPARAM(slot), SCPARAM(generation))
#define Syscall_AsyncQueueCreate(buffer, handleOut) (oserr_t)syscall2(103, SCPARAM(buffer), SCPARAM(handleOut))
#define Syscall_AsyncQueueWait(handle, sequence, deadline) (oserr_t)syscall3(104, SCPARAM(handle), SCPARAM(sequence), SCPARAM(deadline))
#define Syscall_AsyncQueueCancel(handle, context) (oserr_t)syscall2(105, SCPARAM(handle), SCPARAM(context))
#define Syscall_SystemPower(kind) (oserr_t)syscall1(106, SCPARAM(kind))
#define Syscall_DmaDomainCreate(manager, parameters, domainOut) (oserr_t)syscall3(107, SCPARAM(manager), SCPARAM(parameters), SCPARAM(domainOut))
#define Syscall_DmaDomainDestroy(manager, domain) (oserr_t)syscall2(108, SCPARAM(manager), SCPARAM(domain))
#define Syscall_DmaAttachmentRegisterTranslated(manager, parameters, attachmentOut) (oserr_t)syscall3(109, SCPARAM(manager), SCPARAM(parameters), SCPARAM(attachmentOut))
#define Syscall_FirmwareMemoryMap(Request, MappingOut) (oserr_t)syscall2(110, SCPARAM(Request), SCPARAM(MappingOut))
#define Syscall_FirmwareMemoryUnmap(Address, Length) (oserr_t)syscall2(111, SCPARAM(Address), SCPARAM(Length))
#define Syscall_FirmwareDmaQuery(Query, RouteOut) (oserr_t)syscall2(112, SCPARAM(Query), SCPARAM(RouteOut))
#define Syscall_FirmwareSleepValuesSet(SleepState, SleepTypeA, SleepTypeB) (oserr_t)syscall3(113, SCPARAM(SleepState), SCPARAM(SleepTypeA), SCPARAM(SleepTypeB))
#define Syscall_DmaCreateStorage(Context, Length, HandleOut) (oserr_t)syscall3(114, SCPARAM(Context), SCPARAM(Length), SCPARAM(HandleOut))
#define Syscall_FirmwareMemoryQuery(Range, EntryOut) (oserr_t)syscall2(115, SCPARAM(Range), SCPARAM(EntryOut))
// END GENERATED SYSCALL WRAPPERS

#endif //!__INTERNAL_CRT_SYSCALLS__
