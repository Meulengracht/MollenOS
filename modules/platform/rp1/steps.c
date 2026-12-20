/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Register steps, see steps.h. Carried over from deviced's
 * services/deviced/bus/rp1/steps.c, without the mapping helpers: deviced maps
 * the register ranges for a driver.
 *
 * Nothing here calls deviced. DeviceIoRead and DeviceIoWrite are plain loads
 * and stores on an acquired range, so these functions are safe in a contract
 * request handler.
 */

#include <ddk/utils.h>

#include "registers.h"
#include "steps.h"

// Writes one register and reads it back through the same range. OS_EOK from
// DeviceIoWrite only confirms the write itself. Only the bits the step owns
// (Clear and Set) must read back as written. The others can be read-only
// status bits that follow the write, such as ENABLED in a clock CTRL
// register.
static oserr_t
__StepWrite(
    _In_ const Rp1RegisterStep_t* step,
    _In_ uint32_t                 value)
{
    uint32_t owned = step->Clear | step->Set;
    uint32_t readback;
    oserr_t  oserr;

    oserr = DeviceIoWrite(step->Io, step->Offset, value, RP1_REGISTER_WIDTH);
    if (oserr != OS_EOK) {
        ERROR("RP1: writing 0x%x to register 0x%x failed: %u", value, step->Offset, oserr);
        return oserr;
    }

    readback = (uint32_t)DeviceIoRead(step->Io, step->Offset, RP1_REGISTER_WIDTH);
    if ((readback & owned) != (value & owned)) {
        ERROR("RP1: register 0x%x reads back 0x%x after writing 0x%x (bits 0x%x checked)",
              step->Offset, readback, value, owned);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
Rp1StepsApply(
    _InOut_ Rp1RegisterStep_t* steps,
    _In_    uint32_t           count,
    _InOut_ uint32_t*          changed)
{
    Rp1RegisterStep_t* step;
    uint32_t           value;
    oserr_t            oserr;

    for (uint32_t i = 0; i < count; i++) {
        step = &steps[i];
        step->Original = (uint32_t)DeviceIoRead(step->Io, step->Offset, RP1_REGISTER_WIDTH);
        value = (step->Original & ~step->Clear) | step->Set;

        // Counted before the write, since a write that fails its readback
        // may still have changed the register.
        *changed = i + 1;
        oserr = __StepWrite(step, value);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

oserr_t
Rp1StepsRestore(
    _InOut_ Rp1RegisterStep_t* steps,
    _InOut_ uint32_t*          changed)
{
    uint32_t index;
    oserr_t  oserr;

    // Reverse order. On failure the count stays at the step that failed, so
    // the next call continues there.
    while (*changed != 0) {
        index = *changed - 1;
        oserr = __StepWrite(&steps[index], steps[index].Original);
        if (oserr != OS_EOK) {
            ERROR("RP1: register step %u could not be restored: %u", index, oserr);
            return oserr;
        }
        (*changed)--;
    }
    return OS_EOK;
}
