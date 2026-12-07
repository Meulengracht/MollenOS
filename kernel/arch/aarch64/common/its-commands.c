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
 * GICv3 ITS command queue and commands (see its-unit.h)
 *
 * The queue is used one group of commands at a time. A sender takes the
 * unit's spinlock, writes its commands, moves GITS_CWRITER and polls
 * GITS_CREADR until the ITS has run them all. So the queue is empty whenever
 * the lock is free, and it can never fill up.
 */

#include <arch/utils.h>
#include <debug.h>
#include <string.h>

#include "private.h"
#include "gic-wait.h"
#include "its-unit.h"
#include "its-registers.h"

_Static_assert(sizeof(struct Arm64ItsCommand) == ITS_COMMAND_SIZE,
    "A command record must have the size of one ITS command");
_Static_assert(ARM64_ITS_COMMAND_GROUP_LIMIT < ARM64_ITS_COMMAND_QUEUE_SIZE / ITS_COMMAND_SIZE,
    "A command group must fit in the queue with one slot to spare");

// Why a group of commands did not complete.
enum __QueueResult {
    QueueCompleted = 0,
    // The ITS stopped at a command it could not run (GITS_CREADR.Stalled).
    QueueStalled,
    // GITS_CREADR did not reach GITS_CWRITER within one second.
    QueueTimedOut,
    // The CPU counter has no frequency, so the time limit cannot be measured.
    QueueNoCounter
};

static const char* const g_queueResultNames[] = {
    [QueueCompleted] = "completed",
    [QueueStalled]   = "stalled at a command",
    [QueueTimedOut]  = "did not run the commands within one second",
    [QueueNoCounter] = "cannot be waited for, the CPU counter has no frequency"
};

// Start a command: every word zero except the command number.
static void
__StartCommand(
    _Out_ struct Arm64ItsCommand* command,
    _In_  unsigned int            number)
{
    memset(command, 0, sizeof(*command));
    command->Words[0] = number & ITS_COMMAND_NUMBER_MASK;
}

// Fill in the DeviceID (word 0) and EventID (word 1) that most commands use.
static void
__SetDeviceEvent(
    _InOut_ struct Arm64ItsCommand* command,
    _In_    uint32_t                deviceId,
    _In_    uint32_t                eventId)
{
    command->Words[0] |= (uint64_t)deviceId << ITS_COMMAND_DEVICE_ID_SHIFT;
    command->Words[1] |= eventId & ITS_COMMAND_EVENT_ID_MASK;
}

void
Arm64ItsCommandMapc(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint16_t                collection,
    _In_  uint64_t                target)
{
    __StartCommand(command, ITS_COMMAND_MAPC);
    command->Words[2] = ITS_COMMAND_VALID |
        ((target << ITS_COMMAND_TARGET_SHIFT) & ITS_COMMAND_TARGET_MASK) |
        (collection & ITS_COMMAND_COLLECTION_MASK);
}

void
Arm64ItsCommandMapd(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  unsigned int            eventIdBits,
    _In_  uint64_t                ittPhysical)
{
    __StartCommand(command, ITS_COMMAND_MAPD);
    command->Words[0] |= (uint64_t)deviceId << ITS_COMMAND_DEVICE_ID_SHIFT;
    command->Words[1] = (eventIdBits - 1) & ITS_COMMAND_ITT_SIZE_MASK;
    command->Words[2] = ITS_COMMAND_VALID | (ittPhysical & ITS_COMMAND_ITT_ADDRESS_MASK);
}

void
Arm64ItsCommandMapti(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId,
    _In_  uint32_t                lpi,
    _In_  uint16_t                collection)
{
    __StartCommand(command, ITS_COMMAND_MAPTI);
    __SetDeviceEvent(command, deviceId, eventId);
    command->Words[1] |= (uint64_t)lpi << ITS_COMMAND_LPI_SHIFT;
    command->Words[2] = collection & ITS_COMMAND_COLLECTION_MASK;
}

void
Arm64ItsCommandInv(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId)
{
    __StartCommand(command, ITS_COMMAND_INV);
    __SetDeviceEvent(command, deviceId, eventId);
}

void
Arm64ItsCommandDiscard(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId)
{
    __StartCommand(command, ITS_COMMAND_DISCARD);
    __SetDeviceEvent(command, deviceId, eventId);
}

void
Arm64ItsCommandSync(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint64_t                target)
{
    __StartCommand(command, ITS_COMMAND_SYNC);
    command->Words[2] = (target << ITS_COMMAND_TARGET_SHIFT) & ITS_COMMAND_TARGET_MASK;
}

void
Arm64ItsCommandInt(
    _Out_ struct Arm64ItsCommand* command,
    _In_  uint32_t                deviceId,
    _In_  uint32_t                eventId)
{
    __StartCommand(command, ITS_COMMAND_INT);
    __SetDeviceEvent(command, deviceId, eventId);
}

