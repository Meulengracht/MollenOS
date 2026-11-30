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
 * GEM identification, stop and setup. This file reads what the GEM was built
 * with, stops a transmitter and receiver that an earlier owner (such as the
 * bootloader) left running, and sets up the MAC address, the PHY interface,
 * the AXI settings and the MDC clock.
 */

#ifndef __RP1_GEM_MAC_H__
#define __RP1_GEM_MAC_H__

#include <os/osdefs.h>
#include <stdint.h>

DECL_STRUCT(Rp1GemController);

// Bytes in an Ethernet MAC address.
#define RP1_GEM_MAC_ADDRESS_SIZE 6U

// Longest wait for the transmitter to finish its current frame after a halt
// request, and the time between two checks. The limit is the one Linux uses
// (MACB_HALT_TIMEOUT). A full frame at 10 Mbit/s takes about 1.2 ms.
#define RP1_GEM_TX_HALT_TIMEOUT_US 14000U
#define RP1_GEM_TX_HALT_STEP_US    250U

// Time the receiver gets to finish writing a frame after it is switched off.
// The GEM has no status bit that says the receiver has stopped. This is
// longer than one full frame at 10 Mbit/s.
#define RP1_GEM_RX_STOP_WAIT_US    2000U

/**
 * How ISR is cleared, from DCFG1.IRQCOR. Reading ISR clears it on some builds
 * of the GEM. On others, ISR keeps its bits until ones are written to them.
 */
enum Rp1GemIsrClear {
    RP1_GEM_ISR_CLEARED_BY_READ,
    RP1_GEM_ISR_CLEARED_BY_WRITE
};

/**
 * Whether the hardware fields below have been read and checked. Register
 * accesses beyond the identity registers are only made once the window is
 * known to hold a usable GEM.
 */
enum Rp1GemHardwareState {
    RP1_GEM_HARDWARE_UNKNOWN,
    RP1_GEM_HARDWARE_IDENTIFIED
};

/**
 * @brief What the GEM was built with, read once at setup.
 * Mid is the module identity register. QueueMask has bit n set for every
 * queue n that exists. Bit 0 is always set. BusWidth is the RP1_GEM_DBW_*
 * value for NCFGR.
 */
typedef struct Rp1GemHardware {
    enum Rp1GemHardwareState State;
    uint32_t                 Mid;
    uint32_t                 QueueMask;
    uint32_t                 BusWidth;
    enum Rp1GemIsrClear      IsrClear;
} Rp1GemHardware_t;

/**
 * @brief Read and check the identity and build settings of the GEM.
 * Refuses a MACB (the older controller), and a GEM whose DMA cannot use
 * 64-bit addresses, which RP1 needs to reach host memory.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @return OS_EOK and Hardware.State RP1_GEM_HARDWARE_IDENTIFIED, or
 *         OS_ENOTSUPPORTED with Hardware unchanged.
 */
__EXTERN oserr_t
Rp1GemMacIdentify(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Stop the transmitter and receiver and disable every interrupt.
 * The transmitter is asked to halt and finishes the frame it is sending. The
 * receiver gets RP1_GEM_RX_STOP_WAIT_US to finish its frame. That wait runs
 * whenever either engine is on, so a retry after a failed stop waits again.
 * MDIO stays as it is, so the PHY can still be reached after the stop.
 * @param controller Identified GEM, protected by the adapter lock.
 * @return OS_EOK, OS_ETIMEOUT if the transmitter does not halt, OS_EDEVFAULT
 *         if the transmitter or receiver still reads back as on, or a register
 *         or delay error.
 */
__EXTERN oserr_t
Rp1GemMacStop(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Set up a stopped GEM: clear its status and interrupts, select RGMII,
 * apply the AXI settings and the interrupt moderation, set the MDC clock,
 * data bus width, RX offset and receive filters, program the MAC address and
 * switch the MDIO port on. The link mode bits stay clear
 * until the PHY reports a link, and the applied link is cleared to match.
 * @param controller Identified, stopped GEM with Mac, Axi and MdcDivider set,
 *                   protected by the adapter lock.
 * @return OS_EOK, OS_EDEVFAULT if a setting does not read back, or the first
 *         register write error.
 */
__EXTERN oserr_t
Rp1GemMacInitialize(
    _InOut_ Rp1GemController_t* controller);

#endif //!__RP1_GEM_MAC_H__
