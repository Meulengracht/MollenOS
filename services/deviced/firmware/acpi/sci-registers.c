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
 * The fast handler of the SCI and deviced's side of the register protocol.
 * The protocol and the shared page are described once, at struct
 * AcpiSciShared in sci.h. The rule numbers below refer to that list.
 *
 * Nothing here calls ACPICA, so testing/acpi/sci_test.py can build this file
 * against a register model. The test defines __SCI_STEP to stop between two
 * steps of the protocol and let a fast handler run there, and
 * __SCI_WAIT_STEP for a writer that waits for a running fast handler. In
 * deviced both are empty.
 */

#include <ddk/interrupts/interrupt.h>
#include <firmware/acpi/sci.h>
#include <os/syslog.h>

#ifndef __SCI_STEP
#define __SCI_STEP()
#endif
#ifndef __SCI_WAIT_STEP
#define __SCI_WAIT_STEP()
#endif

// The registers touched by one write, one bit per register of the shared
// page. A bitmap, as the AML thread's stack is small.
#define __TOUCHED_WORDS ((ACPI_SCI_MAX_REGISTERS + 31) / 32)

/******************************************************************************
 * The fast handler. Runs in the kernel in interrupt context. It may only use
 * its resources and the function table, and must make no other call.
 *****************************************************************************/

DDK_IRQ_HANDLER
irqstatus_t
AcpiSciFastHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    struct AcpiSciShared*     shared = (struct AcpiSciShared*)resources->MemoryResources[0].Address;
    struct AcpiSciRegister*   reg;
    DeviceIo_t*               io;
    uint32_t                  status;
    uint32_t                  enable;
    uint32_t                  pending;
    uint32_t                  value;
    int                       found = 0;

    // Rule 2: a writer waits while Active is not 0.
    atomic_fetch_add(&shared->Active, 1);
    __SCI_STEP();

    for (uint32_t i = 0; i < shared->RegisterCount; i++) {
        reg = &shared->Registers[i];
        io = resources->IoResources[reg->Block];

        // Rule 1: only hardware raises the line, so the hardware enable value
        // decides what is pending.
        status = (uint32_t)table->ReadIoSpace(io, reg->StatusOffset, reg->Width);
        __SCI_STEP();
        enable = (uint32_t)table->ReadIoSpace(io, reg->EnableOffset, reg->Width);
        __SCI_STEP();
        pending = status & enable & reg->Events;
        if (pending == 0) {
            continue;
        }

        // Masked is stored before the write and the signal, so the SCI job
        // that wakes up finds it.
        atomic_fetch_or(&reg->Masked, (uint16_t)pending);
        __SCI_STEP();
        value = enable & ~pending;
        // The handler can't log: a format string would live in deviced's
        // memory, which the kernel does not map for it. The SCI job logs
        // the count.
        if (table->WriteIoSpace(io, reg->EnableOffset, value, reg->Width) != OS_EOK) {
            atomic_fetch_add(&shared->Failures, 1);
        }
        __SCI_STEP();
        found = 1;
    }

    // Rule 2: Generation is raised after the writes, so a writer that read
    // Generation before this handler wrote sees the change. A run that wrote
    // nothing leaves it, so another device that fires often on a shared
    // line can't keep a writer writing again.
    if (found) {
        atomic_fetch_add(&shared->Generation, 1);
        __SCI_STEP();
    }
    atomic_fetch_sub(&shared->Active, 1);
    __SCI_STEP();

    if (!found) {
        atomic_fetch_add(&shared->NotHandled, 1);
        return IRQSTATUS_NOT_HANDLED;
    }

    atomic_fetch_add(&shared->Handled, 1);
    // OS_EINCOMPLETE and OS_EOK both mean the event is signalled.
    status = (uint32_t)table->EventSignal(resources->HandleResource);
    if (status != OS_EOK && status != OS_EINCOMPLETE) {
        atomic_fetch_add(&shared->Failures, 1);
    }
    __SCI_STEP();
    return IRQSTATUS_HANDLED;
}

