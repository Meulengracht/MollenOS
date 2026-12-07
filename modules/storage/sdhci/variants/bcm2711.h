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
 * BCM2711 EMMC2 controller variant (Raspberry Pi 4 and Compute Module 4).
 * It holds the quirks of the controller only. The board values of the slot
 * (wiring, removable, clock limit), the register window, the input clock and
 * the card supply come from the board hooks, see ../platform.h.
 *
 * Register access: the BCM2711 host only works reliably with 32-bit register
 * accesses. The variant builds the engine's 8, 16 and 32-bit hooks on top
 * of 32-bit accesses, so the engine code is the same as on a PCI host:
 * - A narrow read reads the 32-bit word that holds the register and extracts
 *   the field.
 * - A narrow write reads the word, replaces the field and writes the word
 *   back. Two exceptions: the SDHCI_INTERRUPT_STATUS word is
 *   write-one-to-clear, so its other bytes are written as zero. The
 *   SDHCI_SOFTWARE_RESET byte is written as zero when a neighbour in its word
 *   (the word at SDHCI_CLOCK_CONTROL) changes, because writing back a reset
 *   bit that is still set starts a new reset.
 * - An 8-bit write to SDHCI_BLOCK_SIZE, SDHCI_BLOCK_COUNT,
 *   SDHCI_TRANSFER_MODE or SDHCI_COMMAND is refused with OS_EINVALPARAMS.
 *   These are 16-bit registers, and a byte write would bypass the shadows
 *   below.
 *
 * The controller can lose one of two writes to the same 32-bit word when
 * they arrive within about two card clock periods of each other. Block size
 * and count share one word (SDHCI_BLOCK_SIZE_COUNT), and so do transfer mode
 * and command (SDHCI_TRANSFER_MODE_COMMAND). The engine never writes these
 * registers in halves: request.c writes each word with one 32-bit write, and
 * that is all normal use needs.
 *
 * The shadows: a caller that writes these registers with 16-bit writes, as
 * the SDHCI register map allows, would write each word twice. The shadows
 * exist so that such a caller still works. 16-bit writes of block size, block
 * count and transfer mode are collected and not written yet. A 16-bit write
 * of the command register first writes the collected block word, then
 * transfer mode and command together, and that last write starts the
 * command. Today no engine code writes these halves, so the shadows stay
 * empty, and the host tests (testing/sdhci_bcm2711_test.c) are their only
 * caller. They would be used again by engine code that writes the halves,
 * for example code ported from another driver. The 32-bit route is kept
 * consistent with them:
 * - A 32-bit write to SDHCI_BLOCK_SIZE_COUNT replaces the whole block word,
 *   so a pending block shadow is dropped.
 * - A 32-bit write to SDHCI_TRANSFER_MODE_COMMAND starts a command, like a
 *   16-bit command write. A pending block shadow is written first, then the
 *   transfer mode shadow is dropped because the new word replaces it.
 * - An 8 or 16-bit read of a shadowed register returns the shadow. A 32-bit
 *   read is always a plain read of the hardware.
 *
 * When shadows are dropped without being written: on a full reset (the
 * software reset write itself and RestoreConfiguration), and on a CMD or DAT
 * line reset. A reset ends the request the shadows were built for, so a half
 * built command must not reach the next request.
 *
 * Write delay: while the card clock runs at 400 kHz or lower, the controller
 * can also lose a write that follows another write to any register too
 * closely. Every write waits four card clock periods afterwards (rounded up to
 * whole microseconds), or 10 microseconds while the card clock is stopped.
 * Above 400 kHz there is no wait. WriteDelayUs reports the same number, so the
 * engine completes commands by polling while it is nonzero.
 *
 * Capabilities: the standard decoder runs first. The variant then sets a
 * 200 kHz minimum card clock and requires Auto CMD12 for multiple-block
 * transfers. The capability register's slot type reads "embedded" on a
 * Raspberry Pi 4, although its slot takes a removable microSD card. The
 * engine replaces it with the slot's board value.
 *
 * SD UHS-I: the variant adds nothing. Linux uses the standard SDHCI functions
 * on this host for the voltage switch, the bus speed modes and tuning
 * (sdhci_iproc_bcm2711_ops), and only replaces the register access. Here
 * the same access rules cover the registers SD UHS-I needs:
 * - Host control 2 (SDHCI_HOST_CONTROL2, 0x3E) shares its 32-bit word with
 *   the Auto CMD error status at 0x3C, which is read only. A 16-bit write
 *   of host control 2 is a narrow write as above: the word is read, the
 *   upper half replaced and the word written back.
 * - The Execute Tuning bit is read with a 16-bit read of host control 2,
 *   which reads the word and takes its upper half. The data line levels
 *   are in the 32-bit present state register, which needs no change.
 * - The write delay applies to these writes as to every other one.
 * The host lists SDR50 and DDR50 and says that SDR50 needs tuning. SD
 * UHS-I ran on a Raspberry Pi 4 on 2026-12-07: a card switched to 1.8 V and
 * came up at DDR50 at 50 MHz, tuned after 40 tuning blocks. SDR50 has not
 * run there.
 *
 * DMA: the 64-bit table format is never used, because the controller's bus
 * to memory is not known to carry the upper address bits. The variant leaves
 * SDHCI_VARIANT_ADMA2_64 clear, which decides it.
 */

