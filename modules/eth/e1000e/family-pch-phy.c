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
 * PHY of the I217, I218 and I219. See family-pch-phy.h.
 *
 * Linux functions named in this file are in ich8lan.c of its e1000e driver
 * (6.12), unless another file is named. The driver has not run on one of these
 * chips yet, so each step names the function it was taken from.
 */

#include <ddk/utils.h>

#include "e1000e.h"
#include "family-pch-phy.h"

// Pages from here on answer at the first MDIO address, and the ones below it at
// the second (e1000_get_phy_addr_for_hv_page in phy.c).
#define E1000E_PCH_PHY_HIGH_PAGE         768U
#define E1000E_PCH_PHY_HIGH_PAGE_ADDRESS 1U

// The page number and the register number in a register name.
#define E1000E_PCH_PHY_PAGE_SHIFT  5U
#define E1000E_PCH_PHY_NUMBER_MASK 0x1FU

// Register 31 at the first MDIO address selects the page. It takes the page
// number shifted by five bits. Registers up to 15 are the same on every page
// (MAX_PHY_MULTI_PAGE_REG in Linux).
#define E1000E_PCH_PHY_PAGE_SELECT  31U
#define E1000E_PCH_PHY_LAST_UNPAGED 15U

// Meteor Point tries a failed transaction two more times, 10 ms apart
// (e1000_init_phy_params_pchlan, e1000e_read_phy_reg_mdic in phy.c).
#define E1000E_PCH_MDIO_RETRIES       2U
#define E1000E_PCH_MDIO_RETRY_WAIT_US 10000U

// Longest wait for the PHY access flag to become free, longest wait for it to be
// granted, and the time between two checks (PHY_CFG_TIMEOUT and SW_FLAG_TIMEOUT
// in e1000_acquire_swflag_ich8lan).
#define E1000E_PCH_FLAG_FREE_TIMEOUT_US  100000U
#define E1000E_PCH_FLAG_GRANT_TIMEOUT_US 1000000U
#define E1000E_PCH_FLAG_STEP_US          1000U

// Longest wait for the ME to allow a reset of the PHY
// (e1000_check_reset_block_ich8lan).
#define E1000E_PCH_RESET_ALLOWED_TIMEOUT_US 300000U
#define E1000E_PCH_RESET_ALLOWED_STEP_US    10000U

// Time PHY_RST stays set, and the time the PHY gets afterwards
// (e1000e_phy_hw_reset_generic in phy.c).
#define E1000E_PCH_PHY_RESET_US       100U
#define E1000E_PCH_PHY_RESET_AFTER_US 150U

// Wait after a PHY reset before the card is asked whether the PHY has its
// settings, longest wait for that, and the time between two checks. Linux checks
// every 100 us for the same time (e1000_get_cfg_done_ich8lan and
// e1000_lan_init_done_ich8lan).
#define E1000E_PCH_SETTINGS_FIRST_WAIT_US 10000U
#define E1000E_PCH_SETTINGS_TIMEOUT_US    150000U
#define E1000E_PCH_SETTINGS_STEP_US       1000U

// Time the PHY gets before the driver writes its settings
// (e1000_post_phy_reset_ich8lan).
#define E1000E_PCH_SETTINGS_QUIET_US 10000U

// Power cycle of the PHY: the time its power is off, the longest wait until the
// card reports the end of the cycle, and the time the PHY gets afterwards
// (e1000_toggle_lanphypc_pch_lpt).
#define E1000E_PCH_POWER_OFF_US           10U
#define E1000E_PCH_POWER_CYCLE_STEP_US    5000U
#define E1000E_PCH_POWER_CYCLE_TIMEOUT_US 105000U
#define E1000E_PCH_POWER_CYCLE_AFTER_US   30000U

// Time the MAC gets after its link to the PHY was switched to the SMBus
// (e1000_init_phy_workarounds_pchlan).
#define E1000E_PCH_SMBUS_WAIT_US 50000U

// Longest wait for the ME to end the ultra low power state, the time after which
// it is slower than it should be, and the time between two checks. After the
// driver ended the state by itself, the PHY gets some time
// (e1000_disable_ulp_lpt_lp).
#define E1000E_PCH_ULP_TIMEOUT_US 2500000U
#define E1000E_PCH_ULP_SLOW_US    1000000U
#define E1000E_PCH_ULP_STEP_US    10000U
#define E1000E_PCH_ULP_AFTER_US   50000U

// Reads of the PHY identifier before the driver gives up (e1000e_get_phy_id in
// phy.c and e1000_phy_is_accessible_pchlan).
#define E1000E_PCH_PHY_ID_TRIES 2U

static uint32_t
__ReadState(
    _In_ E1000eController_t* controller)
{
    return E1000eRegisterRead(&controller->Registers, E1000E_FWSM);
}

