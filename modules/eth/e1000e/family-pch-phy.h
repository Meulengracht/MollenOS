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
 * PHY of the I217, I218 and I219. It is a chip of its own next to the chipset,
 * and the firmware of the chipset (the Intel Management Engine, ME) uses it as
 * well. This file reserves the PHY, reaches its registers, brings it into a
 * state in which it answers, and sets it up again after a reset. Only
 * family-pch.c uses it.
 *
 * The PHY has more registers than the 32 that MDIO can name. They are sorted into
 * pages, and register 31 selects the page for the registers 16 to 31. The PHY
 * answers at two MDIO addresses: at address 2 for page 0, and at address 1 for
 * the pages from 768 on.
 */

#ifndef __E1000E_FAMILY_PCH_PHY_H__
#define __E1000E_FAMILY_PCH_PHY_H__

#include <os/osdefs.h>
#include <stdint.h>

DECL_STRUCT(E1000eController);
struct MdioOperations;

// MDIO address of the standard registers, and the identifier of the PHY. The low
// four bits of the identifier are the revision, which differs between boards.
#define E1000E_PCH_PHY_ADDRESS       2U
#define E1000E_PCH_PHY_ID            0x015400A0U
#define E1000E_PCH_PHY_ID_MASK       0xFFFFFFF0U
#define E1000E_PCH_PHY_REVISION_MASK 0x0000000FU

// Name of a PHY register: the page and the number in the page (PHY_REG in Linux).
// These are the registers and bits the family uses, with their Linux names in
// brackets.
#define E1000E_PCH_PHY_REGISTER(page, number) (((page) << 5) | (number))

// Setup of the copper link (I82577_CFG_REG). The bits report the carrier while
// sending, which half duplex needs, and allow a lower speed when a cable is too
// bad for the negotiated one.
#define E1000E_PCH_PHY_COPPER           E1000E_PCH_PHY_REGISTER(0U, 22U)
#define E1000E_PCH_PHY_COPPER_CARRIER   (1U << 15)
#define E1000E_PCH_PHY_COPPER_DOWNSHIFT (3U << 10)

// Crossed cables (I82577_PHY_CTRL_2). AUTO lets the PHY find out by itself.
#define E1000E_PCH_PHY_CROSSOVER      E1000E_PCH_PHY_REGISTER(0U, 18U)
#define E1000E_PCH_PHY_CROSSOVER_MASK 0x0600U
#define E1000E_PCH_PHY_CROSSOVER_AUTO 0x0400U

// SMBus address of the PHY (HV_SMB_ADDR). The speed of the SMBus is split over
// two bits.
#define E1000E_PCH_PHY_SMBUS_ADDRESS            E1000E_PCH_PHY_REGISTER(768U, 26U)
#define E1000E_PCH_PHY_SMBUS_ADDRESS_MASK       0x007FU
#define E1000E_PCH_PHY_SMBUS_ADDRESS_VALID      0x0080U
#define E1000E_PCH_PHY_SMBUS_ADDRESS_CHECK      0x0200U
#define E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_LOW  0x0100U
#define E1000E_PCH_PHY_SMBUS_ADDRESS_SPEED_HIGH 0x1000U

// LED settings (HV_LED_CONFIG), in the format of the LEDCTL register.
#define E1000E_PCH_PHY_LEDS E1000E_PCH_PHY_REGISTER(768U, 30U)

// Power settings of the board (HV_OEM_BITS): lowest link speed, no 1000 Mbit/s,
// and a new negotiation so that the other two take effect.
#define E1000E_PCH_PHY_POWER            E1000E_PCH_PHY_REGISTER(768U, 25U)
#define E1000E_PCH_PHY_POWER_LOW_SPEED  0x0004U
#define E1000E_PCH_PHY_POWER_NO_GIGABIT 0x0040U
#define E1000E_PCH_PHY_POWER_RESTART    0x0400U

