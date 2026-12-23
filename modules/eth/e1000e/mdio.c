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
 * Clause 22 transactions through the MDIC register. See mdio.h.
 */

#include <ddk/utils.h>

#include "e1000e.h"

// A transaction is 64 bits long, which takes a few tens of microseconds. The
// wait starts with short steps. Each step is twice as long as the one before,
// up to 1 ms, so a PHY that never answers does not cost thousands of register
// reads. The wait gives up after about the time Linux allows (1920 checks,
// 50 us apart).
#define E1000E_MDIO_FIRST_STEP_US   50U
#define E1000E_MDIO_LONGEST_STEP_US 1000U
#define E1000E_MDIO_TIMEOUT_US      100000U

/**
 * Wait until the transaction has ended. The first check comes after the first
 * step, as in Linux.
 * @param errors Whether a timeout is logged.
 * @param valueOut Receives MDIC with its READY bit set on success.
 */
static oserr_t
__WaitReady(
    _In_  E1000eController_t*   controller,
    _In_  enum E1000eMdioErrors errors,
    _Out_ uint32_t*             valueOut)
{
    uint32_t waited = 0;
    uint32_t step = E1000E_MDIO_FIRST_STEP_US;
    uint32_t value;
    oserr_t  status;

    while (1) {
        status = E1000eWaitUs(step);
        if (status != OS_EOK) {
            return status;
        }
        waited += step;

        value = E1000eRegisterRead(&controller->Registers, E1000E_MDIC);
        if (value & E1000E_MDIC_READY) {
            *valueOut = value;
            return OS_EOK;
        }

        if (waited >= E1000E_MDIO_TIMEOUT_US) {
            if (errors == E1000E_MDIO_ERRORS_LOGGED) {
                ERROR("e1000e %u: the PHY access did not end within %u us, MDIC=0x%08x",
                    controller->Device->Base.Id, waited, value);
            }
            return OS_ETIMEOUT;
        }

        step *= 2;
        if (step > E1000E_MDIO_LONGEST_STEP_US) {
            step = E1000E_MDIO_LONGEST_STEP_US;
        }
    }
}

/**
 * Run one transaction and check its result. The PHY must be reserved.
 * @param command Operation, PHY address, register and data for MDIC.
 * @param errors Whether a failed transaction is logged.
 * @param valueOut Receives MDIC after the transaction on success.
 */
static oserr_t
__RunTransaction(
    _In_  E1000eController_t*   controller,
    _In_  uint32_t              command,
    _In_  enum E1000eMdioErrors errors,
    _Out_ uint32_t*             valueOut)
{
    uint32_t value;
    oserr_t  status;

    status = E1000eMacWrite(controller, E1000E_MDIC, command);
    if (status != OS_EOK) {
        return status;
    }

    status = __WaitReady(controller, errors, &value);
    if (status != OS_EOK) {
        return status;
    }

    if (value & E1000E_MDIC_ERROR) {
        if (errors == E1000E_MDIO_ERRORS_LOGGED) {
            ERROR("e1000e %u: the PHY access 0x%08x failed, MDIC=0x%08x",
                controller->Device->Base.Id, command, value);
        }
        return OS_EDEVFAULT;
    }

    // A result for another register belongs to an access that is not ours.
    // Linux checks this too. A card that is gone reads as all ones, which has
    // the error bit set.
    if ((value ^ command) & E1000E_MDIC_REGISTER_MASK) {
        if (errors == E1000E_MDIO_ERRORS_LOGGED) {
            ERROR("e1000e %u: the PHY access 0x%08x ended with the result of another register, MDIC=0x%08x",
                controller->Device->Base.Id, command, value);
        }
        return OS_EDEVFAULT;
    }
    *valueOut = value;
    return OS_EOK;
}

/**
 * Reserve the PHY, run one transaction and give the PHY back. The PHY is given
 * back after a failed transaction too.
 */
static oserr_t
__Transaction(
    _In_  E1000eController_t* controller,
    _In_  uint32_t            command,
    _Out_ uint32_t*           valueOut)
{
    oserr_t status;
    oserr_t unlockStatus;

    status = controller->Family->LockPhy(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __RunTransaction(controller, command, E1000E_MDIO_ERRORS_LOGGED, valueOut);
    unlockStatus = controller->Family->UnlockPhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    return unlockStatus;
}

static uint32_t
__Command(
    _In_ uint32_t operation,
    _In_ uint8_t  address,
    _In_ uint8_t  reg)
{
    return operation | ((uint32_t)address << E1000E_MDIC_PHY_SHIFT) |
        ((uint32_t)reg << E1000E_MDIC_REGISTER_SHIFT);
}

oserr_t
E1000eMdioRead(
    _In_  E1000eController_t*   controller,
    _In_  uint8_t               address,
    _In_  uint8_t               reg,
    _In_  enum E1000eMdioErrors errors,
    _Out_ uint16_t*             valueOut)
{
    uint32_t result;
    oserr_t  status;

    status = __RunTransaction(controller, __Command(E1000E_MDIC_READ, address, reg), errors, &result);
    if (status != OS_EOK) {
        return status;
    }
    *valueOut = (uint16_t)(result & E1000E_MDIC_DATA_MASK);
    return OS_EOK;
}

oserr_t
E1000eMdioWrite(
    _In_ E1000eController_t*   controller,
    _In_ uint8_t               address,
    _In_ uint8_t               reg,
    _In_ enum E1000eMdioErrors errors,
    _In_ uint16_t              value)
{
    uint32_t result;

    return __RunTransaction(controller, __Command(E1000E_MDIC_WRITE, address, reg) | value, errors, &result);
}

static oserr_t
__Read(
    _In_  void*     context,
    _In_  uint8_t   address,
    _In_  uint8_t   reg,
    _Out_ uint16_t* value)
{
    uint32_t result;
    oserr_t  status;

    status = __Transaction(context, __Command(E1000E_MDIC_READ, address, reg), &result);
    if (status != OS_EOK) {
        return status;
    }
    *value = (uint16_t)(result & E1000E_MDIC_DATA_MASK);
    return OS_EOK;
}

static oserr_t
__Write(
    _In_ void*    context,
    _In_ uint8_t  address,
    _In_ uint8_t  reg,
    _In_ uint16_t value)
{
    uint32_t result;

    return __Transaction(context, __Command(E1000E_MDIC_WRITE, address, reg) | value, &result);
}

static oserr_t
__Delay(
    _In_ void*    context,
    _In_ uint32_t microseconds)
{
    // The delay needs nothing from the controller.
    (void)context;
    return E1000eWaitUs(microseconds);
}

const struct MdioOperations g_e1000eMdioOperations = {
    .Read = __Read,
    .Write = __Write,
    .DelayUs = __Delay
};