static bool
__IsFirmwareRunning(
    _In_ E1000eController_t* controller)
{
    return (__ReadState(controller) & E1000E_FWSM_FW_VALID) != 0;
}

/**
 * Wait until the PHY access flag reads as wanted.
 * @param wanted E1000E_EXTCNF_CTRL_SWFLAG for a set flag, or zero.
 */
static oserr_t
__WaitForFlag(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            wanted,
    _In_ uint32_t            timeout)
{
    uint32_t waited = 0;
    uint32_t value;
    oserr_t  status;

    while (1) {
        value = E1000eRegisterRead(&controller->Registers, E1000E_EXTCNF_CTRL);
        if ((value & E1000E_EXTCNF_CTRL_SWFLAG) == wanted) {
            return OS_EOK;
        }

        if (waited >= timeout) {
            return OS_ETIMEOUT;
        }

        status = E1000eWaitUs(E1000E_PCH_FLAG_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_PCH_FLAG_STEP_US;
    }
}

// The flag must be free first, as this driver never holds it here. Then it is
// requested, and reads as set once the ME has let go of the PHY
// (e1000_acquire_swflag_ich8lan).
oserr_t
E1000ePchPhyLock(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = __WaitForFlag(controller, 0, E1000E_PCH_FLAG_FREE_TIMEOUT_US);
    if (status == OS_EOK) {
        status = E1000eMacModify(controller, E1000E_EXTCNF_CTRL, 0, E1000E_EXTCNF_CTRL_SWFLAG);
        if (status != OS_EOK) {
            return status;
        }
        status = __WaitForFlag(controller, E1000E_EXTCNF_CTRL_SWFLAG, E1000E_PCH_FLAG_GRANT_TIMEOUT_US);
        if (status == OS_EOK) {
            return OS_EOK;
        }

        // Take the request back, so the flag cannot turn up as set later with
        // nobody to clear it. The error of the wait is the one that counts, and
        // a failed write is logged.
        (void)E1000eMacModify(controller, E1000E_EXTCNF_CTRL, E1000E_EXTCNF_CTRL_SWFLAG, 0);
    }

    ERROR("e1000e %u: the management engine did not let the driver use the PHY (%u), FWSM=0x%08x EXTCNF_CTRL=0x%08x",
        controller->Device->Base.Id, status, __ReadState(controller),
        E1000eRegisterRead(&controller->Registers, E1000E_EXTCNF_CTRL));
    return status;
}

oserr_t
E1000ePchPhyUnlock(
    _In_ E1000eController_t* controller)
{
    uint32_t value;

    // A flag that somebody else cleared must not be written, as it may belong to
    // the ME by now (e1000_release_swflag_ich8lan).
    value = E1000eRegisterRead(&controller->Registers, E1000E_EXTCNF_CTRL);
    if (!(value & E1000E_EXTCNF_CTRL_SWFLAG)) {
        WARNING("e1000e %u: the PHY access flag was cleared while the driver used the PHY, EXTCNF_CTRL=0x%08x",
            controller->Device->Base.Id, value);
        return OS_EOK;
    }
    return E1000eMacWrite(controller, E1000E_EXTCNF_CTRL, value & ~E1000E_EXTCNF_CTRL_SWFLAG);
}

oserr_t
E1000ePchPhyUnlockAfter(
    _In_ E1000eController_t* controller,
    _In_ oserr_t             status)
{
    oserr_t unlockStatus;

    unlockStatus = E1000ePchPhyUnlock(controller);
    return status != OS_EOK ? status : unlockStatus;
}

/**
 * What a transaction does with the register.
 */
enum __Direction {
    __DIRECTION_READ,
    __DIRECTION_WRITE
};

/**
 * Run one MDIO transaction. On Meteor Point a failed one is tried again, unless
 * the caller expects failures. Linux turns its retries off for the same calls
 * (e1000e_disable_phy_retry in phy.c).
 * @param value Value to write, or receives the value that was read.
 */
static oserr_t
__Transfer(
    _In_    E1000eController_t*   controller,
    _In_    enum __Direction      direction,
    _In_    uint8_t               address,
    _In_    uint8_t               number,
    _In_    enum E1000eMdioErrors errors,
    _InOut_ uint16_t*             value)
{
    enum E1000eMdioErrors tryErrors;
    uint32_t              retries = 0;
    oserr_t               status;

    if (controller->Family->Generation >= E1000E_GENERATION_MTP && errors == E1000E_MDIO_ERRORS_LOGGED) {
        retries = E1000E_PCH_MDIO_RETRIES;
    }

    while (1) {
        // Only the last try is an error.
        tryErrors = retries != 0 ? E1000E_MDIO_ERRORS_EXPECTED : errors;
        if (direction == __DIRECTION_READ) {
            status = E1000eMdioRead(controller, address, number, tryErrors, value);
        } else {
            status = E1000eMdioWrite(controller, address, number, tryErrors, *value);
        }
        if (status == OS_EOK || retries == 0) {
            return status;
        }
        retries--;

        status = E1000eWaitUs(E1000E_PCH_MDIO_RETRY_WAIT_US);
        if (status != OS_EOK) {
            return status;
        }
    }
}

/**
 * Read or write a PHY register, after selecting its page. The PHY must be
 * reserved, as another access in between could select another page
 * (__e1000_read_phy_reg_hv and __e1000_write_phy_reg_hv in phy.c).
 */
static oserr_t
__Access(
    _In_    E1000eController_t*   controller,
    _In_    enum __Direction      direction,
    _In_    uint32_t              reg,
    _In_    enum E1000eMdioErrors errors,
    _InOut_ uint16_t*             value)
{
    uint32_t page = reg >> E1000E_PCH_PHY_PAGE_SHIFT;
    uint8_t  number = (uint8_t)(reg & E1000E_PCH_PHY_NUMBER_MASK);
    uint8_t  address = E1000E_PCH_PHY_ADDRESS;
    uint16_t select;
    oserr_t  status;

    // Page 768 is page 0 of the first address.
    if (page >= E1000E_PCH_PHY_HIGH_PAGE) {
        address = E1000E_PCH_PHY_HIGH_PAGE_ADDRESS;
    }
    if (page == E1000E_PCH_PHY_HIGH_PAGE) {
        page = 0;
    }

    if (number > E1000E_PCH_PHY_LAST_UNPAGED) {
        // The page is always selected at the first address, also for a register
        // at the second.
        select = (uint16_t)(page << E1000E_PCH_PHY_PAGE_SHIFT);
        status = __Transfer(
            controller,
            __DIRECTION_WRITE,
            E1000E_PCH_PHY_HIGH_PAGE_ADDRESS,
            E1000E_PCH_PHY_PAGE_SELECT,
            errors,
            &select
        );
        if (status != OS_EOK) {
            return status;
        }
    }
    return __Transfer(controller, direction, address, number, errors, value);
}

oserr_t
E1000ePchPhyRead(
    _In_  E1000eController_t* controller,
    _In_  uint32_t            reg,
    _Out_ uint16_t*           valueOut)
{
    return __Access(controller, __DIRECTION_READ, reg, E1000E_MDIO_ERRORS_LOGGED, valueOut);
}

oserr_t
E1000ePchPhyWrite(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            reg,
    _In_ uint16_t            value)
{
    return __Access(controller, __DIRECTION_WRITE, reg, E1000E_MDIO_ERRORS_LOGGED, &value);
}

oserr_t
E1000ePchPhyModify(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            reg,
    _In_ uint16_t            clear,
    _In_ uint16_t            set)
{
    uint16_t value;
    oserr_t  status;

    status = E1000ePchPhyRead(controller, reg, &value);
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyWrite(controller, reg, (uint16_t)((value & ~clear) | set));
}

oserr_t
E1000ePchPhyCheckReset(
    _In_ E1000eController_t* controller)
{
    uint32_t waited = 0;
    oserr_t  status;

    // The bit is set while a reset is allowed (e1000_check_reset_block_ich8lan).
    while (!(__ReadState(controller) & E1000E_FWSM_PHY_RESET_OK)) {
        if (waited >= E1000E_PCH_RESET_ALLOWED_TIMEOUT_US) {
            return OS_EBUSY;
        }

        status = E1000eWaitUs(E1000E_PCH_RESET_ALLOWED_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_PCH_RESET_ALLOWED_STEP_US;
    }
    return OS_EOK;
}

/**
 * Check whether the ME allows a reset of the PHY, and log if it does not.
 */
static oserr_t
__RequireReset(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = E1000ePchPhyCheckReset(controller);
    if (status == OS_EBUSY) {
        ERROR("e1000e %u: the management engine forbids a reset of the PHY, so the card cannot be used, FWSM=0x%08x",
            controller->Device->Base.Id, __ReadState(controller));
    }
    return status;
}

static oserr_t
__UseSmbus(
    _In_ E1000eController_t* controller)
{
    return E1000eMacModify(controller, E1000E_CTRL_EXT, 0, E1000E_CTRL_EXT_FORCE_SMBUS);
}

static oserr_t
__UsePcie(
    _In_ E1000eController_t* controller)
{
    return E1000eMacModify(controller, E1000E_CTRL_EXT, E1000E_CTRL_EXT_FORCE_SMBUS, 0);
}

/**
 * Switch the power of the PHY off and on again. This also takes it out of SMBus
 * mode (e1000_toggle_lanphypc_pch_lpt).
 */
static oserr_t
__PowerCyclePhy(
    _In_ E1000eController_t* controller)
{
    uint32_t waited = 0;
    uint32_t control;
    oserr_t  status;

    status = E1000eMacModify(controller, E1000E_FEXTNVM3,
        E1000E_FEXTNVM3_PHY_TIME_MASK, E1000E_FEXTNVM3_PHY_TIME_50_MS);
    if (status != OS_EOK) {
        return status;
    }

    // The driver takes the power pin over at the level "off", and then gives it
    // back, which turns the power on. The reads make sure that each write has
    // arrived before the time starts.
    control = E1000eRegisterRead(&controller->Registers, E1000E_CTRL);
    control &= ~E1000E_CTRL_LANPHYPC_VALUE;
    status = E1000eMacWrite(controller, E1000E_CTRL, control | E1000E_CTRL_LANPHYPC_OVERRIDE);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    status = E1000eWaitUs(E1000E_PCH_POWER_OFF_US);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eMacWrite(controller, E1000E_CTRL, control & ~E1000E_CTRL_LANPHYPC_OVERRIDE);
    if (status != OS_EOK) {
        return status;
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);

    do {
        status = E1000eWaitUs(E1000E_PCH_POWER_CYCLE_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_PCH_POWER_CYCLE_STEP_US;
    } while (!(E1000eRegisterRead(&controller->Registers, E1000E_CTRL_EXT) & E1000E_CTRL_EXT_LPCD) &&
             waited < E1000E_PCH_POWER_CYCLE_TIMEOUT_US);
    return E1000eWaitUs(E1000E_PCH_POWER_CYCLE_AFTER_US);
}

/**
 * Wait until the card says that the PHY has its settings after a reset
 * (e1000_get_cfg_done_ich8lan). A card that never says so is used anyway, as in
 * Linux. Linux also checks here that the NVM is valid, which this driver cannot
 * do, as it does not read the NVM.
 */
static oserr_t
__WaitForSettings(
    _In_ E1000eController_t* controller)
{
    uint32_t waited = 0;
    uint32_t value;
    oserr_t  status;

    status = E1000eWaitUs(E1000E_PCH_SETTINGS_FIRST_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }

    while (1) {
        value = E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
        if (value & E1000E_STATUS_LAN_INIT_DONE) {
            break;
        }

        if (waited >= E1000E_PCH_SETTINGS_TIMEOUT_US) {
            WARNING("e1000e %u: the card did not report the PHY settings within %u us after the reset, STATUS=0x%08x",
                controller->Device->Base.Id, waited, value);
            break;
        }

        status = E1000eWaitUs(E1000E_PCH_SETTINGS_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_PCH_SETTINGS_STEP_US;
    }

    // Clear the two bits for the next reset.
    status = E1000eMacModify(controller, E1000E_STATUS, E1000E_STATUS_LAN_INIT_DONE, 0);
    if (status != OS_EOK) {
        return status;
    }
    value = E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    if (!(value & E1000E_STATUS_PHYRA)) {
        return OS_EOK;
    }
    return E1000eMacWrite(controller, E1000E_STATUS, value & ~E1000E_STATUS_PHYRA);
}

/**
 * Reset the PHY alone (e1000e_phy_hw_reset_generic in phy.c).
 */
static oserr_t
__ResetPhy(
    _In_ E1000eController_t* controller)
{
    uint32_t control;
    oserr_t  status;

    status = E1000ePchPhyLock(controller);
    if (status != OS_EOK) {
        return status;
    }

    control = E1000eRegisterRead(&controller->Registers, E1000E_CTRL);
    status = E1000eMacWrite(controller, E1000E_CTRL, control | E1000E_CTRL_PHY_RST);
    if (status == OS_EOK) {
        (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
        status = E1000eWaitUs(E1000E_PCH_PHY_RESET_US);
    }

    // The bit is cleared after a failed wait too, or the PHY would stay in its
    // reset.
    if (status == OS_EOK) {
        status = E1000eMacWrite(controller, E1000E_CTRL, control);
    } else {
        (void)E1000eMacWrite(controller, E1000E_CTRL, control);
    }
    (void)E1000eRegisterRead(&controller->Registers, E1000E_STATUS);
    if (status == OS_EOK) {
        status = E1000eWaitUs(E1000E_PCH_PHY_RESET_AFTER_US);
    }

    status = E1000ePchPhyUnlockAfter(controller, status);
    if (status != OS_EOK) {
        return status;
    }
    return __WaitForSettings(controller);
}

/**
 * Ask the ME to end the ultra low power state, and wait until it has
 * (e1000_disable_ulp_lpt_lp, the part with ME firmware).
 */
static oserr_t
__EndUltraLowPowerByFirmware(
    _In_ E1000eController_t* controller)
{
    uint32_t waited = 0;
    oserr_t  status;

    status = E1000eMacModify(controller, E1000E_H2ME, E1000E_H2ME_ULP, E1000E_H2ME_ENFORCE);
    if (status != OS_EOK) {
        return status;
    }

    while (__ReadState(controller) & E1000E_FWSM_ULP_CFG_DONE) {
        if (waited >= E1000E_PCH_ULP_TIMEOUT_US) {
            return OS_ETIMEOUT;
        }

        status = E1000eWaitUs(E1000E_PCH_ULP_STEP_US);
        if (status != OS_EOK) {
            return status;
        }
        waited += E1000E_PCH_ULP_STEP_US;
    }

    if (waited > E1000E_PCH_ULP_SLOW_US) {
        WARNING("e1000e %u: the management engine took %u ms to wake the PHY, which is a firmware fault",
            controller->Device->Base.Id, waited / 1000);
    }
    return E1000eMacModify(controller, E1000E_H2ME, E1000E_H2ME_ENFORCE, 0);
}

/**
 * Read the SMBus control of the PHY. The first read fails when the MAC and the PHY
 * use different wires. The MAC is then switched to the SMBus as well.
 */
static oserr_t
__FindSmbusControl(
    _In_  E1000eController_t* controller,
    _Out_ uint16_t*           valueOut)
{
    oserr_t status;

    status = __Access(controller, __DIRECTION_READ, E1000E_PCH_PHY_SMBUS, E1000E_MDIO_ERRORS_EXPECTED, valueOut);
    if (status == OS_EOK) {
        return OS_EOK;
    }

    status = __UseSmbus(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eWaitUs(E1000E_PCH_SMBUS_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }
    return __Access(controller, __DIRECTION_READ, E1000E_PCH_PHY_SMBUS, E1000E_MDIO_ERRORS_EXPECTED, valueOut);
}

/**
 * Take the PHY out of the ultra low power state with the PHY reserved. Used
 * when no ME firmware runs (e1000_disable_ulp_lpt_lp, the part without it).
 */
static oserr_t
__EndUltraLowPowerByDriver(
    _In_ E1000eController_t* controller)
{
    uint16_t value;
    oserr_t  status;

    status = __PowerCyclePhy(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __FindSmbusControl(controller, &value);
    if (status != OS_EOK) {
        return status;
    }

    // Both sides go back to PCIe. The write to the PHY can report an error,
    // because the wires change during it. That is expected.
    value &= (uint16_t)~E1000E_PCH_PHY_SMBUS_FORCE;
    (void)__Access(controller, __DIRECTION_WRITE, E1000E_PCH_PHY_SMBUS, E1000E_MDIO_ERRORS_EXPECTED, &value);
    status = __UsePcie(controller);
    if (status != OS_EOK) {
        return status;
    }

    // Entering the state turned K1 off.
    status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_LINK_POWER, 0, E1000E_PCH_PHY_LINK_POWER_K1);
    if (status != OS_EOK) {
        return status;
    }

    // The settings are written first, and then again with the start bit.
    status = E1000ePchPhyRead(controller, E1000E_PCH_PHY_ULP, &value);
    if (status != OS_EOK) {
        return status;
    }
    value &= (uint16_t)~E1000E_PCH_PHY_ULP_MODE_BITS;
    status = E1000ePchPhyWrite(controller, E1000E_PCH_PHY_ULP, value);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000ePchPhyWrite(controller, E1000E_PCH_PHY_ULP, value | E1000E_PCH_PHY_ULP_START);
    if (status != OS_EOK) {
        return status;
    }
    return E1000eMacModify(controller, E1000E_FEXTNVM7, E1000E_FEXTNVM7_DISABLE_SMB_PERST, 0);
}

/**
 * Take the PHY out of the ultra low power state. Nothing says whether it is in
 * that state, so this always runs (e1000_disable_ulp_lpt_lp with force set).
 */
static oserr_t
__EndUltraLowPower(
    _In_ E1000eController_t* controller)
{
    oserr_t status;
    oserr_t resetStatus;

    if (__IsFirmwareRunning(controller)) {
        return __EndUltraLowPowerByFirmware(controller);
    }

    // The steps below start with a power cycle, which resets the PHY. Linux does
    // not check here whether the ME allows that.
    status = E1000ePchPhyCheckReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000ePchPhyLock(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000ePchPhyUnlockAfter(controller, __EndUltraLowPowerByDriver(controller));

    // The PHY is reset also when the steps above failed. Linux writes the PHY
    // settings after this reset as well. Two more resets follow, which would undo
    // them, so they are only written after the last one.
    resetStatus = __ResetPhy(controller);
    if (resetStatus == OS_EOK) {
        resetStatus = E1000eWaitUs(E1000E_PCH_ULP_AFTER_US);
    }
    return status != OS_EOK ? status : resetStatus;
}

/**
 * Read the PHY identifier. A PHY that answers without an error counts as reachable,
 * also when the identifier makes no sense, as in Linux for these chips. The slow
 * MDIO mode may still help then.
 * @param idOut Receives the identifier, or zero if none was read.
 * @return OS_EOK, or the error of the last MDIO transaction, which is not logged.
 */
static oserr_t
__ReadIdentifier(
    _In_  E1000eController_t* controller,
    _Out_ uint32_t*           idOut)
{
    uint16_t high;
    uint16_t low;
    oserr_t  status = OS_EOK;

    *idOut = 0;
    for (uint32_t i = 0; i < E1000E_PCH_PHY_ID_TRIES; i++) {
        status = __Access(controller, __DIRECTION_READ, PHY_ID1, E1000E_MDIO_ERRORS_EXPECTED, &high);
        if (status != OS_EOK || high == UINT16_MAX) {
            continue;
        }

        status = __Access(controller, __DIRECTION_READ, PHY_ID2, E1000E_MDIO_ERRORS_EXPECTED, &low);
        if (status != OS_EOK || low == UINT16_MAX) {
            continue;
        }
        *idOut = (uint32_t)high << 16 | low;
        break;
    }
    return status;
}

/**
 * Try whether the PHY answers. If it does and no ME firmware runs, make sure that
 * both sides use PCIe (e1000_phy_is_accessible_pchlan). With an active ME the
 * choice of the wires is up to the ME.
 */
static oserr_t
__TryPhy(
    _In_  E1000eController_t* controller,
    _Out_ uint32_t*           idOut)
{
    uint16_t value;
    oserr_t  status;

    status = __ReadIdentifier(controller, idOut);
    if (status != OS_EOK) {
        return status;
    }
    if (__IsFirmwareRunning(controller)) {
        return OS_EOK;
    }

    // Switching the wires can end the access with an error, which is expected.
    status = __Access(controller, __DIRECTION_READ, E1000E_PCH_PHY_SMBUS, E1000E_MDIO_ERRORS_EXPECTED, &value);
    if (status == OS_EOK) {
        value &= (uint16_t)~E1000E_PCH_PHY_SMBUS_FORCE;
        (void)__Access(controller, __DIRECTION_WRITE, E1000E_PCH_PHY_SMBUS, E1000E_MDIO_ERRORS_EXPECTED, &value);
    }
    return __UsePcie(controller);
}

/**
 * Find a way to reach the PHY. Each step is only taken if the one before did not
 * help: over the wires as they are, with the MAC on the SMBus, after a power cycle
 * of the PHY, and after that with the MAC on PCIe
 * (e1000_init_phy_workarounds_pchlan). The PHY must be reserved.
 */
static oserr_t
__ReachPhy(
    _In_  E1000eController_t* controller,
    _Out_ uint32_t*           idOut)
{
    oserr_t status;

    if (__TryPhy(controller, idOut) == OS_EOK) {
        return OS_EOK;
    }

    status = __UseSmbus(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eWaitUs(E1000E_PCH_SMBUS_WAIT_US);
    if (status != OS_EOK) {
        return status;
    }
    if (__TryPhy(controller, idOut) == OS_EOK) {
        return OS_EOK;
    }

    // The power cycle resets the PHY too, so the ME must allow it.
    status = __RequireReset(controller);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("e1000e %u: the PHY does not answer, switching its power off and on", controller->Device->Base.Id);
    status = __PowerCyclePhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    if (__TryPhy(controller, idOut) == OS_EOK) {
        return OS_EOK;
    }

    // The power cycle ends the SMBus mode of the PHY, so the MAC must not use the
    // SMBus either.
    status = __UsePcie(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __TryPhy(controller, idOut);
    if (status != OS_EOK) {
        ERROR("e1000e %u: the PHY does not answer (%u), also not after a power cycle",
            controller->Device->Base.Id, status);
    }
    return status;
}

/**
 * Check that the PHY is the one the family is for. If no identifier could be read
 * before, the PHY is asked again in its slow MDIO mode
 * (e1000_init_phy_params_pchlan, e1000_set_mdio_slow_mode_hv).
 */
static oserr_t
__CheckIdentifier(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            id)
{
    oserr_t status;

    if (id == 0) {
        status = E1000ePchPhyLock(controller);
        if (status != OS_EOK) {
            return status;
        }
        status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_MDIO_MODE, 0, E1000E_PCH_PHY_MDIO_MODE_SLOW);
        if (status == OS_EOK) {
            status = __ReadIdentifier(controller, &id);
        }
        status = E1000ePchPhyUnlockAfter(controller, status);
        if (status != OS_EOK) {
            ERROR("e1000e %u: reading the PHY identifier in slow mode failed: %u", controller->Device->Base.Id, status);
            return status;
        }
    }

    if ((id & E1000E_PCH_PHY_ID_MASK) != E1000E_PCH_PHY_ID) {
        ERROR("e1000e %u: the PHY 0x%08x is not supported, expected 0x%08x",
            controller->Device->Base.Id, id, E1000E_PCH_PHY_ID);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

/**
 * Say whether the board wants PHY settings copied from its NVM after each reset
 * (e1000_sw_lcd_config_ich8lan). The driver does not read the NVM, so it goes on
 * without them.
 */
static void
__LogMissingSettings(
    _In_ E1000eController_t* controller)
{
    uint32_t config = E1000eRegisterRead(&controller->Registers, E1000E_FEXTNVM);
    uint32_t size = E1000eRegisterRead(&controller->Registers, E1000E_EXTCNF_SIZE);

    if ((config & E1000E_FEXTNVM_SW_CONFIG) && (size & E1000E_EXTCNF_SIZE_LENGTH_MASK)) {
        WARNING("e1000e %u: the board asks for PHY settings from its NVM, which this driver does not copy, "
            "EXTCNF_SIZE=0x%08x", controller->Device->Base.Id, size);
    }
}

oserr_t
E1000ePchPhyPrepare(
    _InOut_ E1000eController_t* controller)
{
    uuid_t   deviceId = controller->Device->Base.Id;
    uint32_t id;
    oserr_t  status;

    WARNING("e1000e %u: the driver has not been tested on hardware with an %s yet",
        deviceId, controller->Family->Name);

    // The card must not write PHY settings by itself while the driver works on
    // the PHY (e1000_gate_hw_phy_config_ich8lan).
    status = E1000eMacModify(controller, E1000E_EXTCNF_CTRL, 0, E1000E_EXTCNF_CTRL_GATE_PHY_CFG);
    if (status != OS_EOK) {
        return status;
    }

    // The first generation does not have the ultra low power state. A failure is
    // not final, as the steps below may still reach the PHY.
    if (controller->Family->Generation >= E1000E_GENERATION_LPT_LP) {
        status = __EndUltraLowPower(controller);
        if (status != OS_EOK) {
            WARNING("e1000e %u: turning the ultra low power state of the PHY off failed: %u", deviceId, status);
        }
    }

    status = E1000ePchPhyLock(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000ePchPhyUnlockAfter(controller, __ReachPhy(controller, &id));
    if (status != OS_EOK) {
        return status;
    }

    // The PHY goes through a reset before anything else is written to it, so it
    // starts from a known state. The ME can take the PHY after the reset.
    status = __RequireReset(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __ResetPhy(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = __RequireReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckIdentifier(controller, id);
    if (status != OS_EOK) {
        return status;
    }
    __LogMissingSettings(controller);
    controller->PhyState = E1000E_PHY_PREPARED;
    return OS_EOK;
}

/**
 * Write the SMBus address of the PHY and the LED settings, which a reset clears
 * (e1000_write_smbus_addr, and the part of e1000_sw_lcd_config_ich8lan that does
 * not need the NVM). The ME uses the SMBus address. The PHY must be reserved.
 */
static oserr_t
__WriteBoardSettings(
    _In_ E1000eController_t* controller)
{
    uint32_t strap = E1000eRegisterRead(&controller->Registers, E1000E_STRAP);
    uint32_t speed = (strap & E1000E_STRAP_SMBUS_SPEED_MASK) >> E1000E_STRAP_SMBUS_SPEED_SHIFT;
    uint32_t leds = E1000eRegisterRead(&controller->Registers, E1000E_LEDCTL);
    uint16_t clear = E1000E_PCH_PHY_SMBUS_ADDRESS_MASK;
    uint16_t set = (uint16_t)((strap & E1000E_STRAP_SMBUS_ADDRESS_MASK) >> E1000E_STRAP_SMBUS_ADDRESS_SHIFT);
    oserr_t  status;

    // The PHY takes the speed minus one. A board without a speed keeps the one
    // that is in the PHY.
    set |= E1000E_PCH_PHY_SMBUS_ADDRESS_VALID | E1000E_PCH_PHY_SMBUS_ADDRESS_CHECK;
    if (speed != 0) {
        speed--;
        clear |= E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_LOW | E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_HIGH;
        set |= (speed & 1) ? E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_LOW : 0;
        set |= (speed & 2) ? E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_HIGH : 0;
    }

    status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_SMBUS_ADDRESS, clear, set);
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyWrite(controller, E1000E_PCH_PHY_LEDS, (uint16_t)leds);
}

/**
 * Write the power settings that the card has loaded from its NVM to the PHY, and
 * restart the negotiation so that they take effect (e1000_oem_bits_config_ich8lan).
 * The PHY must be reserved.
 */
static oserr_t
__WritePowerSettings(
    _In_ E1000eController_t* controller)
{
    uint32_t settings = E1000eRegisterRead(&controller->Registers, E1000E_PHY_CTRL);
    uint16_t set = E1000E_PCH_PHY_POWER_RESTART;

    if (settings & E1000E_PHY_CTRL_GBE_DISABLE) {
        set |= E1000E_PCH_PHY_POWER_NO_GIGABIT;
    }
    if (settings & E1000E_PHY_CTRL_D0A_LPLU) {
        set |= E1000E_PCH_PHY_POWER_LOW_SPEED;
    }
    return E1000ePchPhyModify(
        controller,
        E1000E_PCH_PHY_POWER,
        E1000E_PCH_PHY_POWER_NO_GIGABIT | E1000E_PCH_PHY_POWER_LOW_SPEED,
        set
    );
}

/**
 * Write the settings that the card leaves to the driver, with the PHY reserved.
 * The last two only when the NVM says so.
 */
static oserr_t
__WriteSettings(
    _In_ E1000eController_t* controller)
{
    uint32_t config;
    uint32_t size;
    oserr_t  status;

    status = E1000ePchPhyModify(controller, E1000E_PCH_PHY_PORT, E1000E_PCH_PHY_PORT_HOST_WAKE, 0);
    if (status != OS_EOK) {
        return status;
    }

    config = E1000eRegisterRead(&controller->Registers, E1000E_FEXTNVM);
    if (!(config & E1000E_FEXTNVM_SW_CONFIG)) {
        return OS_EOK;
    }

    // Linux writes these two only if there is a list of settings in the NVM.
    size = E1000eRegisterRead(&controller->Registers, E1000E_EXTCNF_SIZE);
    if (size & E1000E_EXTCNF_SIZE_LENGTH_MASK) {
        status = __WriteBoardSettings(controller);
        if (status != OS_EOK) {
            return status;
        }
    }
    return __WritePowerSettings(controller);
}

// e1000_get_cfg_done_ich8lan, then e1000_post_phy_reset_ich8lan.
oserr_t
E1000ePchPhyFinishReset(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = __WaitForSettings(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The ME can take the PHY again after the reset. The PHY is left alone then.
    status = E1000ePchPhyCheckReset(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000eWaitUs(E1000E_PCH_SETTINGS_QUIET_US);
    if (status != OS_EOK) {
        return status;
    }

    status = E1000ePchPhyLock(controller);
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyUnlockAfter(controller, __WriteSettings(controller));
}

// e1000_copper_link_setup_82577 in phy.c. The PHY must be reserved.
static oserr_t
__SetupCopper(
    _In_ E1000eController_t* controller)
{
    oserr_t status;

    status = E1000ePchPhyModify(
        controller,
        E1000E_PCH_PHY_COPPER,
        0,
        E1000E_PCH_PHY_COPPER_CARRIER | E1000E_PCH_PHY_COPPER_DOWNSHIFT
    );
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyModify(
        controller,
        E1000E_PCH_PHY_CROSSOVER,
        E1000E_PCH_PHY_CROSSOVER_MASK,
        E1000E_PCH_PHY_CROSSOVER_AUTO
    );
}

oserr_t
E1000ePchPhyStart(
    _InOut_ E1000eController_t* controller)
{
    oserr_t status;

    // Linux leaves the PHY alone here while the ME forbids a reset
    // (e1000_setup_link_ich8lan). This driver does not use the card then.
    status = __RequireReset(controller);
    if (status != OS_EOK) {
        return status;
    }

    // These settings take effect with the negotiation, so they go first.
    status = E1000ePchPhyLock(controller);
    if (status != OS_EOK) {
        return status;
    }
    status = E1000ePchPhyUnlockAfter(controller, __SetupCopper(controller));
    if (status != OS_EOK) {
        return status;
    }

    // The family record asks for no software reset (PhyResetModeNone). The card
    // was reset together with its PHY just before, and another reset would undo
    // the settings written since. Linux does not reset the PHY this way here
    // either.
    return E1000eLinkStartPhy(controller);
}

static oserr_t
__Read(
    _In_  void*     context,
    _In_  uint8_t   address,
    _In_  uint8_t   reg,
    _Out_ uint16_t* value)
{
    oserr_t status;

    // The common code only knows the standard registers, which are on page 0. The
    // address of that page is fixed.
    (void)address;
    status = E1000ePchPhyLock(context);
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyUnlockAfter(context, E1000ePchPhyRead(context, reg, value));
}

static oserr_t
__Write(
    _In_ void*    context,
    _In_ uint8_t  address,
    _In_ uint8_t  reg,
    _In_ uint16_t value)
{
    oserr_t status;

    // As in __Read, the standard registers are on page 0 with a fixed address.
    (void)address;
    status = E1000ePchPhyLock(context);
    if (status != OS_EOK) {
        return status;
    }
    return E1000ePchPhyUnlockAfter(context, E1000ePchPhyWrite(context, reg, value));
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

const struct MdioOperations g_e1000ePchMdioOperations = {
    .Read = __Read,
    .Write = __Write,
    .DelayUs = __Delay
};