#ifndef __SDHCI_VARIANT_BCM2711_H__
#define __SDHCI_VARIANT_BCM2711_H__

#include <os/osdefs.h>
#include "../variant.h"

// Lowest card clock in Hz. The controller hangs when the card clock is far
// below its input clock, which Linux saw while probing an empty slot at
// 100 kHz with a 500 MHz core clock. 200 kHz avoids it.
#define SDHCI_BCM2711_MINIMUM_CLOCK_HZ   200000U

// Card clock in Hz at or below which every register write is followed by a
// delay.
#define SDHCI_BCM2711_DELAY_CLOCK_LIMIT_HZ 400000U
// Number of card clock periods to wait after a write at those rates.
#define SDHCI_BCM2711_DELAY_CLOCK_PERIODS  4U
// Wait after a write while the card clock is stopped, in microseconds.
#define SDHCI_BCM2711_STOPPED_DELAY_US     10U

/**
 * @brief A 32-bit register word collected from 16-bit writes and not written
 * to the host yet.
 */
typedef struct SDHCIBcm2711Shadow {
    uint32_t Value;
    // Set while Value holds a write that has not reached the host.
    bool     Pending;
} SDHCIBcm2711Shadow_t;

/**
 * @brief State of the BCM2711 variant for one controller.
 *
 * The engine allocates it zeroed in SDHCIControllerPrepare and keeps it in
 * SDHCIController_t.VariantContext until teardown is done. Zero is the
 * starting state: no shadow holds a pending write.
 */
typedef struct SDHCIBcm2711Context {
    // Block size and count word (SDHCI_BLOCK_SIZE_COUNT).
    SDHCIBcm2711Shadow_t Block;
    // Transfer mode and command word (SDHCI_TRANSFER_MODE_COMMAND). Only the
    // transfer mode half is ever collected. The command half is written with
    // it.
    SDHCIBcm2711Shadow_t Transfer;
} SDHCIBcm2711Context_t;

/**
 * @brief Hooks of the BCM2711 variant. No 64-bit ADMA2, because the bus to
 * memory is not known to carry the upper address bits.
 */
__EXTERN const SDHCIVariant_t g_sdhciBcm2711Variant;

/**
 * @brief Write delay for a card clock rate.
 *
 * @param cardClockHz Card clock in Hz. Zero means the clock is stopped.
 * @return SDHCI_BCM2711_STOPPED_DELAY_US for a stopped clock, four card clock
 *         periods rounded up to whole microseconds at or below
 *         SDHCI_BCM2711_DELAY_CLOCK_LIMIT_HZ, otherwise zero.
 */
__EXTERN uint32_t
SDHCIBcm2711WriteDelayUs(
    _In_ uint32_t cardClockHz);

#endif //!__SDHCI_VARIANT_BCM2711_H__