// Speed of the MDIO port (HV_KMRN_MODE_CTRL).
#define E1000E_PCH_PHY_MDIO_MODE      E1000E_PCH_PHY_REGISTER(769U, 16U)
#define E1000E_PCH_PHY_MDIO_MODE_SLOW 0x0400U

// General port settings (BM_PORT_GEN_CFG). HOST_WAKE lets the PHY wake the
// machine for the operating system.
#define E1000E_PCH_PHY_PORT           E1000E_PCH_PHY_REGISTER(769U, 17U)
#define E1000E_PCH_PHY_PORT_HOST_WAKE 0x0010U

// SMBus control (CV_SMB_CTRL). FORCE makes the PHY use the SMBus instead of PCIe.
#define E1000E_PCH_PHY_SMBUS       E1000E_PCH_PHY_REGISTER(769U, 23U)
#define E1000E_PCH_PHY_SMBUS_FORCE 0x0001U

// Power management of the link to the MAC (HV_PM_CTRL). K1 is a power saving
// state of that link. CLOCK_REQUEST lets it turn its clock off.
#define E1000E_PCH_PHY_LINK_POWER               E1000E_PCH_PHY_REGISTER(770U, 17U)
#define E1000E_PCH_PHY_LINK_POWER_CLOCK_REQUEST 0x0200U
#define E1000E_PCH_PHY_LINK_POWER_K1            0x4000U

// Control of the link to the MAC (I217_INBAND_CTRL). The field is the time after
// which the PHY repeats a status message, in steps of 10 us.
#define E1000E_PCH_PHY_INBAND               E1000E_PCH_PHY_REGISTER(770U, 18U)
#define E1000E_PCH_PHY_INBAND_TIMEOUT_MASK  0x3F00U
#define E1000E_PCH_PHY_INBAND_TIMEOUT_SHIFT 8U

// Time before a clock of the PHY is turned off (I217_PLL_CLOCK_GATE_REG).
#define E1000E_PCH_PHY_CLOCK_GATE      E1000E_PCH_PHY_REGISTER(772U, 28U)
#define E1000E_PCH_PHY_CLOCK_GATE_MASK 0x07FFU

// Gap between the two pointers of the transmit buffer in the PHY (776.20, which
// has no name in Linux).
#define E1000E_PCH_PHY_TX_GAP       E1000E_PCH_PHY_REGISTER(776U, 20U)
#define E1000E_PCH_PHY_TX_GAP_MASK  0x0FFCU
#define E1000E_PCH_PHY_TX_GAP_SHIFT 2U

// Ultra low power state of the PHY (I218_ULP_CONFIG1). MODE_BITS are the settings
// for entering and leaving the state. START makes the PHY act on them.
#define E1000E_PCH_PHY_ULP           E1000E_PCH_PHY_REGISTER(779U, 16U)
#define E1000E_PCH_PHY_ULP_START     0x0001U
#define E1000E_PCH_PHY_ULP_MODE_BITS 0x1D74U

// Another set of registers sits behind these two (EMI registers in Linux): the
// first takes the number, the second the data. RECEIVE is I217_RX_CONFIG.
#define E1000E_PCH_PHY_EMI_NUMBER  E1000E_PCH_PHY_REGISTER(0U, 16U)
#define E1000E_PCH_PHY_EMI_DATA    E1000E_PCH_PHY_REGISTER(0U, 17U)
#define E1000E_PCH_PHY_EMI_RECEIVE 0xB20CU

// Operations for the common PHY code. Their context is the E1000eController_t.
extern const struct MdioOperations g_e1000ePchMdioOperations;

/**
 * @brief Reserve the PHY for the driver. The ME can hold the PHY for a long time,
 * so this waits for up to 1.1 seconds. LockPhy of the family.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK, OS_ETIMEOUT if the ME did not let go of the PHY, or a register
 *         or wait error. After an error the PHY is not reserved.
 */
__EXTERN oserr_t
E1000ePchPhyLock(
    _In_ E1000eController_t* controller);

