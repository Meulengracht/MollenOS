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
 * SDHCI engine, register access through the variant hooks. See access.h.
 *
 * Logging: a failed write is logged here, with the device ID and the register
 * offset. Callers propagate the error without logging it again.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "access.h"
#include "controller.h"

uint8_t
SDHCIRead8(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return controller->Variant->Read8(controller, offset);
}

uint16_t
SDHCIRead16(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return controller->Variant->Read16(controller, offset);
}

uint32_t
SDHCIRead32(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset)
{
    return controller->Variant->Read32(controller, offset);
}

oserr_t
SDHCIWrite8(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint8_t            value)
{
    oserr_t status;

    status = controller->Variant->Write8(controller, offset, value);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: 8-bit write of 0x%x to register 0x%02x failed: %u",
            controller->Device->Id, value, offset, status);
    }
    return status;
}

oserr_t
SDHCIWrite16(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint16_t           value)
{
    oserr_t status;

    status = controller->Variant->Write16(controller, offset, value);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: 16-bit write of 0x%x to register 0x%02x failed: %u",
            controller->Device->Id, value, offset, status);
    }
    return status;
}

oserr_t
SDHCIWrite32(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           value)
{
    oserr_t status;

    status = controller->Variant->Write32(controller, offset, value);
    if (status != OS_EOK) {
        ERROR("SDHCI %u: 32-bit write of 0x%x to register 0x%02x failed: %u",
            controller->Device->Id, value, offset, status);
    }
    return status;
}

static oserr_t
__ReadWidth(
    _In_  SDHCIController_t* controller,
    _In_  uint32_t           offset,
    _In_  uint32_t           width,
    _Out_ uint32_t*          valueOut)
{
    switch (width) {
        case sizeof(uint8_t):
            *valueOut = SDHCIRead8(controller, offset);
            return OS_EOK;
        case sizeof(uint16_t):
            *valueOut = SDHCIRead16(controller, offset);
            return OS_EOK;
        case sizeof(uint32_t):
            *valueOut = SDHCIRead32(controller, offset);
            return OS_EOK;
        default:
            return OS_EINVALPARAMS;
    }
}

oserr_t
SDHCIWaitRegister(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           width,
    _In_ uint32_t           mask,
    _In_ uint32_t           expected,
    _In_ uint32_t           timeoutUs)
{
    uint64_t deadline;
    uint32_t value;
    bool     expired;
    oserr_t  status;

    deadline = DDKGetTimeUs(OSTimeSource_MONOTONIC) + timeoutUs;
    for (;;) {
        // Take the time before the read. When the deadline has passed, this
        // read is still the last chance to see the bits, so a wait that was
        // descheduled past its deadline does not time out without looking.
        expired = DDKGetTimeUs(OSTimeSource_MONOTONIC) >= deadline;
        status = __ReadWidth(controller, offset, width, &value);
        if (status != OS_EOK) {
            return status;
        }
        if ((value & mask) == expected) {
            return OS_EOK;
        }
        if (expired) {
            return OS_ETIMEOUT;
        }

        status = DDKStallUs(SDHCI_REGISTER_POLL_US);
        if (status != OS_EOK) {
            return status;
        }
    }
}