/******************************************************************************
 * deviced's side. The caller of each write holds the write lock (rule 3).
 *****************************************************************************/

// Waits until no fast handler runs. A fast handler runs on another CPU with
// interrupts off and never blocks, so this wait is short.
static void
__WaitForFastHandlers(
    _In_ struct AcpiSciShared* shared)
{
    while (atomic_load(&shared->Active) != 0) {
        __SCI_WAIT_STEP();
    }
    __SCI_STEP();
}

// The value hardware must hold for one enable register (rule 3).
static uint32_t
__HardwareEnable(
    _In_ struct AcpiSciRegister* reg)
{
    uint32_t value;

    value = (uint32_t)atomic_load(&reg->Shadow);
    __SCI_STEP();
    value &= ~(uint32_t)atomic_load(&reg->Masked);
    __SCI_STEP();
    return value;
}

// Writes the hardware value of every touched register once.
static void
__WriteTouched(
    _In_ struct AcpiSciState* state,
    _In_ const uint32_t*      touched)
{
    struct AcpiSciRegister* reg;
    oserr_t                 status;

    for (uint32_t i = 0; i < state->Shared->RegisterCount; i++) {
        if (!(touched[i / 32] & (1U << (i % 32)))) {
            continue;
        }
        reg = &state->Shared->Registers[i];
        status = DeviceIoWrite(&state->Blocks[reg->Block].Io, reg->EnableOffset, __HardwareEnable(reg),
                               reg->Width);
        if (status != OS_EOK) {
            ERROR("acpi: SCI: writing enable register %u (block %u, offset %u) failed: %u",
                  i, reg->Block, reg->EnableOffset, status);
        }
        __SCI_STEP();
    }
}

// The rest of rule 3, after the first write: once no fast handler runs, a
// changed Generation means a fast handler finished after generation was
// read. It may have masked a bit after the write was computed and written
// before it, so the touched registers are written again, until no fast
// handler finished in between.
static void
__WriteUntilStable(
    _In_ struct AcpiSciState* state,
    _In_ const uint32_t*      touched,
    _In_ uint32_t             generation)
{
    uint32_t current;

    for (;;) {
        __WaitForFastHandlers(state->Shared);
        current = atomic_load(&state->Shared->Generation);
        __SCI_STEP();
        if (current == generation) {
            return;
        }
        generation = current;
        __WriteTouched(state, touched);
    }
}

// Releases the write lock. A failure is logged, as there is nothing else to
// do.
static void
__UnlockWrites(
    _In_ struct AcpiSciState* state)
{
    int status = mtx_unlock(&state->WriteLock);
    if (status != thrd_success) {
        ERROR("acpi: SCI: releasing the write lock failed (%i)", status);
    }
}

// Finds the event block that holds the bytes [address, address + bytes).
// Returns OS_ENOENT when no block holds any of them and OS_EINVALPARAMS when
// a block holds only some of them.
static oserr_t
__FindBlock(
    _In_  struct AcpiSciState* state,
    _In_  uint32_t             address,
    _In_  uint32_t             bytes,
    _Out_ uint32_t*            blockOut)
{
    const struct AcpiSciBlock* block;
    uint32_t                   end;

    for (uint32_t i = 0; i < state->BlockCount; i++) {
        block = &state->Blocks[i];
        end = (uint32_t)block->Base + block->Length;
        if (address >= block->Base && address + bytes <= end) {
            *blockOut = i;
            return OS_EOK;
        }
        if (address < end && block->Base < address + bytes) {
            WARNING("acpi: SCI: ports 0x%x-0x%x only partly lie in the event block at 0x%x-0x%x",
                    address, address + bytes - 1, block->Base, end - 1);
            return OS_EINVALPARAMS;
        }
    }
    return OS_ENOENT;
}

// Calls back for every byte of the access [offset, offset + bytes) of a
// block that is a byte of an enable register. byteIndex is the byte's
// position in the access, registerByte its position in the register.
typedef void (*__EnableByteFn)(
    struct AcpiSciRegister* reg,
    uint32_t                index,
    uint32_t                byteIndex,
    uint32_t                registerByte,
    void*                   context);

