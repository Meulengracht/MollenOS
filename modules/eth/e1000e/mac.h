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
 * The parts of the MAC setup that every chip family shares: the steps around
 * the reset, the MAC address, the link settings, and the settings of the
 * receiver and the transmitter. Also holds the helpers for registers, for the
 * PCI configuration space and for waits, which log their own failures.
 */

#ifndef __E1000E_MAC_H__
#define __E1000E_MAC_H__

#include <os/osdefs.h>
#include <stdint.h>

DECL_STRUCT(E1000eController);

// Bytes in an Ethernet MAC address.
#define E1000E_MAC_ADDRESS_SIZE 6U

// Time a frame gets to finish after the receiver and the transmitter are
// switched off (10 ms, as in Linux).
#define E1000E_ENGINE_STOP_WAIT_US 10000U

// Longest wait for the card to finish its DMA requests, and the time between
// two checks. Linux uses the same values (MASTER_DISABLE_TIMEOUT).
#define E1000E_MASTER_STOP_TIMEOUT_US 80000U
#define E1000E_MASTER_STOP_STEP_US    100U

/**
 * Whether the card answers register reads. Nothing is written to a card that
 * never did.
 */
enum E1000eHardwareState {
    // No read was answered yet.
    E1000E_HARDWARE_UNKNOWN,
    E1000E_HARDWARE_IDENTIFIED,
    // The card answered earlier, but every register read as all ones when the
    // last reset was checked. It was pulled out, or lost its PCIe link.
    E1000E_HARDWARE_LOST
};

/**
 * @brief One change of a register: the bits to clear and the bits to set. The
 * families keep their chip fixes in lists of these.
 */
typedef struct E1000eRegisterFix {
    size_t   Offset;
    uint32_t Clear;
    uint32_t Set;
} E1000eRegisterFix_t;

/**
 * @brief Wait at least the given time. Waits of a millisecond or more sleep
 * the calling job, so other jobs of the driver run meanwhile. Shorter waits,
 * and all waits when the job cannot sleep, keep the CPU busy. A failed wait
 * is logged.
 * @param microseconds Time to wait.
 * @return OS_EOK, or the error of the busy-wait.
 */
__EXTERN oserr_t
E1000eWaitUs(
    _In_ uint32_t microseconds);

/**
 * @brief Write a register and log a failed write.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @param offset Byte offset of the register.
 * @param value Value to write.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eMacWrite(
    _In_ E1000eController_t* controller,
    _In_ size_t              offset,
    _In_ uint32_t            value);

/**
 * @brief Read a register, change the given bits and write it back. A failed
 * write is logged.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @param offset Byte offset of the register.
 * @param clear Bits to clear.
 * @param set Bits to set, after clearing.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eMacModify(
    _In_ E1000eController_t* controller,
    _In_ size_t              offset,
    _In_ uint32_t            clear,
    _In_ uint32_t            set);

/**
 * @brief Make a list of register changes, in order. Stops at the first write that
 * fails, which is logged.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @param fixes The changes.
 * @param count Number of changes.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eMacApplyFixes(
    _In_ E1000eController_t*        controller,
    _In_ const E1000eRegisterFix_t* fixes,
    _In_ size_t                     count);

/**
 * @brief Read from the PCI configuration space of the card. A failed read is
 * logged as a warning.
 * @param controller State with a PCI device, protected by the adapter lock.
 * @param offset Byte offset. Must be aligned to width.
 * @param width Number of bytes to read: 1, 2 or 4.
 * @param valueOut Receives the value on success.
 * @return OS_EOK, or the error of the device manager.
 */
__EXTERN oserr_t
E1000eConfigRead(
    _In_  E1000eController_t* controller,
    _In_  uint32_t            offset,
    _In_  size_t              width,
    _Out_ uint32_t*           valueOut);

/**
 * @brief Check that the card answers, and log its device ID, its family and
 * its status. Writes nothing.
 * @param controller State with mapped registers and a family, protected by
 *                   the adapter lock.
 * @return OS_EOK and Hardware E1000E_HARDWARE_IDENTIFIED, or OS_EDEVFAULT
 *         when the card reads as all ones.
 */
__EXTERN oserr_t
E1000eMacIdentify(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Stop the card and reset it. After OS_EOK the card has every
 * interrupt disabled, its receiver and transmitter are off, and it does no
 * DMA. All register settings are back at their defaults, so the chip fixes and
 * the link settings must be applied again (E1000eMacSetup). On some families the
 * PHY loses its settings and its link as well (E1000eFamily_t.RestartPhy).
 * @param controller Card that has answered before, protected by the adapter
 *                   lock.
 * @return OS_EOK, OS_ETIMEOUT if the card does not load its settings after
 *         the reset, OS_EDEVFAULT if the reset, the receiver or the
 *         transmitter still reads as on, or a register or wait error. The
 *         call can be repeated after a failure. Hardware is
 *         E1000E_HARDWARE_LOST afterwards if the card no longer answers.
 */
__EXTERN oserr_t
E1000eMacReset(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Read the card's own MAC address into the controller. The card loads
 * it from its NVM after a reset. An address is never made up.
 * @param controller Card that was just reset, protected by the adapter lock.
 * @return OS_EOK, or OS_ENOENT with Mac unchanged when the address is all
 *         zero, all ones or a group address.
 */
__EXTERN oserr_t
E1000eMacReadAddress(
    _InOut_ E1000eController_t* controller);

/**
 * @brief Redo the settings that a reset undoes: apply the chip fixes, tell the
 * card's firmware that a driver runs the card, limit how often the card
 * interrupts, and let the MAC use the link with the speed and duplex mode the
 * PHY negotiates. Pause frames are turned off. The interrupt causes, the
 * receiver and the transmitter stay off.
 * @param controller Card that was just reset, protected by the adapter lock.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eMacSetup(
    _In_ E1000eController_t* controller);

/**
 * @brief Tell the card's firmware that a driver runs the card, or that it no
 * longer does. These are TakeControl and ReleaseControl of every family.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eMacTakeControl(
    _In_ E1000eController_t* controller);

__EXTERN oserr_t
E1000eMacReleaseControl(
    _In_ E1000eController_t* controller);

/**
 * @brief Set up which frames the card receives and how it sends them, with the
 * receiver and the transmitter still off. The card accepts frames for its own
 * address and broadcast frames, and checks the checksums of what it receives.
 * @param controller Card after E1000eMacSetup, protected by the adapter lock.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eMacSetupFrames(
    _In_ E1000eController_t* controller);

/**
 * @brief Turn the transmitter and the receiver on, and check that both read
 * back as on. Only a reset may turn them off again.
 * @param controller Card with its rings and frame settings written, protected
 *                   by the adapter lock.
 * @return OS_EOK, OS_EDEVFAULT if one of them does not read back as on, or the
 *         register access error. The card may do DMA even if this fails.
 */
__EXTERN oserr_t
E1000eMacStart(
    _In_ E1000eController_t* controller);

#endif //!__E1000E_MAC_H__
