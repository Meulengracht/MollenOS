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
 * Register steps of the RP1 clock and pin setup, see steps.h.
 */

#include <bus/rp1/steps.h>
#include <core/io.h>
#include <ddk/utils.h>

oserr_t
Rp1BlockMap(
    _InOut_ DeviceIo_t*                io,
    _InOut_ int*                       mapped,
    _In_    const struct FdtRp1Device* block,
    _In_    unsigned int               range,
    _In_    uint64_t                   minimum)
{
    const struct FdtRp1Range* registers;
    oserr_t                   status;

    // Register offsets used by the callers are fixed for each block. Reject a
    // missing or short firmware range before mapping it.
    if (block == NULL) {
        ERROR("Rp1BlockMap: the RP1 block is not in the firmware description");
        return OS_ENOENT;
    }

    if (range >= block->RegisterCount) {
        ERROR("Rp1BlockMap: node %u has %u register ranges, range %u is needed",
            block->NodeOffset, block->RegisterCount, range);
        return OS_ENOENT;
    }

    registers = &block->Registers[range];
    if (registers->Length < minimum) {
        ERROR("Rp1BlockMap: node %u range %u is 0x%llx bytes, at least 0x%llx are needed",
            block->NodeOffset, range, (unsigned long long)registers->Length,
            (unsigned long long)minimum);
        return OS_EINVALPARAMS;
    }

    if (*mapped) {
        return OS_EOK;
    }

    // A registration that an earlier call could not map is released first,
    // so that it is not overwritten.
    if (io->Id != UUID_INVALID) {
        status = Rp1BlockUnmap(io, mapped);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = DmIoCreateMemory(io, registers->Base, registers->Length);
    if (status != OS_EOK) {
        ERROR("Rp1BlockMap: node %u range %u at 0x%llx could not be registered (%u)",
            block->NodeOffset, range, (unsigned long long)registers->Base, status);
        return status;
    }

    // Keep the registration if mapping fails. Rp1BlockUnmap uses the handle
    // and the mapped flag to find what needs cleanup.
    status = DeviceIoAcquire(io);
    if (status != OS_EOK) {
        ERROR("Rp1BlockMap: node %u range %u at 0x%llx could not be mapped (%u)",
            block->NodeOffset, range, (unsigned long long)registers->Base, status);
        return status;
    }
    *mapped = 1;
    return OS_EOK;
}

oserr_t
Rp1BlockUnmap(
    _InOut_ DeviceIo_t* io,
    _InOut_ int*        mapped)
{
    oserr_t status;

    status = DmIoRelease(io, mapped);
    if (status != OS_EOK) {
        ERROR("Rp1BlockUnmap: mapping could not be released (%u)", status);
        return status;
    }
    return OS_EOK;
}

// Writes one register and reads it back through the same mapping.
// DeviceIoWrite returning OS_EOK only confirms the I/O write. Only the bits
// the step owns (Clear and Set) must read back as written. The others can be
// read-only status bits that follow the write, such as ENABLED in a clock
// CTRL register.
static oserr_t
__StepWrite(
    _In_ const struct Rp1RegisterStep* step,
    _In_ uint32_t                      value)
{
    uint32_t owned = step->Clear | step->Set;
    uint32_t readback;
    oserr_t  status;

    status = DeviceIoWrite(step->Io, step->Offset, value, 4);
    if (status != OS_EOK) {
        ERROR("__StepWrite: offset 0x%x write of 0x%x failed (%u)", step->Offset, value, status);
        return status;
    }

    readback = (uint32_t)DeviceIoRead(step->Io, step->Offset, 4);
    if ((readback & owned) != (value & owned)) {
        ERROR("__StepWrite: offset 0x%x reads back 0x%x after writing 0x%x (bits 0x%x checked)",
            step->Offset, readback, value, owned);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
Rp1StepsApply(
    _InOut_ struct Rp1RegisterStep* steps,
    _In_    uint32_t                count,
    _InOut_ uint32_t*               changed)
{
    struct Rp1RegisterStep* step;
    uint32_t                value;
    oserr_t                 status;

    for (uint32_t i = 0; i < count; i++) {
        step = &steps[i];
        step->Original = (uint32_t)DeviceIoRead(step->Io, step->Offset, 4);
        value = (step->Original & ~step->Clear) | step->Set;

        *changed = i + 1;
        status = __StepWrite(step, value);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
Rp1StepsRestore(
    _InOut_ struct Rp1RegisterStep* steps,
    _InOut_ uint32_t*               changed)
{
    oserr_t  status;
    uint32_t i;

    // Restore in reverse order. On failure, keep the count so the next call
    // continues from this step.
    while (*changed != 0) {
        i = *changed - 1;
        status = __StepWrite(&steps[i], steps[i].Original);
        if (status != OS_EOK) {
            ERROR("Rp1StepsRestore: step %u could not be restored (%u)", i, status);
            return status;
        }
        (*changed)--;
    }
    return OS_EOK;
}