static void
__ForEachEnableByte(
    _In_ struct AcpiSciState* state,
    _In_ uint32_t             block,
    _In_ uint32_t             offset,
    _In_ uint32_t             bytes,
    _In_ __EnableByteFn       function,
    _In_ void*                context)
{
    struct AcpiSciRegister* reg;

    for (uint32_t i = 0; i < state->Shared->RegisterCount; i++) {
        reg = &state->Shared->Registers[i];
        if (reg->Block != block) {
            continue;
        }
        for (uint32_t byte = 0; byte < bytes; byte++) {
            if (offset + byte >= reg->EnableOffset && offset + byte < (uint32_t)reg->EnableOffset + reg->Width) {
                function(reg, i, byte, offset + byte - reg->EnableOffset, context);
            }
        }
    }
}

// Rule 5: a read answers Shadow for the bytes of an enable register.
static void
__ReadShadowByte(
    _In_ struct AcpiSciRegister* reg,
    _In_ uint32_t                index,
    _In_ uint32_t                byteIndex,
    _In_ uint32_t                registerByte,
    _In_ void*                   context)
{
    uint32_t* value = context;
    uint32_t  shadow = ((uint32_t)atomic_load(&reg->Shadow) >> (registerByte * 8)) & 0xFF;

    _CRT_UNUSED(index);
    *value = (*value & ~(0xFFU << (byteIndex * 8))) | (shadow << (byteIndex * 8));
}

/**
 * What a write of ACPICA does with the enable bytes it covers: Value is the
 * value ACPICA writes, Touched collects the registers it changed.
 */
struct __WriteContext {
    uint32_t Value;
    uint32_t Touched[__TOUCHED_WORDS];
};

// Rule 3, first part: the byte becomes part of Shadow before hardware is
// written.
static void
__StoreShadowByte(
    _In_ struct AcpiSciRegister* reg,
    _In_ uint32_t                index,
    _In_ uint32_t                byteIndex,
    _In_ uint32_t                registerByte,
    _In_ void*                   context)
{
    struct __WriteContext* write = context;
    uint32_t               byte = (write->Value >> (byteIndex * 8)) & 0xFF;
    uint32_t               shadow;

    shadow = (uint32_t)atomic_load(&reg->Shadow);
    shadow = (shadow & ~(0xFFU << (registerByte * 8))) | (byte << (registerByte * 8));
    atomic_store(&reg->Shadow, (uint16_t)shadow);
    __SCI_STEP();
    write->Touched[index / 32] |= 1U << (index % 32);
}

// Puts the hardware value of the register into the byte of the access.
static void
__ComposeHardwareByte(
    _In_ struct AcpiSciRegister* reg,
    _In_ uint32_t                index,
    _In_ uint32_t                byteIndex,
    _In_ uint32_t                registerByte,
    _In_ void*                   context)
{
    uint32_t* value = context;
    uint32_t  byte = (__HardwareEnable(reg) >> (registerByte * 8)) & 0xFF;

    _CRT_UNUSED(index);
    *value = (*value & ~(0xFFU << (byteIndex * 8))) | (byte << (byteIndex * 8));
}