/**
 * @brief Give the PHY back. UnlockPhy of the family.
 * @param controller State with a reserved PHY, protected by the adapter lock.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000ePchPhyUnlock(
    _In_ E1000eController_t* controller);

/**
 * @brief Give the PHY back after some accesses.
 * @param controller State with a reserved PHY, protected by the adapter lock.
 * @param status Result of the accesses.
 * @return That result if it is an error, otherwise the result of the unlock.
 */
__EXTERN oserr_t
E1000ePchPhyUnlockAfter(
    _In_ E1000eController_t* controller,
    _In_ oserr_t             status);

/**
 * @brief Read a register of the PHY.
 * @param controller State with a reserved PHY, protected by the adapter lock.
 * @param reg Register (E1000E_PCH_PHY_REGISTER).
 * @param valueOut Receives the value on success.
 * @return OS_EOK, or the error of the MDIO transaction, which is logged.
 */
__EXTERN oserr_t
E1000ePchPhyRead(
    _In_  E1000eController_t* controller,
    _In_  uint32_t            reg,
    _Out_ uint16_t*           valueOut);

/**
 * @brief Write a register of the PHY.
 * @param controller State with a reserved PHY, protected by the adapter lock.
 * @param reg Register (E1000E_PCH_PHY_REGISTER).
 * @param value Value to write.
 * @return OS_EOK, or the error of the MDIO transaction, which is logged.
 */
__EXTERN oserr_t
E1000ePchPhyWrite(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            reg,
    _In_ uint16_t            value);

/**
 * @brief Read a register of the PHY, change the given bits and write it back.
 * @param controller State with a reserved PHY, protected by the adapter lock.
 * @param reg Register (E1000E_PCH_PHY_REGISTER).
 * @param clear Bits to clear.
 * @param set Bits to set, after clearing.
 * @return OS_EOK, or the error of the MDIO transaction, which is logged.
 */
__EXTERN oserr_t
E1000ePchPhyModify(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            reg,
    _In_ uint16_t            clear,
    _In_ uint16_t            set);

/**
 * @brief Check whether the ME allows a reset of the PHY. Waits up to 300 ms for
 * it.
 * @param controller State protected by the adapter lock.
 * @return OS_EOK, OS_EBUSY if the ME forbids it, which is not logged, or a wait
 *         error.
 */
__EXTERN oserr_t
E1000ePchPhyCheckReset(
    _In_ E1000eController_t* controller);

/**
 * @brief Bring the PHY into a state in which it answers and check that it is the
 * expected one: turn off its ultra low power state, switch its link to the MAC
 * from SMBus to PCIe if needed, and reset it. This can take several seconds when
 * the ME is slow. PreparePhy of the family.
 * @param controller State with an identified card that has not been reset yet,
 *                   protected by the adapter lock.
 * @return OS_EOK and E1000E_PHY_PREPARED. OS_EBUSY if the ME forbids the reset of
 *         the PHY, OS_ETIMEOUT if it does not let go of the PHY, OS_ENOTSUPPORTED
 *         for another PHY, or the error of the step that failed. The card then
 *         cannot be used, and the reason is logged.
 */
__EXTERN oserr_t
E1000ePchPhyPrepare(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Wait until the PHY has its settings after a reset, and write the ones that
 * the card leaves to the driver.
 * @param controller Card whose PHY was just reset, protected by the adapter lock.
 * @return OS_EOK, or the error of the step that failed.
 */
__EXTERN oserr_t
E1000ePchPhyFinishReset(
    _In_ E1000eController_t* controller);

/**
 * @brief Set up the copper link and start the negotiation. StartPhy and RestartPhy
 * of the family, as every reset includes the PHY.
 * @param controller State with a reset card, protected by the adapter lock.
 * @return OS_EOK once the negotiation has started, OS_EBUSY if the ME forbids it,
 *         or the error of the PHY setup.
 */
__EXTERN oserr_t
E1000ePchPhyStart(
    _InOut_ E1000eController_t* controller);

#endif //!__E1000E_FAMILY_PCH_PHY_H__