// Copy the commands into the queue from unit->CommandOffset on, and return
// the offset after the last one. The queue wraps from its end to its start.
// AArch64 runs little-endian, so the words are stored in the byte order the
// ITS reads. When the CPU caches the pool, each command is written back to
// RAM. Requires unit->Lock.
static unsigned int
__WriteCommands(
    _In_ Arm64ItsUnit_t*               unit,
    _In_ const struct Arm64ItsCommand* commands,
    _In_ unsigned int                  count)
{
    const struct SystemMemoryAllocation* queue = &unit->CommandQueue;
    uint8_t*                             slots = (uint8_t*)Arm64RamKernelAddress(queue->PhysicalBase);
    unsigned int                         offset = unit->CommandOffset;
    unsigned int                         i;

    for (i = 0; i < count; i++) {
        memcpy(slots + offset, &commands[i], ITS_COMMAND_SIZE);
        if (queue->Cached) {
            CpuDataCacheClean(queue->PhysicalBase + offset, ITS_COMMAND_SIZE);
        }
        offset = (offset + ITS_COMMAND_SIZE) % ARM64_ITS_COMMAND_QUEUE_SIZE;
    }
    return offset;
}

// Hand the written commands to the ITS by moving GITS_CWRITER to
// writeOffset, then poll GITS_CREADR until it equals writeOffset, for at most
// one second. readOut receives the last GITS_CREADR value. Requires
// unit->Lock, so interrupts are disabled while this polls.
static enum __QueueResult
__RunCommands(
    _In_  Arm64ItsUnit_t* unit,
    _In_  unsigned int    writeOffset,
    _Out_ uint64_t*       readOut)
{
    struct Arm64GicWait wait;
    oserr_t             status;

    // The commands must be in RAM before the ITS learns about them.
    ITS_BARRIER();
    __ItsWrite64(unit->Registers, GITS_CWRITER, writeOffset);

    *readOut = 0;
    status = Arm64GicWaitStart(&wait);
    if (status != OS_EOK) {
        return QueueNoCounter;
    }

    for (;;) {
        *readOut = __ItsRead64(unit->Registers, GITS_CREADR);
        if (*readOut & GITS_CREADR_STALLED) {
            return QueueStalled;
        }
        if ((*readOut & GITS_OFFSET_MASK) == writeOffset) {
            return QueueCompleted;
        }
        if (Arm64GicWaitExpired(&wait)) {
            return QueueTimedOut;
        }
    }
}

oserr_t
Arm64ItsSendCommands(
    _In_ Arm64ItsUnit_t*               unit,
    _In_ const struct Arm64ItsCommand* commands,
    _In_ unsigned int                  count)
{
    enum Arm64ItsUnitState state;
    enum __QueueResult     result;
    unsigned int           writeOffset;
    uint64_t               readOffset;
    uint32_t               control;

    if (count == 0 || count > ARM64_ITS_COMMAND_GROUP_LIMIT) {
        ERROR("Arm64ItsSendCommands: GICv3 ITS %u: %u commands, a group holds 1 to %u",
            unit->Description->Identifier, count, ARM64_ITS_COMMAND_GROUP_LIMIT);
        return OS_EINVALPARAMS;
    }

    SpinlockAcquireIrq(&unit->Lock);
    state = unit->State;
    if (state != Arm64ItsUnitStarting && state != Arm64ItsUnitReady) {
        SpinlockReleaseIrq(&unit->Lock);
        ERROR("Arm64ItsSendCommands: GICv3 ITS %u cannot run commands (state %u)",
            unit->Description->Identifier, state);
        return state == Arm64ItsUnitFailed ? OS_EDEVFAULT : OS_ENOTSUPPORTED;
    }

    writeOffset = __WriteCommands(unit, commands, count);
    result = __RunCommands(unit, writeOffset, &readOffset);
    if (result == QueueCompleted) {
        unit->CommandOffset = writeOffset;
        SpinlockReleaseIrq(&unit->Lock);
        return OS_EOK;
    }

    // The queue is in an unknown state now, so the unit is not used again.
    // The registers are read under the lock and logged after it is given
    // back.
    control = __ItsRead32(unit->Registers, GITS_CTLR);
    unit->State = Arm64ItsUnitFailed;
    SpinlockReleaseIrq(&unit->Lock);

    ERROR("Arm64ItsSendCommands: GICv3 ITS %u %s: GITS_CREADR %llx GITS_CWRITER %x GITS_CTLR %x, "
          "first command %llx, the unit is not used",
        unit->Description->Identifier, g_queueResultNames[result], readOffset, writeOffset,
        control, commands[0].Words[0]);
    return OS_EDEVFAULT;
}