// Steps of a write of ACPICA that covers enable bytes (rule 3):
// 1. Store the bytes in Shadow.
// 2. Read Generation.
// 3. Write the access, with Shadow & ~Masked in the enable bytes. The other
//    bytes, such as status bits that are cleared by writing 1, are written
//    once, as ACPICA asked.
// 4. If a fast handler finished since step 2, write the touched enable
//    registers again, at their own width, until none did.
static oserr_t
__WriteAccess(
    _In_ struct AcpiSciState* state,
    _In_ uint32_t             blockIndex,
    _In_ uint32_t             offset,
    _In_ uint32_t             bytes,
    _In_ uint32_t             value)
{
    struct AcpiSciBlock*  block = &state->Blocks[blockIndex];
    struct __WriteContext write = { .Value = value };
    uint32_t              generation;
    uint32_t              hardware = value;
    int                   touched = 0;
    oserr_t               status;

    __ForEachEnableByte(state, blockIndex, offset, bytes, __StoreShadowByte, &write);
    for (uint32_t i = 0; i < __TOUCHED_WORDS; i++) {
        touched |= write.Touched[i] != 0;
    }

    if (!touched) {
        status = DeviceIoWrite(&block->Io, offset, value, bytes);
        if (status != OS_EOK) {
            ERROR("acpi: SCI: writing port 0x%x failed: %u", block->Base + offset, status);
        }
        return status;
    }

    generation = atomic_load(&state->Shared->Generation);
    __SCI_STEP();
    __ForEachEnableByte(state, blockIndex, offset, bytes, __ComposeHardwareByte, &hardware);
    status = DeviceIoWrite(&block->Io, offset, hardware, bytes);
    if (status != OS_EOK) {
        ERROR("acpi: SCI: writing port 0x%x failed: %u", block->Base + offset, status);
    }
    __SCI_STEP();
    __WriteUntilStable(state, write.Touched, generation);
    return status;
}

oserr_t
AcpiSciRegistersAccess(
    _In_    struct AcpiSciState* state,
    _In_    uint32_t             address,
    _In_    uint32_t             width,
    _InOut_ uint32_t*            value,
    _In_    int                  write)
{
    uint32_t bytes = width / 8;
    uint32_t blockIndex;
    uint32_t offset;
    oserr_t  status;
    int      lockStatus;

    // Other widths are left to the OS layer, which refuses them with its own
    // log line.
    if (width != 8 && width != 16 && width != 32) {
        return OS_ENOENT;
    }

    status = __FindBlock(state, address, bytes, &blockIndex);
    if (status != OS_EOK) {
        return status;
    }
    offset = address - state->Blocks[blockIndex].Base;

    if (!write) {
        *value = (uint32_t)DeviceIoRead(&state->Blocks[blockIndex].Io, offset, bytes);
        __SCI_STEP();
        __ForEachEnableByte(state, blockIndex, offset, bytes, __ReadShadowByte, value);
        return OS_EOK;
    }

    lockStatus = mtx_lock(&state->WriteLock);
    if (lockStatus != thrd_success) {
        ERROR("acpi: SCI: taking the write lock for port 0x%x failed (%i)", address, lockStatus);
        return OS_EUNKNOWN;
    }
    status = __WriteAccess(state, blockIndex, offset, bytes, *value);
    __UnlockWrites(state);
    return status;
}

void
AcpiSciRegistersGiveBack(
    _In_ struct AcpiSciState* state)
{
    uint32_t touched[__TOUCHED_WORDS] = { 0 };
    uint32_t generation;
    int      lockStatus;

    lockStatus = mtx_lock(&state->WriteLock);
    if (lockStatus != thrd_success) {
        ERROR("acpi: SCI: taking the write lock to give back masked events failed (%i)", lockStatus);
        return;
    }

    // Rule 4: Masked is cleared first, then hardware gets Shadow back with
    // rule 3. A bit that a fast handler masks again after this point stays
    // in Masked, and that handler has signalled.
    for (uint32_t i = 0; i < state->Shared->RegisterCount; i++) {
        if (atomic_exchange(&state->Shared->Registers[i].Masked, 0) != 0) {
            touched[i / 32] |= 1U << (i % 32);
        }
        __SCI_STEP();
    }

    generation = atomic_load(&state->Shared->Generation);
    __SCI_STEP();
    __WriteTouched(state, touched);
    __WriteUntilStable(state, touched, generation);
    __UnlockWrites(state);
}

void
AcpiSciRegistersRunRound(
    _In_ struct AcpiSciState*       state,
    _In_ const struct AcpiSciRound* round)
{
    round->TakeSignal(round->Context);
    __SCI_STEP();
    round->RunHandler(round->Context);
    __SCI_STEP();
    AcpiSciRegistersGiveBack(state);
}
